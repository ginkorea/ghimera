#include "publication_worker.hpp"

#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

#include <chrono>
#include <ostream>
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

struct Recipient {
    const Policy& p;
    const Manifest& m;
    const Destination& destination;
    std::string prefix;
    Descriptor root;
    std::unique_ptr<S3Store> s3;

    Recipient(const Policy& policy, const Manifest& manifest)
        : p(policy), m(manifest), destination(p.authorize(m)), prefix(destination.stream(p.producer)) {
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
    bool matches(const std::string& key, const std::string& sha, long long bytes) const {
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
        }
        return true;
    }

    void payload(const Member& member, const Locate& locate) const {
        auto key = object_key(member.sha256);
        if (matches(key, member.sha256, member.bytes)) return;
        auto file = open_member(locate(member), member.bytes);
        require(sha256_file(file.get(), member.bytes) == member.sha256, "local_substitution");
        check();
        if (s3) {
            s3->put_new_file(prefix + key, file.get(), member.bytes, member.sha256, "application/octet-stream");
        } else {
            auto parent = parent_at(root.get(), prefix + key, true);
            create_exclusive(pinned(parent.get()) + "/" + member.sha256, file.get(), member.bytes);
        }
        require(matches(key, member.sha256, member.bytes), "missing_payload");
    }

    bool complete(const std::string& wire) const {
        return matches(completion_key(m.sequence), sha256_hex(wire), wire.size());
    }

    void publish(const std::string& name, const std::string& wire) const {
        const auto key = prefix + name;
        check();
        if (s3) {
            s3->put_new(key, wire, "application/json");
        } else {
            auto parent = parent_at(root.get(), key, true);
            create_exclusive(pinned(parent.get()) + "/" + fs::path(key).filename().string(), wire);
        }
    }

    void owner(bool claim) const {
        const std::string key = "producer.json";
        const auto wire = ai::sorted_json(fields({{"schema", "ghimera.producer/1"},
                                                  {"producer", m.producer},
                                                  {"destination", m.destination},
                                                  {"installation_sha256", sha256_hex(p.installation())}})) +
                          "\n";
        const auto hash = sha256_hex(wire);
        if (matches(key, hash, wire.size())) return;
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
    Recipient recipient(p, m);
    // The sender may have lost the reply to the final create. Read first,
    // including on the first attempt from a newly restored installation.
    if (recipient.complete(t.wire)) {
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

bool attempt(const Policy& p, Ledger& queue, const std::string& id, const std::atomic<bool>& stop) {
    Ticket ticket;
    ticket.id = id;
    std::string reason;
    bool retry = false;
    try {
        ticket = queue.ticket(id);
        transfer(p, queue, ticket, stop);
        queue.verified(ticket);
        return true;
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
    if (!identifier(reason)) reason = "publication_failed";
    queue.defer(ticket, reason, retry && !ticket.verified_at ? now_seconds() + p.limits.retry_seconds : 0);
    return false;
}

}  // namespace

void check_receipt(const Policy& p, const Ticket& t) {
    Recipient recipient(p, t.manifest);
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
    const bool reconcile = action == "reconcile";
    long long success = 0, unresolved = 0;
    if (reconcile) queue.ticket(id);
    do {
        p.check_storage();
        require(fs::equivalent(pinned(lease.get()), p.state), "producer_volume_mismatch");
        auto due = reconcile ? std::vector<std::string>{id} : queue.due(64);
        for (const auto& key : due) {
            if (stop) break;
            if (attempt(p, queue, key, stop))
                ++success;
            else
                ++unresolved;
        }
        if (continuous && due.size() < 64)
            for (long long i = 0; i < p.limits.poll_seconds * 5 && !stop; ++i)
                std::this_thread::sleep_for(std::chrono::milliseconds(200));
    } while (continuous && !stop);
    auto result = fields({{"producer", p.producer},
                          {"verified", success},
                          {"unresolved", unresolved},
                          {"publication", queue.status(p.limits)}});
    out << json::dump(result) << '\n';
    return !continuous && unresolved ? 1 : 0;
}
}  // namespace ghn::publication
