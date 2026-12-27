#include "run_journal.hpp"

#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <cstring>
#include <filesystem>
#include <set>

#include "model_log.hpp"
#include "retained.hpp"
#include "record_shapes.hpp"
#include "run_vectors.hpp"
#include "rx.hpp"
#include "search_history.hpp"
#include "util.hpp"

namespace ghn {

using json::Value;
using record::given;

namespace {

const std::string kNothing(64, '0');

std::string run_path(const JournalPolicy& policy, const std::string& run_id) {
    if (!valid_run_id(run_id)) throw JournalError("a run id is letters, digits, '.', '_' and '-', starting with a letter or digit");
    const auto path = (std::filesystem::path(policy.directory) / run_id).string();
    refuse_symlinks(path);
    return path;
}

// What the storage or a record refused, said as the journal's own error.
template <class Work>
auto carried(const std::string& doing, Work&& work) {
    try { return work(); }
    catch (const JournalError&) { throw; }
    catch (const std::exception& e) { throw JournalError(doing + ": " + e.what()); }
}

void must(bool holds, const char* why) {
    if (!holds) throw JournalError(why);
}

bool judged(const std::string& event) {
    static const std::set<std::string> events{"verdict", "grade", "plan", "assessment", "answer", "review", "semantic", "semantic_review",
                                              "identity_propose", "identity_review", "transcription_model", "visual_model"};
    return events.contains(event);
}

long long count(const Rows& rows, const std::string& field) {
    return std::count_if(rows.begin(), rows.end(), [&](const auto* row) { return row->has(field); });
}

void check_summary(const JournalReport& report, const Rows& rows) {
    const auto& summary = report.summary;
    const auto& receipt = *summary.find("receipt");
    const auto& config = *report.header.find("config");
    const auto* retained = summary.find("retained_documents");
    must(receipt.integer("accepted_documents") == static_cast<int64_t>(summary.find("documents")->size()),
         "the summary does not account for every accepted document");
    must((summary.str("schema") == "chimera.run-journal-summary/2") == (retained != nullptr), "the summary's version does not fit its retained documents");
    std::vector<std::pair<std::string, const Value*>> reused;
    long long bytes = 0;
    for (const auto* row : rows) {
        bytes += row->integer("bytes_read");
        if (const auto* origin = row->find("retained_source")) reused.emplace_back(row->str("url"), origin);
    }
    must(reused.size() == (retained ? retained->size() : 0), "the summary's retained documents are not those of the log");
    for (size_t i = 0; i < reused.size(); ++i) {
        const auto& item = retained->as_array()[i];
        must(item.str("url") == reused[i].first && *item.find("origin") == *reused[i].second, "the summary's retained documents are not those of the log");
    }
    must(!report.incomplete_tail, "a sealed log ends in a cut-off line");
    must(summary.str("run_id") == report.header.str("run_id") && summary.str("header_sha256") == report.header_sha256 &&
             summary.str("last_entry_sha256") == report.last_entry_sha256 && summary.integer("ledger_rows") == static_cast<int64_t>(rows.size()),
         "the summary is not of this log");
    must(*receipt.find("effective_config") == config && *receipt.find("judge") == *report.header.find("judge"), "the receipt has another recipe or judge");
    must(receipt.integer("fetches") == count_fetches(config, rows) && receipt.integer("bytes_read") == bytes, "the receipt's fetches or bytes are not those of the log");
    const auto spent = ai::check_encoding_rows(config, rows, &report.header);
    must(receipt.integer("encoding_calls") == spent.calls && receipt.integer("encoding_chars") == spent.chars, "the receipt's encoding calls are not those of the log");
    const auto calls = given(config, "model_work") ? count(rows, "model_intent")
                     : std::count_if(rows.begin(), rows.end(), [](const auto* row) { return judged(row->str("event")); });
    must(receipt.integer("judge_calls") == calls, "the receipt's model calls are not those of the log");
    must(!rows.empty() && rows.back()->str("event") == "stop" && rows.back()->str("reason") == receipt.str("stop_reason"),
         "the log does not end with the receipt's stop");
}

}  // namespace

bool valid_run_id(const std::string& id) {
    static const Regex pattern(R"(\A[A-Za-z0-9][A-Za-z0-9._-]*\Z)");
    return pattern.search(id).has_value();
}

JournalPolicy journal_policy(const Value& table) {
    JournalPolicy policy;
    policy.record = record::read("JournalConfig", table);
    policy.directory = policy.record.str("directory");
    policy.max_record_bytes = policy.record.integer("max_record_bytes");
    policy.max_journal_bytes = policy.record.integer("max_journal_bytes");
    policy.max_summary_bytes = policy.record.integer("max_summary_bytes");
    policy.max_records = policy.record.integer("max_records");
    if (policy.directory.empty() || policy.directory[0] != '/') record::refuse("journal.directory is an absolute path");
    if (policy.max_record_bytes > policy.max_journal_bytes) record::refuse("journal.max_record_bytes is over max_journal_bytes");
    return policy;
}

Value ledger_row(const std::string& event, const std::string& reason) {
    auto row = Value::object();
    row.set("sequence", 0);
    row.set("event", event);
    row.set("reason", reason);
    return record::read("LedgerRow", row);
}

Value model_identity(const std::string& id, const std::string& revision, const std::string& location) {
    auto identity = Value::object();
    identity.set("model_id", id);
    identity.set("revision", revision);
    identity.set("location", location);
    return identity;
}

void check_row(const Value& row) {
    const auto event = row.str("event");
    const auto only = [&](const char* field, std::initializer_list<const char*> events) {
        if (given(row, field) && std::none_of(events.begin(), events.end(), [&](const char* one) { return event == one; }))
            throw JournalError(std::string(field) + " does not belong to a row of event " + event);
    };
    const std::pair<const char*, const char*> own[] = {
        {"query_reservation", "query_intent"}, {"model_intent", "model_intent"}, {"model_ack", "model_ack"}, {"model_replay", "model_replay"},
        {"model_attempt", "model_attempt"}, {"source_acquisition", "source_acquisition"}, {"scoring_reading", "scoring_source"},
        {"judgment_context", "judgment_context"}, {"retained_source", "retained_source"}, {"transcription_call", "transcription"},
        {"identity_observation", "identity_resolution"}, {"identity_history", "identity_history"}, {"semantic_selection", "semantic_selection"},
        {"intent_reference", "intent_reference"}, {"extraction_attempt", "extraction_attempt"}, {"reference_query", "reference_query"},
        {"reference", "reference"}, {"encoding_call", "encoding"}, {"run_encoding_intent", "run_encoding_intent"},
        {"run_encoding_replay", "run_encoding_replay"}, {"similarity", "scoring"}, {"content_drift", "content_drift"}};
    for (const auto& [field, home] : own) {
        only(field, {home});
        if (event == home && !given(row, field)) throw JournalError("a row of event " + event + " needs its " + field);
    }
    only("query_ack", {"query_ack", "fetch"});
    only("model_decision", {"model_intent"});
    only("scoring_source", {"scoring"});
    only("document_judgment", {"verdict"});
    only("planning_graph", {"plan"});
    only("challenge_use", {"fetch"});
    only("run_encoding_sequence", {"encoding"});
    only("run_encoding_ack", {"encoding"});
    only("dedup", {"duplicate"});
    only("browser_action", {"policy"});
    only("source_refresh", {"policy"});
    only("source_feed", {"extraction"});
    only("retained_failure", {"refusal"});
    // Either what came of it, or why nothing did.
    const std::pair<const char*, const char*> outcomes[] = {{"render", "rendered"}, {"local_input", "local_input"}, {"challenge", "challenge"},
                                                          {"semantic", "semantic_window"}, {"semantic_review", "semantic_review"}};
    for (const auto& [home, field] : outcomes) {
        only(field, {home});
        if (event == home && given(row, field) == given(row, "refusal")) throw JournalError("a row of event " + event + " needs its result or a refusal, not both");
    }
    must(event != "query_ack" || given(row, "query_ack"), "a query_ack row needs its acknowledgement");
    const auto free_of = [&](std::initializer_list<const char*> fields) {
        return row.integer("bytes_read") == 0 && std::none_of(fields.begin(), fields.end(), [&](const char* field) { return given(row, field); });
    };
    const bool model_row = event == "model_intent" || event == "model_ack" || event == "model_replay" || event == "model_attempt";
    must(!model_row || (given(row, "model") && free_of({"transport", "model_call", "refusal"})), "a model call's row holds no fetch and no result of another kind");
    must(event != "query_intent" || free_of({"model", "refusal"}), "a search that is only reserved has no answer yet");
    must((event != "run_encoding_intent" && event != "run_encoding_replay") || (given(row, "model") && free_of({"status", "refusal", "model_call"})),
         "an encoding's reservation or replay holds no other result");
    must(given(row, "rerank_reservation") == (given(row, "model_intent") && row.find("model_intent")->str("phase") == "reranking"),
         "a rerank reservation belongs to a reranking call");
    if (event == "model_ack") {
        const auto& ack = *row.find("model_ack");
        must(ack.integer("intent_sequence") < row.integer("sequence"), "a model answer refers to a later call");
        if (const auto* refused = ack.find("refused_call")) {
            const auto& service = *refused->find("service");
            must(service.str("model_id") == row.find("model")->str("model_id") && service.str("revision") == row.find("model")->str("revision"),
                 "a refused completion names another model");
        }
    }
    if (event == "model_replay") {
        const auto& replay = *row.find("model_replay");
        must(replay.integer("intent_sequence") < replay.integer("ack_sequence") && replay.integer("ack_sequence") < row.integer("sequence"),
             "a reused model answer refers to later rows");
    }
    must(!given(row, "search_response_sha256") ||
             (event == "fetch" && starts_with(row.str("route"), "search:") && !given(row, "refusal") && given(row, "query")),
         "a search answer's digest belongs to an answered search");
    if (event == "encoding") {
        const auto& call = *row.find("encoding_call");
        const auto& service = *call.find("service");
        must(given(row, "model") && row.find("model")->str("model_id") == service.str("model_id") && row.find("model")->str("revision") == service.str("revision"),
             "an encoding's row names another model");
        must((call.str("outcome") == "success") == !given(row, "refusal"), "an encoding's refusal does not fit its outcome");
        if (const auto* ack = row.find("run_encoding_ack"))
            must(*ack->find("result")->find("call") == call && row.integer("run_encoding_sequence", -1) == ack->integer("original_intent_sequence"),
                 "kept vectors belong to another call");
    }
}

Rows JournalReport::rows() const {
    Rows out;
    for (const auto& row : entries) out.push_back(&row);
    return out;
}

long long count_fetches(const Value& config, const Rows& rows) {
    const auto* browser = config.find("human_browser");
    const bool guarded = browser && browser->is_object() && given(*browser, "navigation");
    return std::count_if(rows.begin(), rows.end(), [&](const auto* row) {
        const auto event = row->str("event");
        const auto* query = row->find("query_reservation");
        return given(*row, "browser_action") || event == "challenge" || (query && given(*query, "fetch_reservation")) ||
               (event == "fetch" && !given(*row, "query_ack") && !(guarded && row->str("route") == "human_browser_dom"));
    });
}

std::string entry_digest(const std::string& previous, const Value& row) {
    auto entry = Value::object();
    entry.set("schema", "chimera.run-journal-entry/1");
    entry.set("previous_sha256", previous);
    entry.set("row", row);
    return sha256_hex(record::canonical(entry));
}

JournalReport read_journal(const JournalPolicy& policy, const std::string& run_id) {
    return carried("reading the run log", [&] {
        const auto path = run_path(policy, run_id);
        check_private_directory(policy.directory);
        check_private_directory(path);
        JournalReport report;
        const auto header = retained::read(path + "/header.json", policy.max_record_bytes);
        report.header = record::parse("JournalHeader", header);
        report.header_sha256 = sha256_hex(header);
        must(record::canonical(report.header) == header, "the header was not written by a collector");
        must(report.header.str("run_id") == run_id, "the header names another run");
        must(record::same(report.header.find("config")->find("journal"), &policy.record), "the run was logged under another [journal] policy");
        report.last_entry_sha256 = report.header_sha256;
        std::string line;
        const auto ledger = retained::required(path + "/ledger.jsonl");
        const auto read = retained::scan_ledger(ledger, policy.max_journal_bytes, policy.max_record_bytes, [&](std::string_view data) {
            report.bytes += static_cast<long long>(data.size());
            while (!data.empty()) {
                const auto end = data.find('\n');
                const auto count = end == data.npos ? data.size() : end + 1;
                must(line.size() + count <= static_cast<size_t>(policy.max_record_bytes), "a line is over max_record_bytes");
                line.append(data.substr(0, end));
                data.remove_prefix(count);
                if (end == data.npos) break;
                const auto entry = record::parse("JournalEntry", line);
                const auto& row = *entry.find("row");
                must(record::canonical(entry) == line, "a line was not written by a collector");
                must(static_cast<long long>(report.entries.size()) < policy.max_records, "the log has more lines than max_records");
                must(entry.str("previous_sha256") == report.last_entry_sha256 &&
                     row.integer("sequence") == static_cast<int64_t>(report.entries.size()), "a line does not follow from the one before it");
                check_row(row);
                report.entries.push_back(row);
                report.last_entry_sha256 = sha256_hex(line);
                line.clear();
            }
        });
        report.stored_bytes = read.stored;
        report.incomplete_tail = read.incomplete || !line.empty();
        const auto rows = report.rows();
        const auto& config = *report.header.find("config");
        check_model_rows(config, rows, report.header);
        ai::check_encoding_rows(config, rows, &report.header);
        check_query_rows(config, rows);
        if (retained::locate(path + "/summary.json")) {
            const auto summary = retained::read(path + "/summary.json", policy.max_summary_bytes);
            report.summary = record::parse("JournalSummary", summary);
            must(record::canonical(report.summary) == summary, "the summary was not written by a collector");
            check_summary(report, rows);
        }
        return report;
    });
}

RunJournal::RunJournal(const JournalPolicy& policy, const std::string& run_id)
    : policy_(policy), run_id_(run_id), path_(run_path(policy, run_id)) {}

std::unique_ptr<RunJournal> RunJournal::start(const JournalPolicy& policy, const std::string& run_id, const Value& goal,
                                              const Value& config, const Value& judge) {
    return carried("opening the run log", [&] {
        require_unfenced(policy.directory);
        std::unique_ptr<RunJournal> journal(new RunJournal(policy, run_id));
        journal->compressed_ = retained::compress(retained::Store::journal);
        auto header = Value::object();
        header.set("schema", "chimera.run-journal-header/1");
        header.set("run_id", run_id);
        header.set("goal", goal);
        header.set("config", config);
        header.set("judge", judge);
        journal->header_ = record::read("JournalHeader", header);
        must(record::same(config.find("journal"), &policy.record), "the recipe does not hold its [journal] policy");
        const auto bytes = record::canonical(journal->header_);
        must(static_cast<long long>(bytes.size()) <= policy.max_record_bytes, "the run's recipe is over max_record_bytes");
        journal->header_sha256_ = journal->previous_ = sha256_hex(bytes);
        make_dirs(policy.directory, 0700);
        check_private_directory(policy.directory);
        if (::mkdir(journal->path_.c_str(), 0700)) {
            if (errno == EEXIST) throw RunHasLog("run " + run_id + " already has a log");
            throw JournalError("making the log of run " + run_id + " failed: " + std::strerror(errno));
        }
        sync_directory(policy.directory);
        retained::save(journal->path_ + "/header.json", bytes, journal->compressed_);
        journal->ledger_ = journal->path_ + (journal->compressed_ ? "/ledger.jsonl.bgz" : "/ledger.jsonl");
        journal->lease_.reset(::open(journal->ledger_.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_APPEND | O_NOFOLLOW | O_CLOEXEC, 0600));
        must(journal->lease_ && !::flock(journal->lease_.get(), LOCK_EX | LOCK_NB) && !::fsync(journal->lease_.get()), "the log file cannot be made");
        sync_directory(journal->path_);
        return journal;
    });
}

std::unique_ptr<RunJournal> RunJournal::resume(const JournalPolicy& policy, const std::string& run_id, const Value& expected) {
    return carried("reopening the run log", [&] {
        require_unfenced(policy.directory);
        std::unique_ptr<RunJournal> journal(new RunJournal(policy, run_id));
        check_private_directory(policy.directory);
        check_private_directory(journal->path_);
        const auto ledger = retained::required(journal->path_ + "/ledger.jsonl");
        must(ledger.extension() != ".gz", "a single compressed archive cannot accept new entries");
        journal->ledger_ = ledger.string();
        journal->compressed_ = ledger.extension() == ".bgz";
        const auto limit = journal->compressed_ ? retained::storage_limit(policy.max_journal_bytes) : policy.max_journal_bytes;
        journal->lease_ = open_private_file(journal->ledger_, O_WRONLY | O_APPEND, limit);
        must(!::flock(journal->lease_.get(), LOCK_EX | LOCK_NB), "another process is writing this log");
        auto report = read_journal(policy, run_id);
        must(!report.complete(), "the run was sealed");
        must(!report.incomplete_tail, "the last line was cut off; the log is kept as it is");
        must(expected.is_null() || record::read("JournalHeader", expected) == report.header, "the run began with another recipe, goal or judge");
        journal->header_ = std::move(report.header);
        journal->header_sha256_ = report.header_sha256;
        journal->previous_ = report.last_entry_sha256;
        journal->rows_ = std::move(report.entries);
        journal->bytes_ = report.bytes;
        journal->stored_bytes_ = report.stored_bytes;
        journal->active();
        return journal;
    });
}

void RunJournal::active() const {
    must(!closed_, "the log is sealed");
    if (!failed_.empty()) throw JournalError("it takes no more, since " + failed_);
    refuse_symlinks(path_);
    check_private_directory(policy_.directory);
    check_private_directory(path_);
    struct stat held, named;
    must(!::fstat(lease_.get(), &held) && !::lstat(ledger_.c_str(), &named) && held.st_dev == named.st_dev &&
             held.st_ino == named.st_ino && held.st_size == stored_bytes_ && retained::required(path_ + "/ledger.jsonl") == ledger_,
         "the log file was replaced or written by someone else");
}

Rows RunJournal::list() const {
    Rows out;
    for (const auto& row : rows_) out.push_back(&row);
    return out;
}

Rows RunJournal::rows() const {
    std::lock_guard guard(mu_);
    return list();
}

long long RunJournal::size() const {
    std::lock_guard guard(mu_);
    return static_cast<long long>(rows_.size());
}

void RunJournal::check_open() const {
    std::lock_guard guard(mu_);
    carried("the run log", [&] { active(); });
}

void RunJournal::check_capacity(const std::vector<long long>& record_bytes) const {
    std::lock_guard guard(mu_);
    carried("the run log", [&] {
        active();
        long long total = bytes_;
        for (const auto bytes : record_bytes) {
            must(bytes <= policy_.max_record_bytes, "a record would be over max_record_bytes");
            total += bytes;
        }
        must(static_cast<long long>(rows_.size() + record_bytes.size()) <= policy_.max_records && total <= policy_.max_journal_bytes, "the run log has no room left");
    });
}

void RunJournal::write(std::vector<Value> added) {
    try {
        carried("writing the run log", [&] {
            active();
            std::string data;
            long long logical = 0;
            auto previous = previous_;
            for (auto& row : added) {
                row.set("sequence", static_cast<long long>(rows_.size()) + (&row - added.data()));
                row = record::read("LedgerRow", row);
                check_row(row);
                auto entry = Value::object();
                entry.set("schema", "chimera.run-journal-entry/1");
                entry.set("previous_sha256", previous);
                entry.set("row", row);
                const auto line = record::canonical(entry);
                must(static_cast<long long>(line.size()) < policy_.max_record_bytes, "a record is over max_record_bytes");
                previous = sha256_hex(line);
                logical += static_cast<long long>(line.size()) + 1;
                if (compressed_) data += gzip_deterministic(line + "\n");
                else data += line + "\n";
            }
            must(static_cast<long long>(rows_.size() + added.size()) <= policy_.max_records && logical <= policy_.max_journal_bytes - bytes_,
                 "the run log is full");
            if (compressed_)
                must(static_cast<long long>(data.size()) <= retained::storage_limit(policy_.max_journal_bytes) - stored_bytes_,
                     "the stored run log is full");
            write_and_sync(lease_.get(), data);
            bytes_ += logical;
            stored_bytes_ += static_cast<long long>(data.size());
            previous_ = previous;
            for (auto& row : added) rows_.push_back(std::move(row));
        });
    } catch (const std::exception& e) {
        if (failed_.empty()) failed_ = e.what();
        throw;
    }
}

long long RunJournal::append(Value row) {
    std::lock_guard guard(mu_);
    write({std::move(row)});
    return static_cast<long long>(rows_.size()) - 1;
}

void RunJournal::append_all(std::vector<Value> rows) {
    std::lock_guard guard(mu_);
    if (!rows.empty()) write(std::move(rows));
}

long long RunJournal::append(const std::function<Value(const Rows&)>& make) {
    std::lock_guard guard(mu_);
    carried("the run log", [&] { active(); });
    write({make(list())});
    return static_cast<long long>(rows_.size()) - 1;
}

void RunJournal::finish(const Value& receipt, json::Array documents, json::Array retained) {
    std::lock_guard guard(mu_);
    try {
        carried("sealing the run log", [&] {
            active();
            auto summary = Value::object();
            summary.set("schema", retained.empty() ? "chimera.run-journal-summary/1" : "chimera.run-journal-summary/2");
            summary.set("run_id", run_id_);
            summary.set("header_sha256", header_sha256_);
            summary.set("last_entry_sha256", previous_);
            summary.set("ledger_rows", static_cast<long long>(rows_.size()));
            summary.set("receipt", receipt);
            summary.set("documents", std::move(documents));
            summary.set("retained_documents", std::move(retained));
            summary = record::read("JournalSummary", summary);
            // What is on the disk is what gets sealed, not this process's memory of it.
            auto report = read_journal(policy_, run_id_);
            must(!report.complete() && !report.incomplete_tail && report.last_entry_sha256 == previous_, "the log on the disk is not the one that was written");
            report.summary = summary;
            check_summary(report, report.rows());
            const auto bytes = record::canonical(summary);
            must(static_cast<long long>(bytes.size()) <= policy_.max_summary_bytes, "the summary is over max_summary_bytes");
            retained::save(path_ + "/summary.json", bytes, compressed_);
        });
    } catch (const std::exception& e) {
        if (failed_.empty()) failed_ = e.what();
        throw;
    }
    closed_ = true;
    lease_.reset();
}

}  // namespace ghn
