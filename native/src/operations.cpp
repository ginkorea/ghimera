#include "operations.hpp"

#include <algorithm>
#include <filesystem>
#include <limits>
#include <set>
#include <sys/resource.h>
#include <sys/stat.h>
#include <unistd.h>

#include "record_json.hpp"
#include "record_shapes.hpp"
#include "run_reports.hpp"

namespace ghn::ops {
using ai::fields;
using json::Value;

namespace {
long long measure(const std::filesystem::path& path, const std::set<std::string>& skip = {}) {
    namespace fs = std::filesystem;
    std::error_code error;
    const auto root = fs::symlink_status(path, error);
    if (error == std::errc::no_such_file_or_directory) return 0;
    if (error || !fs::is_directory(root)) return -1;
    long long total = 0;
    for (fs::recursive_directory_iterator entry(path, error), end; !error && entry != end; entry.increment(error)) {
        if (entry.depth() == 0 && skip.contains(entry->path().filename().string())) {
            entry.disable_recursion_pending();
            continue;
        }
        const auto status = entry->symlink_status(error);
        if (error) return -1;
        if (!fs::is_regular_file(status)) continue;
        const auto size = entry->file_size(error);
        if (error || size > static_cast<uintmax_t>(std::numeric_limits<long long>::max() - total)) return -1;
        total += static_cast<long long>(size);
    }
    return error ? -1 : total;
}
}  // namespace

MissionBytes::Writer::Writer(MissionBytes& owner, std::string id) : owner_(owner), id_(std::move(id)) {
    owner_.adjust(id_, true);
}

MissionBytes::Writer::~Writer() {
    owner_.adjust(id_, false);
}

void MissionBytes::adjust(const std::string& id, bool starting) {
    if (id.empty() || directory_.empty()) return;
    std::lock_guard lock(mutex_);
    if (starting) active_.insert(id);
    else active_.erase(id);
    if (!settled_) return;
    // Remove the whole previous directory before a retry, then add its
    // resulting size once. This covers in-place changes and failed writes.
    const auto size = measure(directory_ + "/" + id);
    if (size < 0 || (starting ? size > *settled_ : size > std::numeric_limits<long long>::max() - *settled_))
        settled_.reset();
    else *settled_ += starting ? -size : size;
}

long long MissionBytes::read() {
    if (directory_.empty()) return 0;
    std::lock_guard lock(mutex_);
    // A cached total cannot attest that the original store is still mounted
    // and readable. Check the root without reopening every settled mission.
    struct stat st{};
    if (::lstat(directory_.c_str(), &st)) {
        if (errno != ENOENT || volume_ || settled_.value_or(0) != 0) return -1;
    } else {
        const std::pair<uintmax_t, uintmax_t> current{st.st_dev, st.st_ino};
        if (!S_ISDIR(st.st_mode) || ::access(directory_.c_str(), R_OK | X_OK) ||
            (volume_ && *volume_ != current)) return -1;
        if (!volume_) settled_.reset();
        volume_ = current;
    }
    if (!settled_) {
        const auto size = measure(directory_, active_);
        if (size < 0) return -1;
        settled_ = size;
    }
    auto total = *settled_;
    for (const auto& id : active_) {
        const auto size = measure(directory_ + "/" + id);
        if (size < 0 || size > std::numeric_limits<long long>::max() - total) return -1;
        total += size;
    }
    return total;
}

Value resources() {
    rusage r{};
    if (::getrusage(RUSAGE_SELF, &r)) return {};
    auto seconds = [](timeval t) { return t.tv_sec + t.tv_usec / 1e6; };
    return fields({{"peak_rss_kib", static_cast<long long>(r.ru_maxrss)}, {"user_seconds", seconds(r.ru_utime)},
        {"system_seconds", seconds(r.ru_stime)}, {"blocks_read", static_cast<long long>(r.ru_inblock)},
        {"blocks_written", static_cast<long long>(r.ru_oublock)}});
}

Value alerts(const Value& report) {
    auto out = Value::array();
    auto warn = [&](const char* reason, const char* remedy) {
        out.push(fields({{"reason", reason}, {"remedy", remedy}}));
    };
    if (const auto* log = report.find("journal"); log && log->find("held") && log->find("held")->as_bool())
        warn("checkpoint_pressure", "End long state reads and check disk space. Admissions resume after checkpoint.");
    if (const auto* publication = report.find("publication")) {
        if (const auto* volumes = publication->find("volumes"))
            for (const auto& volume : volumes->as_array())
                if (!volume.str("reason").empty())
                    warn(volume.str("reason").c_str(), "Drain publication, verify eligible archives and inspect protected local evidence");
        if (const auto* archive = publication->find("archive"); archive && archive->find("issues") && archive->find("issues")->size())
            warn("archive_deferred", "Review the archive operation and grant before retrying");
        if (const auto* archive = publication->find("archive"); archive && archive->integer("unconfirmed"))
            warn("archive_unconfirmed", "Inspect the recipient and resume the pinned archive batch");
    }
    const auto* gate = report.find("scheduler");
    if (gate && gate->str("pressure_reason") == "storage_pressure")
        warn("storage_pressure", "Check available space and the approved disk floor before admitting work");
    if (gate && gate->str("pressure_reason") == "temporary_storage_pressure")
        warn("temporary_storage_pressure", "Check available space and permissions for the service temporary directory");
    if (gate && gate->str("pressure_reason") == "inode_pressure")
        warn("inode_pressure", "Check free inodes on the state filesystem and archive verified data before resuming");
    if (gate && gate->str("pressure_reason") == "temporary_inode_pressure")
        warn("temporary_inode_pressure", "Check free inodes on the service temporary filesystem");
    if (gate && gate->str("pressure_reason") == "memory_pressure")
        warn("memory_pressure", "Check process RSS, procfs visibility and current worker limits");
    if (const auto* queue = report.find("delivery_queue")) {
        if (queue->has("reason"))
            warn(queue->str("reason").c_str(), "Check the queue, delivery worker and destination before resuming standing runs");
        if (queue->integer("exhausted"))
            warn("delivery_exhausted", "Reconcile exhausted deliveries against destination receipts before retrying");
    }
    const auto& metrics = *report.find("metrics");
    if (metrics.find("outbox")->integer("entries"))
        warn("delivery_backlog", "Inspect pending receipts and destination health before retrying");
    const auto& states = *report.find("missions")->find("states");
    if (states.integer("held")) warn("recovery_hold", "Inspect recovery holds and reconcile interrupted work");
    if (states.integer("failed")) warn("failed_missions", "Inspect the most recent failed run and its refusal reasons");
    if (report.str("worker") == "recovering")
        warn("worker_recovering", "Check configured worker availability and capacity");
    if (report.find("catalog")->find("drift")->as_bool())
        warn("configuration_drift", "Preview the installed catalog and compare its revision with the active snapshot");
    const auto queued = metrics.find("runs")->integer("queued");
    const auto cap = report.find("limits")->integer("max_queued");
    const auto reserved = report.find("limits")->integer("reserved_watch_queue");
    if (cap && queued >= cap) warn("queue_full", "Wait for capacity and inspect queued work by collection ID");
    else if (reserved && queued - metrics.find("runs")->integer("queued_watches") >= cap - reserved)
        warn("reserved_watch_capacity", "Only reserved standing watch slots remain. Retry other work after a run starts");
    return out;
}

void restore(Value& run) {
    if (!run.has("receipt_gzip")) return;
    const auto bytes = gunzip(record::unpack(run.str("receipt_gzip")));
    if (sha256_hex(bytes) != run.str("receipt_sha256")) throw std::runtime_error("invalid archived receipt");
    run.set("receipt", json::parse(bytes));
    run.erase("worker_calls");
    run.erase("receipt_gzip");
    run.erase("receipt_sha256");
}

bool pack_receipt(Value& run, std::string* original) {
    const auto* source = run.find("receipt");
    if (!source || run.str("state") != "completed" || run.has("capture")) return false;
    auto bytes = json::dump(*source);
    if (!original && bytes.size() < 160) return false;
    auto packed = record::pack(gzip_deterministic(bytes));
    const auto* calls = source->find("worker_calls");
    if (!original && packed.size() + 128 + (calls ? json::dump(*calls).size() : 0) >= bytes.size()) return false;
    if (calls) { auto copy = *calls; run.set("worker_calls", std::move(copy)); }
    run.erase("receipt");
    run.set("receipt_gzip", std::move(packed));
    run.set("receipt_sha256", sha256_hex(bytes));
    if (original) *original = std::move(bytes);
    return true;
}

// Keep the row, its identity and the entire receipt. No change to indexes, evidence,
// reservations, retry keys, trigger decisions or active checkpoints.
Value compact(State& db, const Value& collection, const std::string& after, long long keep, bool apply) {
    const auto kind = "runs:" + collection.str("id");
    const auto until = collection.integer("run_count") - keep;
    auto out = fields({{"apply", apply}, {"eligible", 0}, {"bytes_saved", 0}});
    long long bytes = 0;
    for (const auto& [id, raw] : db.control_list(kind, after, 26)) {
        if (bytes > 4 * 1024 * 1024 || out.integer("scanned") == 25) {
            out.set("next", out.str("last"));
            break;
        }
        bytes += raw.size();
        out.set("last", id);
        out.set("scanned", out.integer("scanned") + 1);
        if (id == collection.str("active_run") || std::stoll(id) > until) continue;
        auto run = json::parse(raw);
        std::string receipt;
        if (!pack_receipt(run, &receipt)) continue;
        const auto packed = json::dump(run);
        if (packed.size() >= raw.size()) continue;
        restore(run);
        if (json::dump(*run.find("receipt")) != receipt) throw std::runtime_error("receipt did not round trip");
        if (apply) db.control_set(kind, id, packed);
        out.set("bytes_saved", out.integer("bytes_saved") + static_cast<long long>(raw.size() - packed.size()));
        out.set("eligible", out.integer("eligible") + 1);
    }
    return out;
}

namespace {
bool extraction_issue(const std::string& reason) {
    return reason == "extraction_failed" || reason == "locator_drift" ||
           reason == "selectors_set_aside" || reason == "selector_stopped_matching";
}

std::optional<std::string> run_record(State& db, const std::string& id, long long number) {
    auto key = std::to_string(number);
    if (number <= 0 || key.size() > 16) return {};
    return db.control_get("runs:" + id, std::string(16 - key.size(), '0') + key);
}

// Read at most one additional receipt, and only on the failure path.
void repeated_failure(State& db, const Value& collection, const Value& run, Value& notices) {
    if (collection.integer("run_count") < 2 || run.has("delivery_only")) return;
    const auto raw = run_record(db, collection.str("id"), collection.integer("run_count") - 1);
    if (!raw) return;
    auto previous = json::parse(*raw);
    if (previous.has("delivery_only") || previous.str("revision") != run.str("revision")) return;
    if (run.str("state") == "failed") {
        if (previous.str("state") == "failed") notices.push(fields({{"reason", "repeated_run_failure"},
            {"remedy", "Inspect the two most recent run receipts and worker health before retrying"}}));
        return;
    }
    restore(previous);
    const auto* receipt = previous.find("receipt");
    const auto* refusals = receipt ? receipt->find("refusals") : nullptr;
    if (!refusals || !refusals->is_array()) return;
    for (const auto& refusal : refusals->as_array()) if (extraction_issue(refusal.str("reason"))) {
        notices.push(fields({{"reason", "repeated_extraction_failure"},
            {"remedy", "Compare the last two runs and preview the selectors against saved responses"}}));
        break;
    }
}
}  // namespace

void RunActivity::observe(const Value& record, const Value& receipt) {
    if (record.has("delivery_only")) return;
    const auto phase = record.str("state");
    if (phase == "completed") ++completed;
    else if (phase == "failed") ++failed;
    else if (phase == "cancelled") ++cancelled;
    const auto timestamp = [](const Value* at) {
        return at && at->is_number() && at->as_number() >= 0 && at->as_number() < 1e12;
    };
    const auto* end = record.find("finished_at");
    if (phase == "completed" && timestamp(end))
        latest_observation_ms = static_cast<long long>(1000 * end->as_number());
    const auto *start = record.find("started_at"), *queued = record.find("queued_at");
    if (timestamp(start) && timestamp(queued))
        max_queue_ms = std::max(max_queue_ms, static_cast<long long>(1000 * (start->as_number() - queued->as_number())));
    if (const auto* rows = receipt.find("refusals"); rows && rows->is_array())
        for (const auto& row : rows->as_array()) extraction_failures += extraction_issue(row.str("reason"));
}

Value RunActivity::report() const {
    return fields({{"completed", completed}, {"failed", failed}, {"cancelled", cancelled},
                   {"extraction_failures", extraction_failures}, {"last_completed_ms", latest_observation_ms},
                   {"max_queue_ms", max_queue_ms}});
}

Value inspect(State& db, const Value& collection) {
    auto out = Value::object();
    const auto id = collection.str("id");
    for (auto key : {"id", "state", "mode", "revision", "profile", "profile_revision", "active_run", "run_count",
                     "next_run_at", "deadline", "recovery_hold", "completion_reason", "authorization"})
        if (const auto* v = collection.find(key)) out.set(key, *v);
    if (const auto* trigger = collection.find("trigger")) out.set("event_id", trigger->str("event_id"));
    auto seconds = [](const Value& v, const char* field) {
        const auto* n = v.find(field);
        return n && n->is_number() ? n->as_number() : 0.0;
    };
    const double now = now_seconds();
    if (const auto deadline = seconds(collection, "deadline"); deadline > 0)
        out.set("seconds_left", std::max(0.0, deadline - (seconds(collection, "put_off_at") > 0 ? seconds(collection, "put_off_at") : now)));
    if (const auto budget = collection.integer("max_requests"); budget > 0) {
        const auto used = std::stoll(db.control_get("mission_requests", id).value_or("0"));
        out.set("requests_used", used);
        out.set("requests_left", std::max(0LL, budget - used));
    }
    const auto active = collection.str("active_run");
    out.set("acquisition_complete", !active.empty() && db.control_get(acquisition_kind, id + "-" + active).has_value());
    out.set("checkpoint", db.control_get(collection.str("mode") == "standing" ?
        "standing-acquisition-checkpoint" : "mission-acquisition-checkpoint", id).has_value());
    auto notices = Value::array();
    const auto due = seconds(collection, "next_run_at");
    if (collection.str("state") == "active" && due > 0 && now > due + 60) {
        out.set("overdue_seconds", now - due);
        notices.push(fields({{"reason", "watch_overdue"},
            {"remedy", "Check drain status, the previous run, queue capacity and worker availability"}}));
    }
    out.set("alerts", notices);
    if (!collection.integer("run_count")) return out;
    const auto raw = run_record(db, id, collection.integer("run_count"));
    if (!raw) { out.set("issue", "missing_run"); return out; }
    auto run = json::parse(*raw);
    restore(run);
    out.set("last_run", run.str("id"));
    out.set("phase", run.str("state"));
    const double start = seconds(run, "started_at"), end = seconds(run, "finished_at");
    const double elapsed = (end ? end : now) - start;
    if (start && elapsed > 0) out.set("elapsed_seconds", elapsed);
    if (!start) out.set("queued_seconds", std::max(0.0, now - seconds(run, "queued_at")));
    const auto* receipt = run.find("receipt");
    if (run.str("state") == "failed") {
        repeated_failure(db, collection, run, notices);
        out.set("alerts", notices);
    }
    if (!receipt || !receipt->is_object()) return out;
    const auto items = receipt->integer("items_new") + receipt->integer("items_changed");
    out.set("items", items);
    if (const auto* feed = receipt->find("feed"); feed && feed->is_object()) {
        auto deliveries = Value::array();
        if (const auto* batches = feed->find("batches"); batches && batches->is_array())
            for (const auto& batch : batches->as_array())
                deliveries.push(fields({{"receipt_sha256", ai::content_digest_of(batch)}, {"written", batch.integer("written")},
                    {"duplicates", batch.integer("duplicates")}, {"capped", batch.integer("capped")}}));
        out.set("delivery", fields({{"written", feed->integer("written")}, {"batches", deliveries}}));
    }
    if (start && elapsed > 0) out.set("items_per_second", items / elapsed);
    if (const auto* sites = receipt->find("sites"); sites && sites->is_object()) {
        auto summary = Value::object();
        for (const auto& [site, counts] : sites->members()) {
            auto counters = Value::object();
            for (const auto& [key, count] : counts.members()) if (count.is_number()) counters.set(key, count);
            summary.set(site, counters);
        }
        out.set("sites", summary);
    }
    auto issues = Value::object();
    if (const auto* refusals = receipt->find("refusals"); refusals && refusals->is_array())
        for (const auto& refusal : refusals->as_array()) {
            static const std::set<std::string> safe{"extraction_failed", "locator_drift", "selector_stopped_matching", "selectors_set_aside", "content_type_unwanted",
                "fetch_failed", "robots_disallowed", "site_failed", "out_of_scope", "bound_exceeded",
                "acquisition_stopped", "login_wall", "paywall", "challenge_not_solved", "port_not_allowed"};
            const auto reason = refusal.str("reason");
            const auto key = safe.contains(reason) ? reason : "other";
            issues.set(key, issues.integer(key) + 1);
        }
    for (const auto& [reason, count] : issues.members()) if (extraction_issue(reason)) {
        out.set("remedy", "Check the response type and test the site selectors against saved pages.");
        if (run.str("state") != "failed") repeated_failure(db, collection, run, notices);
        out.set("alerts", notices);
        break;
    }
    out.set("refusals", issues);
    return out;
}
}  // namespace ghn::ops
