// The older watch's files (port of ghimera.watch_sink) beside the external-item batches: one
// ghimera.watch-item/1 JSON Lines file and one ghimera.watch-run/1 receipt per watch and run,
//   <root>/<record_source>/<YYYY>/<MM>/<DD>/<watch_id>.<run_id>.items.jsonl and .receipt.json
// A run's lines wait in the state's archive_delivery tables, which the Python watch also used, so
// an interrupted run's items are written by the next one, and items Python left are delivered.
#pragma once
#include <functional>
#include <optional>
#include <string>

#include "json.hpp"
#include "policy.hpp"
#include "spec.hpp"
#include "state.hpp"

namespace ghn {

// A ghimera.external-item/2 item as a ghimera.watch-item/1 one, and back.
json::Value watch_item_of(const json::Value& item);
json::Value external_item_of(const json::Value& watch_item, const Spec& spec, const std::string& run_id, const Gate& gate);
// Only the fields a ghimera.watch-run/1 reader knows.
json::Value watch_receipt_of(const json::Value& receipt);
std::string watch_line(const json::Value& value);  // sorted keys, compact, no newline

class WatchFiles {
public:
    explicit WatchFiles(const std::string& root);  // a real directory owned by this user
    const std::string& root() const { return root_; }

    // Writes what waits in the state for this watch and settles it; returns the receipt with its
    // items_file, or null when nothing waits. Throws when it belongs to another folder.
    json::Value deliver(State& state, const std::string& watch) const;

private:
    std::string root_;
};

// One run's lines on their way to the files.
class WatchFileRun {
public:
    WatchFileRun(const WatchFiles& files, State& state, const Spec& spec, std::string run_id, const std::string& egress);
    void stage(const json::Value& item);  // inside the transaction that marks the item seen
    // `later`: the daemon is stopping and the same run goes on after the restart.
    json::Value finish(const json::Value& receipt, bool later);

private:
    const WatchFiles& files_;
    State& state_;
    std::string watch_, run_id_;
    std::string started_at_;
};

// Items the Python watch had staged when it stopped: hands each one the present decisions admit to
// `stage`. The rest stay where they are, unless `files` are about to be written from the same rows.
// Returns {run_id, delivered, refused: {reason: n}}, or null when nothing waits.
json::Value take_over_archive(State& state, const Spec& spec, const Decisions& decisions, bool files,
                              const std::function<void(const json::Value& item)>& stage);

}  // namespace ghn
