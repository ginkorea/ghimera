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

// Called under mu_. A queued leader can still be waiting for that mutex
// while another transaction takes its update into the current commit.
void State::commit_ready(Write* leader, const std::function<void()>& primary) {
    std::array<Write*, 8> batch{leader};
    size_t count = leader ? 1 : 0;
    const size_t limit = batch.size() - (primary ? 1 : 0);
    const auto take_ready = [&] {
        if (count == limit) return;
        std::lock_guard queue(writers_mu_);
        while (count < limit && count < writers_.size()) {
            batch[count] = writers_[count];
            ++count;
        }
    };
    std::exception_ptr failure;
    try {
        transaction([&] {
            if (primary) primary();
            take_ready();
            for (size_t i = 0; i < count; ++i) {
                if (i == 0 && leader && count == 1) {
                    leader->apply();
                } else {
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
                // Include arrivals during this batch without waiting for more.
                if (i + 1 == count) take_ready();
            }
        });
    } catch (...) {
        failure = std::current_exception();
    }
    if (count) {
        std::lock_guard queue(writers_mu_);
        if (!failure) {
            ++commits_.commits;
            if (primary) ++commits_.writes;
            const auto size = static_cast<long long>(count + (primary ? 1 : 0));
            commits_.max_group = std::max(commits_.max_group, size);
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
    if (primary && failure) std::rethrow_exception(failure);
}

void State::write_with_pending(const std::function<void()>& operation) {
    std::lock_guard lock(mu_);
    if (!sqlite3_get_autocommit(db_)) return transaction(operation);
    commit_ready(nullptr, operation);
}

void State::grouped_write(const std::function<void()>& operation) {
    using Clock = std::chrono::steady_clock;
    const auto start = Clock::now();
    {
        // A nested submission belongs to the enclosing caller's rollback scope.
        std::unique_lock guard(mu_, std::try_to_lock);
        if (guard && !sqlite3_get_autocommit(db_)) return transaction(operation);
    }
    Write own{operation, {}};
    std::unique_lock lock(writers_mu_);
    writers_.push_back(&own);
    writers_ready_.wait(lock, [&] { return own.done || writers_.front() == &own; });
    if (!own.done) {
        lock.unlock();
        {
            std::lock_guard guard(mu_);
            if (!own.done) commit_ready(&own, {});
        }
        lock.lock();
    }
    const auto elapsed = std::chrono::duration_cast<std::chrono::microseconds>(Clock::now() - start);
    commits_.longest_us = std::max(commits_.longest_us, static_cast<long long>(elapsed.count()));
    lock.unlock();
    if (own.error) std::rethrow_exception(own.error);
}

}  // namespace ghn
