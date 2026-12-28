#include "publication_worker.hpp"

#include <fcntl.h>
#include <poll.h>
#include <sys/file.h>
#include <sys/inotify.h>
#include <sys/stat.h>
#include <unistd.h>

#include <chrono>
#include <future>
#include <ostream>
#include <set>
#include <thread>

#include "private_store.hpp"
#include "record_json.hpp"
#include "sink.hpp"

namespace ghn::publication {
namespace fs = std::filesystem;
using ai::fields;
using json::Value;

namespace {
constexpr auto directory_flags = O_DIRECTORY | O_RDONLY | O_CLOEXEC | O_NOFOLLOW;

// Walk from a pinned recipient. Never follow a newly substituted directory,
// and never create the configured root on the underlying system volume.
Descriptor parent_at(int root, const std::string& key, bool create) {
    Descriptor current;
    int fd = root;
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
    std::unique_ptr<S3Store> s3;

    Recipient(const Policy& policy, const Ticket& entry)
        : p(policy), ticket(entry), m(entry.manifest), destination(p.authorize(m)),
          prefix(destination.stream(p.producer)) {
        if (destination.directory.empty()) {
            s3 = std::make_unique<S3Store>(destination.bucket, destination.region, destination.endpoint);
        } else {
            root.reset(::open(destination.directory.c_str(), directory_flags));
            require(static_cast<bool>(root), "recipient_unavailable");
            check();
        }
    }

    void check() const {
        p.authorize(m);
        if (root) require(fs::equivalent(pinned(root.get()), destination.directory), "recipient_volume_mismatch");
    }

    // An absent key can be created. Every other failure must stop publication.
    bool matches(const std::string& key, const std::string& sha, long long bytes, bool resume = false) const {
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
            s3->put_new(key, wire, "application/json");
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

// Notifications are hints only. A write can precede the SQLite commit,
// belong to another task or disappear with the old WAL. The bounded poll
// always remains in force and only the durable queue can select work.
class QueueWait {
    Descriptor events_;
    bool follow_up_ = false;

public:
    QueueWait(const fs::path& state, bool serve) {
        if (!serve) return;
        events_.reset(::inotify_init1(IN_NONBLOCK | IN_CLOEXEC));
        if (events_ && ::inotify_add_watch(events_.get(), (state / "watch-state.sqlite3-wal").c_str(),
                                           IN_MODIFY | IN_DONT_FOLLOW) < 0)
            events_.reset();
    }

    void idle(long long seconds, const std::atomic<bool>& stop) {
        using namespace std::chrono_literals;
        pollfd event{events_.get(), POLLIN, 0};
        const auto rounds = follow_up_ ? 1 : seconds * 5;
        follow_up_ = false;
        for (long long i = 0; i < rounds && !stop; ++i) {
            if (!events_) {
                std::this_thread::sleep_for(200ms);
                continue;
            }
            const auto ready = ::poll(&event, 1, 200);
            if (!ready || (ready < 0 && errno == EINTR)) continue;
            if (ready < 0 || !(event.revents & POLLIN)) {
                events_.reset();
                continue;
            }
            // Coalesce a burst. IN_MODIFY can arrive while the writer is
            // syncing, so allow one early retry if its commit is still pending.
            std::this_thread::sleep_for(25ms);
            alignas(inotify_event) char buffer[1024];
            if (::read(events_.get(), buffer, sizeof buffer) < 0 && errno != EINTR && errno != EAGAIN) events_.reset();
            follow_up_ = true;
            return;
        }
    }
};

struct Outcomes {
    long long verified = 0, deferred = 0;
};

void attempt(Outcomes& result, const Policy& p, Ledger& queue, const std::string& id, const std::atomic<bool>& stop,
             std::set<std::string>& offline) {
    Ticket ticket;
    ticket.id = id;
    std::string reason;
    bool retry = false;
    try {
        ticket = queue.ticket(id);
        if (offline.contains(ticket.manifest.destination)) return;
        transfer(p, queue, ticket, stop);
        queue.verified(ticket);
        ++result.verified;
        return;
    } catch (const Refusal& error) {
        reason = error.what();
        retry = reason == "recipient_unavailable" || reason == "missing_producer" || reason == "stopping";
    } catch (const SinkRefused& error) {
        reason = error.code();
        retry = reason == "readback_failed" || reason == "store_failed";
    } catch (const DatabaseError&) {
        throw;
    } catch (const PrivateStoreError&) {
        reason = "storage_unavailable";
        retry = true;
    } catch (const std::exception&) {
        reason = "publication_failed";
        retry = true;
    }
    if (reason == "recipient_unavailable") offline.insert(ticket.manifest.destination);
    if (!identifier(reason)) reason = "publication_failed";
    queue.defer(ticket, reason, retry && !ticket.verified_at ? now_seconds() + p.limits.retry_seconds : 0);
    ++result.deferred;
}

Outcomes drain(const Policy& p, Ledger& queue, const std::vector<std::string>& due, const std::atomic<bool>& stop) {
    Outcomes result;
    if (due.empty() || stop) return result;
    // The oldest entry may need to establish ownership after an outage.
    std::set<std::string> offline;
    attempt(result, p, queue, due.front(), stop, offline);
    std::atomic_size_t next{1};
    auto consume = [&, unavailable = std::move(offline)]() mutable {
        Outcomes part;
        while (!stop) {
            const auto slot = next.fetch_add(1);
            if (slot >= due.size()) break;
            attempt(part, p, queue, due[slot], stop, unavailable);
        }
        return part;
    };
    auto merge = [&](Outcomes part) {
        result.verified += part.verified;
        result.deferred += part.deferred;
    };
    std::vector<std::future<Outcomes>> helpers;
    auto threads = std::min<size_t>(p.limits.directory_workers, due.size() - 1);
    for (size_t i = 1; i < threads; ++i)
        helpers.push_back(std::async(std::launch::async, consume));
    merge(consume());
    for (auto& helper : helpers)
        merge(helper.get());
    return result;
}

}  // namespace

void check_receipt(const Policy& p, const Ticket& t) {
    Recipient recipient(p, t);
    recipient.owner(false);
    require(recipient.complete(t.wire), "missing_completion");
    recipient.check_members();
}

int work(const Policy& p, const std::string& action, const std::string& id, const std::atomic<bool>& stop,
         std::ostream& out) {
    p.check_storage();
    Descriptor lease(::open(p.state.c_str(), directory_flags));
    require(lease && !::flock(lease.get(), LOCK_EX | LOCK_NB), "publisher_busy");
    require(fs::is_regular_file(p.state / "watch-state.sqlite3"), "missing_queue");
    State state(p.state);
    Ledger queue(state);
    queue.check(p);
    const bool continuous = action == "serve";
    QueueWait wait(p.state, continuous && p.limits.wake_on_write);
    const bool reconcile = action == "reconcile";
    long long success = 0, unresolved = 0;
    if (reconcile) queue.ticket(id);
    do {
        p.check_storage();
        require(fs::equivalent(pinned(lease.get()), p.state), "producer_volume_mismatch");
        auto due = reconcile ? std::vector<std::string>{id} : queue.due(64);
        auto result = drain(p, queue, due, stop);
        success += result.verified;
        unresolved += result.deferred;
        if (continuous && due.empty()) wait.idle(p.limits.poll_seconds, stop);
    } while (continuous && !stop);
    auto result = fields({{"producer", p.producer},
                          {"verified", success},
                          {"unresolved", unresolved},
                          {"publication", queue.status(p.limits)}});
    out << json::dump(result) << '\n';
    return !continuous && unresolved ? 1 : 0;
}
}  // namespace ghn::publication
