#include "publication_worker.hpp"
#include "publication_automation.hpp"
#include "publication_recipient.hpp"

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

std::string pinned(int fd) {
    return "/proc/self/fd/" + std::to_string(fd);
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
        retry = reason == "missing_producer" || reason == "stopping";
    } catch (const SinkRefused& error) {
        reason = error.code();
    } catch (const DatabaseError&) {
        throw;
    } catch (const PrivateStoreError&) {
        reason = "storage_unavailable";
        retry = true;
    } catch (const std::exception&) {
        reason = "publication_failed";
        retry = true;
    }
    if (Ledger::pauses_destination(reason)) {
        offline.insert(ticket.manifest.destination);
        retry = true;
    }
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
    Maintenance maintenance(p, state);
    if (continuous && maintenance.enabled()) maintenance.serve();
    do {
        p.check_storage();
        require(fs::equivalent(pinned(lease.get()), p.state), "producer_volume_mismatch");
        auto due = reconcile ? std::vector<std::string>{id} : queue.due(64);
        auto result = drain(p, queue, due, stop);
        success += result.verified;
        unresolved += result.deferred;
        if (continuous && due.empty()) wait.idle(p.limits.poll_seconds, stop);
    } while (continuous && !stop);
    if (!continuous && !reconcile && !stop && maintenance.enabled()) maintenance.drain();
    auto progress = maintenance.finish();
    auto result = fields({{"producer", p.producer},
                          {"verified", success},
                          {"unresolved", unresolved},
                          {"publication", queue.status(p.limits)}});
    if (maintenance.enabled() && !reconcile) result.set("maintenance", progress);
    out << json::dump(result) << '\n';
    return !continuous && (unresolved || progress.integer("errors")) ? 1 : 0;
}
}  // namespace ghn::publication
