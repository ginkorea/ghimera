#include "state.hpp"

#include "private_store.hpp"

#include <sqlite3.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <exception>

namespace ghn {

struct State::Write {
    const std::function<void()>& apply;
    std::exception_ptr error;
    bool done = false;
};

CommitStats State::commit_stats() {
    std::lock_guard lock(writers_mu_);
    auto report = commits_;
    report.waiting = static_cast<long long>(writers_.size());
    return report;
}

void State::grouped_write(const std::function<void()>& operation) {
    using Clock = std::chrono::steady_clock;
    const auto start = Clock::now();
    {
        // A nested submission belongs to the enclosing caller's rollback scope.
        std::unique_lock guard(mu_, std::try_to_lock);
        if (guard && !sqlite3_get_autocommit(db_)) {
            transaction(operation);
            return;
        }
    }
    Write own{operation, {}};
    std::unique_lock lock(writers_mu_);
    writers_.push_back(&own);
    writers_ready_.wait(lock, [&] { return own.done || writers_.front() == &own; });
    if (!own.done) {
        // The oldest submitter takes only callers already waiting for the
        // writer. Never sleep to fill a batch or hold the queue lock over I/O.
        lock.unlock();
        std::array<Write*, 8> batch{&own};
        size_t count = 1;
        std::exception_ptr failure;
        try {
            transaction([&] {
                {
                    std::lock_guard queue(writers_mu_);
                    count = std::min(batch.size(), writers_.size());
                    std::copy_n(writers_.begin(), count, batch.begin());
                }
                if (count == 1) return operation();
                for (size_t i = 0; i < count; ++i) {
                    try {
                        transaction(batch[i]->apply);
                    } catch (const DatabaseError&) {
                        throw;
                    } catch (...) {
                        // A local refusal rolls back its savepoint. A lost outer
                        // transaction invalidates every member, including earlier ones.
                        if (sqlite3_get_autocommit(db_)) throw;
                        batch[i]->error = std::current_exception();
                    }
                }
            });
        } catch (...) {
            failure = std::current_exception();
        }
        lock.lock();
        if (!failure) {
            ++commits_.commits;
            commits_.max_group = std::max(commits_.max_group, static_cast<long long>(count));
        }
        for (size_t i = 0; i < count; ++i) {
            if (failure)
                batch[i]->error = failure;
            else if (!batch[i]->error)
                ++commits_.writes;
            batch[i]->done = true;
            writers_.pop_front();
        }
        writers_ready_.notify_all();
    }
    const auto elapsed = std::chrono::duration_cast<std::chrono::microseconds>(Clock::now() - start);
    commits_.longest_us = std::max(commits_.longest_us, static_cast<long long>(elapsed.count()));
    lock.unlock();
    if (own.error) std::rethrow_exception(own.error);
}

}  // namespace ghn
