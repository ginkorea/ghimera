#include "publication_recipient.hpp"
#include "publication_worker.hpp"
#include "publication_archive.hpp"

#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

#include "private_store.hpp"
#include "sink.hpp"

namespace ghn::publication {
namespace fs = std::filesystem;
namespace {
constexpr auto directory_flags = O_DIRECTORY | O_RDONLY | O_CLOEXEC | O_NOFOLLOW;

// Walk from a pinned recipient. Never follow a newly substituted directory,
// and never create the configured root on the underlying system volume.
Descriptor parent_at(int root, const std::string& key, bool create) {
    Descriptor current;
    int fd = root;
    if (fs::path(key).parent_path().empty()) {
        current.reset(::fcntl(fd, F_DUPFD_CLOEXEC, 0));
        require(static_cast<bool>(current), "recipient_unavailable");
    }
    for (const auto& part : fs::path(key).parent_path()) {
        Descriptor next(::openat(fd, part.c_str(), directory_flags));
        if (!next && errno == ENOENT) {
            if (!create) return Descriptor();
            require(!::mkdirat(fd, part.c_str(), 0700) || errno == EEXIST, "recipient_unavailable");
            require(!::fsync(fd), "recipient_unavailable");
            next.reset(::openat(fd, part.c_str(), directory_flags));
        }
        require(static_cast<bool>(next), "invalid_recipient_path");
        current = std::move(next);
        fd = current.get();
    }
    return current;
}

std::string pinned(int fd) {
    return "/proc/self/fd/" + std::to_string(fd);
}

std::string pending_key(const std::string& installation, const std::string& leaf) {
    return ".ghimera-object-" + installation + "-" + leaf;
}

// Only clean this installation's scratch name, under the same parent lock
// as the named-file writer. A process may die on either side of linkat.
void remove_pending(int parent, const std::string& name) {
    struct stat info{};
    if (::fstatat(parent, name.c_str(), &info, AT_SYMLINK_NOFOLLOW)) {
        require(errno == ENOENT, "recipient_unavailable");
        return;
    }
    require(S_ISREG(info.st_mode) && info.st_uid == ::geteuid() && !(info.st_mode & 0077), "recipient_conflict");
    require(!::unlinkat(parent, name.c_str(), 0), "recipient_unavailable");
}

// Both staging methods write once and revalidate the grant immediately
// before linking the checked descriptor. A public key is never replaced.
template <class Write, class Authorize>
void publish_member(int parent, const Ticket& ticket, const std::string& leaf, Write write, Authorize authorize) {
    Descriptor staging(::openat(parent, ".", O_TMPFILE | O_WRONLY | O_CLOEXEC, 0600));
    std::string pending;
    if (!staging || ticket.attempts) {
        require(staging || errno == EOPNOTSUPP || errno == EINVAL || errno == EISDIR || errno == ENOSYS,
                "recipient_unavailable");
        require(!::flock(parent, LOCK_EX | LOCK_NB), "recipient_unavailable");
        // Recovery may run on a mount which now supports unnamed files.
        auto old = pending_key(ticket.manifest.installation_sha256, leaf);
        remove_pending(parent, old);
        if (!staging) {
            pending = std::move(old);
            staging.reset(
                ::openat(parent, pending.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600));
            require(static_cast<bool>(staging), "recipient_unavailable");
        }
    }
    try {
        write([&](std::string_view bytes) {
            while (!bytes.empty()) {
                const auto count = ::write(staging.get(), bytes.data(), bytes.size());
                if (count < 0 && errno == EINTR) continue;
                require(count > 0, "recipient_unavailable");
                bytes.remove_prefix(static_cast<size_t>(count));
            }
        });
        require(!::fchmod(staging.get(), 0600) && !::fsync(staging.get()), "recipient_unavailable");
        authorize();
        require(!::linkat(AT_FDCWD, pinned(staging.get()).c_str(), parent, leaf.c_str(), AT_SYMLINK_FOLLOW) ||
                    errno == EEXIST,
                "recipient_unavailable");
    } catch (...) {
        if (!pending.empty() && !::unlinkat(parent, pending.c_str(), 0)) ::fsync(parent);
        throw;
    }
    if (!pending.empty()) remove_pending(parent, pending);
    require(!::fsync(parent), "recipient_unavailable");
}

struct Recipient {
    const Policy& p;
    const Ticket& ticket;
    const Manifest& m;
    const Destination& destination;
    std::string prefix;
    Descriptor root;
    ArchiveRun* archive;
    std::unique_ptr<S3Store> s3;

    Recipient(const Policy& policy, const Ticket& entry, ArchiveRun* run = nullptr)
        : p(policy), ticket(entry), m(entry.manifest), destination(p.authorize(m)),
          prefix(destination.stream(p.producer)), archive(run) {
        if (archive) archive->check();
        if (destination.directory.empty()) {
            s3 = std::make_unique<S3Store>(destination.bucket, destination.region, destination.endpoint);
            if (archive) s3->cancel_when([run] { return run->interrupted(); });
        } else {
            root.reset(::open(destination.directory.c_str(), directory_flags));
            require(static_cast<bool>(root), "recipient_unavailable");
            check();
        }
    }

    void check() const {
        if (archive) {
            archive->check();
            p.authorize_archive(m);
        } else
            p.authorize(m);
        if (root) require(fs::equivalent(pinned(root.get()), destination.directory), "recipient_volume_mismatch");
    }

    // An absent key can be created. Every other failure must stop publication.
    bool matches(const std::string& key, const std::string& sha, long long bytes, bool resume = false) const {
        if (archive) archive->charge(bytes);
        auto name = prefix + key;
        if (s3) {
            auto result = s3->probe_sha256(name, bytes);
            if (!result) return false;
            require(*result == sha, "recipient_conflict");
        } else {
            auto parent = parent_at(root.get(), name, false);
            if (!parent) return false;
            const auto leaf = fs::path(name).filename();
            int fd = ::openat(parent.get(), leaf.c_str(), O_NOFOLLOW | O_CLOEXEC | O_RDONLY | O_NONBLOCK);
            if (fd < 0 && errno == ENOENT) return false;
            require(fd >= 0, "recipient_unavailable");
            File file(::fdopen(fd, "rb"), std::fclose);
            if (!file) {
                ::close(fd);
                throw Refusal("recipient_unavailable");
            }
            struct stat info{};
            require(!::fstat(fd, &info) && S_ISREG(info.st_mode) && info.st_size == bytes, "recipient_conflict");
            if (archive) {
                Sha256 hash;
                read_exact(file.get(), bytes, [&](std::string_view block) {
                    archive->check();
                    require(hash.update(block), "recipient_conflict");
                });
                require(hash.finish() == sha, "recipient_conflict");
            } else
                require(sha256_file(file.get(), bytes) == sha, "recipient_conflict");
            // A lost reply could be a crash between link and directory sync.
            if (resume) {
                if (info.st_nlink > 1 && !::flock(parent.get(), LOCK_EX | LOCK_NB)) {
                    check();
                    remove_pending(parent.get(), pending_key(m.installation_sha256, leaf.string()));
                }
                require(!::fsync(parent.get()), "recipient_unavailable");
            }
        }
        return true;
    }

    void payload(const Member& member, const Locate& locate) const {
        auto key = object_key(member.sha256);
        if (matches(key, member.sha256, member.bytes, true)) return;
        const auto path = locate(member);
        check();
        if (s3) {
            auto file = open_member(path, member.bytes);
            require(sha256_file(file.get(), member.bytes) == member.sha256, "local_substitution");
            check();
            s3->put_new_file(prefix + key, file.get(), member.bytes, member.sha256, "application/octet-stream");
        } else {
            auto parent = parent_at(root.get(), prefix + key, true);
            auto stream = [&](const Block& write) {
                require(read_member(path, member.bytes, write) == member.sha256, "local_substitution");
            };
            publish_member(parent.get(), ticket, member.sha256, stream, [&] { check(); });
        }
        require(matches(key, member.sha256, member.bytes), "missing_payload");
    }

    bool complete(const std::string& wire, bool resume = false) const {
        return matches(completion_key(m.sequence), sha256_hex(wire), wire.size(), resume);
    }

    void publish(const std::string& name, const std::string& wire) const {
        const auto key = prefix + name;
        check();
        if (s3) {
            s3->put_new(key, wire, key.ends_with(".json") ? "application/json" : "application/octet-stream");
        } else {
            auto parent = parent_at(root.get(), key, true);
            const auto name = fs::path(key).filename().string();
            publish_member(parent.get(), ticket, name, [&](const Block& write) { write(wire); }, [&] { check(); });
        }
    }

    void owner(bool claim) const {
        const std::string key = "producer.json";
        const auto wire = m.owner();
        const auto hash = sha256_hex(wire);
        if (matches(key, hash, wire.size(), claim)) return;
        require(claim, "missing_producer");
        publish(key, wire);
        require(matches(key, hash, wire.size()), "missing_producer");
    }

    void check_members() const {
        for (const auto& part : m.objects)
            require(matches(object_key(part.sha256), part.sha256, part.bytes), "missing_payload");
        check();
    }
};

}  // namespace

void transfer(const Policy& p, Ledger& queue, const Ticket& t, const std::atomic<bool>& stop) {
    if (t.verified_at > 0) {
        check_receipt(p, t);
        return;
    }
    const auto& m = t.manifest;
    Recipient recipient(p, t);
    // The sender may have lost the reply to the final create. Read first,
    // including on the first attempt from a newly restored installation.
    if (recipient.complete(t.wire, true)) {
        recipient.owner(false);
        recipient.check_members();
        queue.begin(t);
        queue.published(t);
        return;
    }
    require(!t.published_at, "missing_completion");
    auto locate = p.local(m);
    verify(m, locate);
    queue.begin(t);
    recipient.owner(m.sequence == 1);
    for (const auto& part : m.objects) {
        require(!stop, "stopping");
        recipient.payload(part, locate);
    }
    require(!stop, "stopping");
    recipient.publish(completion_key(m.sequence), t.wire);
    queue.published(t);
    require(recipient.complete(t.wire), "missing_completion");
    recipient.check();
}

void check_receipt(const Policy& p, const Ticket& t, ArchiveRun* archive) {
    Recipient recipient(p, t, archive);
    if (archive) recipient.check();
    recipient.owner(false);
    require(recipient.complete(t.wire), "missing_completion");
    recipient.check_members();
}

std::string recipient_bytes(ArchiveRun& run, const Ticket& t, const std::string& key, long long limit) {
    require(relative_key(key) && limit >= 0 && limit <= max_manifest, "invalid_archive_key");
    run.charge(limit);
    Recipient reader(run.policy, t, &run);
    reader.check();
    auto body = reader.s3 ? reader.s3->read_bounded(reader.prefix + key, limit)
                          : bounded_read(fs::path(reader.destination.directory) / reader.prefix / key, limit);
    reader.check();
    return body;
}

void publish_archive_member(ArchiveRun& run, const Ticket& t, const std::string& key, const std::string& bytes) {
    require(relative_key(key) && key.starts_with("archive/v1/"), "invalid_archive_key");
    Recipient target(run.policy, t, &run);
    target.check();
    const auto hash = sha256_hex(bytes);
    if (!target.matches(key, hash, bytes.size(), true)) target.publish(key, bytes);
    require(target.matches(key, hash, bytes.size()), "archive_member_missing");
    target.check();
}

void restore_member(const fs::path& folder, const Ticket& t, const std::string& key, const std::string& sha,
                    long long size, const std::function<void(const Block&)>& stream) {
    require(relative_key(key) && digest(sha), "invalid_archive_key");
    refuse_symlinks(folder);
    check_private_directory(folder);
    Descriptor root(::open(folder.c_str(), directory_flags));
    require(static_cast<bool>(root), "invalid_restore_root");
    auto parent = parent_at(root.get(), key, true);
    const auto path = folder / key;
    const auto validate = [&] {
        refuse_symlinks(path);
        require(fs::equivalent(pinned(root.get()), folder) && fs::equivalent(pinned(parent.get()), path.parent_path()),
                "restore_volume_changed");
    };
    if (!fs::exists(fs::symlink_status(path))) {
        publish_member(
            parent.get(), t, path.filename().string(),
            [&](const Block& write) {
                Sha256 hash;
                auto remaining = size;
                stream([&](std::string_view bytes) {
                    require(bytes.size() <= static_cast<size_t>(remaining) && hash.update(bytes),
                            "archive_member_mismatch");
                    remaining -= bytes.size();
                    write(bytes);
                });
                require(!remaining && hash.finish() == sha, "archive_member_mismatch");
            },
            validate);
    } else {
        // A valid prior restore cannot vouch for today's archive.
        stream([](std::string_view) {});
    }
    validate();
    require(sha256_file(open_member(path, size).get(), size) == sha, "restore_conflict");
    require(!::fsync(parent.get()), "restore_sync_failed");
}

}  // namespace ghn::publication
