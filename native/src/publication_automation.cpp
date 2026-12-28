#include "publication_automation.hpp"

#include <condition_variable>

#include "record_json.hpp"
#include "sink.hpp"

namespace ghn::publication {

bool Maintenance::enabled() const {
    const auto& a = policy_.archive;
    return a && (a->automatic || (a->retire && a->retire->automatic));
}

void Maintenance::serve() {
    thread_ = std::jthread([this](std::stop_token stop) {
        using namespace std::chrono_literals;
        const auto poll =
            std::chrono::seconds(std::max(1LL, std::min(policy_.limits.poll_seconds, policy_.archive->flush_seconds)));
        std::condition_variable_any wake;
        std::mutex mutex;
        std::unique_lock guard(mutex);
        while (!stop.stop_requested()) {
            const auto before = packed_ + removed_;
            try {
                drain(stop);
            } catch (const std::exception&) {
                // The storage failure can also prevent recording the diagnostic.
                ++errors_;
            }
            if (packed_ + removed_ == before) wake.wait_for(guard, stop, poll, [] { return false; });
        }
    });
}

void Maintenance::drain(std::stop_token stop) {
    const auto& a = *policy_.archive;
    for (const auto& m : policy_.grants) {
        if (stop.stop_requested()) break;
        if (a.automatic && a.grants.contains(m.approval.id)) advance(m, false, stop);
        if (!stop.stop_requested() && a.retire && a.retire->automatic && a.retire->grants.contains(m.approval.id))
            advance(m, true, stop);
    }
}

void Maintenance::advance(const Manifest& m, bool retiring, std::stop_token stop) {
    const auto& id = m.approval.id;
    auto& after = after_[{id, retiring}];
    auto first = catalog_.due(m, retiring, after, *policy_.archive);
    if (!first && after) {
        after = 0;
        first = catalog_.due(m, retiring, after, *policy_.archive);
    }
    if (!first) return;
    std::string reason;
    try {
        const auto operation = retiring ? retire_pass : archive_pass;
        auto result = operation(policy_, m.destination, first - 1, {}, id, stop);
        if (result.has("through")) after = result.integer("through");
        if (result.find("applied")->as_bool()) {
            if (retiring)
                removed_ += result.integer("eligible");
            else
                packed_ += result.integer("rows");
        }
        if (const auto* entries = result.find("entries")) {
            for (const auto& entry : entries->as_array()) {
                const auto why = entry.str("reason");
                if (why == "already_removed" || why == "verified_replacement" || why == "resume_retirement") continue;
                reason = why;
                first = entry.integer("sequence");
                break;
            }
        }
    } catch (const Refusal& e) {
        reason = identifier(e.what()) ? e.what() : "archive_refused";
        after = first;
        ++errors_;
    } catch (const SinkRefused& e) {
        reason = identifier(e.code()) ? e.code() : "archive_unavailable";
        after = first;
        ++errors_;
    } catch (const std::exception&) {
        reason = "archive_unavailable";
        after = first;
        ++errors_;
    }
    if (!stop.stop_requested()) catalog_.issue(m, retiring, first, reason);
}

json::Value Maintenance::finish() {
    if (thread_.joinable()) {
        thread_.request_stop();
        thread_.join();
    }
    return ai::fields({{"records", packed_}, {"removed", removed_}, {"errors", errors_}});
}
}  // namespace ghn::publication
