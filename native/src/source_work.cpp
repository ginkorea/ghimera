#include "source_work.hpp"

#include <tuple>
#include <algorithm>
#include <cctype>
#include <set>

#include "record_shapes.hpp"
#include "url.hpp"
#include "util.hpp"

namespace ghn {

using json::Value;
using record::given;

namespace {

void must(bool holds, const std::string& why) {
    if (!holds) throw SourceWorkError(why);
}

int port_of(const Url& url) { return url.port() > 0 ? url.port() : url.scheme == "https" ? 443 : 80; }
bool terminal(const std::string& state) { return state == "processed" || state == "refused" || state == "cancelled"; }
bool local(const Value& request) { return request.str("schema") == "ghimera.local-source-request/1"; }

std::string address_of(const Value& request) { return local(request) ? request.find("seed")->str("path") : request.str("url"); }

// Two queued entries for one page would leave open which one counts.
std::string coordinates(const Value& request) {
    return (local(request) ? "local\n" : "web\n") + address_of(request) + "\n" + std::to_string(request.integer("depth"));
}

bool in_scope(const Value& request) {
    const auto url = request.str("url");
    const auto parts = url_split(url);
    const auto& scope = *request.find("scope");
    const auto host = url_host(url);
    const auto& hosts = scope.find("allowed_hosts")->as_array();
    const auto& ports = scope.find("allowed_ports")->as_array();
    return (parts.scheme == "http" || parts.scheme == "https") && parts.netloc.find('@') == std::string::npos &&
           std::none_of(url.begin(), url.end(), [](unsigned char c) { return c < 33; }) &&
           std::any_of(hosts.begin(), hosts.end(), [&](const auto& one) { return one.as_string() == host; }) &&
           std::any_of(ports.begin(), ports.end(), [&](const auto& one) { return one.as_int() == port_of(parts); }) &&
           request.integer("depth") <= scope.integer("max_depth");
}

Value request_record(const Value& raw) { return record::read(local(raw) ? "LocalSourceRequest" : "SourceRequest", raw); }

void check_operation(const Value& item) {
    const auto state = item.str("state");
    const auto& request = *item.find("request");
    const bool retained = item.str("schema") == "ghimera.retained-source-operation/1";
    must(terminal(state) == given(item, "ledger_end") && terminal(state) == given(item, "finished_at"), "an operation's end does not fit its state");
    must(!given(item, "ledger_end") || item.integer("ledger_end") >= item.integer("ledger_start"), "an operation ends before it starts");
    must(given(item, "reason") == (state == "refused" || state == "cancelled"), "a refused operation needs its reason, and no other has one");
    if (retained) {
        const auto& original = *item.find("original");
        must(request.str("url") == original.find("document")->str("url") && *request.find("origin") == *original.find("origin"), "a kept original belongs to another request");
        return;
    }
    const auto* page = item.find("page");
    const bool held = page && !page->is_null();
    must(held == given(item, "acquired_at"), "an original has no time of arrival");
    must(state == "fetching" ? !held : state == "refused" || state == "cancelled" || held, "an operation's original does not fit its state");
    must(local(request) || in_scope(request), "an operation's page is outside its own scope");
    if (held) {
        must(page->str("url") == (local(request) ? local_address(request) : request.str("url")), "an original belongs to another page");
        must(given(*page, "local_input") == local(request), "a page and a file of the owner's were mixed up");
    }
    if (given(item, "result")) {
        const auto& result = *item.find("result");
        must(state == "processed" && result.str("url") == page->str("final_url") && result.str("raw") == page->str("body"), "a result was not made of this original");
    }
}

}  // namespace

Value source_work_policy(const Value& table) {
    const auto policy = record::read("SourceWorkConfig", table);
    const auto operation = policy.integer("max_operation_bytes"), store = policy.integer("max_store_bytes");
    if (policy.integer("max_page_bytes") + policy.integer("max_result_bytes") >= operation)
        record::refuse("source_work.max_operation_bytes must be over max_page_bytes and max_result_bytes together");
    if (operation > store) record::refuse("source_work.max_operation_bytes is over max_store_bytes");
    if (const auto* frontier = policy.find("frontier")) {
        if (frontier->integer("max_entry_bytes") > frontier->integer("max_frontier_bytes")) record::refuse("source_work.frontier.max_entry_bytes is over max_frontier_bytes");
        if (frontier->integer("max_frontier_bytes") > store || operation + frontier->integer("max_entry_bytes") > store)
            record::refuse("source_work.frontier does not fit in max_store_bytes");
    }
    return policy;
}

std::string local_address(const Value& request) { return "urn:ghimera:local:" + request.find("seed")->str("sha256"); }

Value source_request(const std::string& url, const std::vector<std::string>& content_types) {
    const auto parts = url_split(url);
    auto scope = Value::object();
    auto hosts = Value::array(), types = Value::array(), ports = Value::array();
    hosts.push(url_host(url));
    for (const auto& type : content_types) types.push(type);
    if (content_types.empty()) types.push("*/*");
    ports.push(port_of(parts));
    scope.set("allowed_hosts", std::move(hosts));
    scope.set("max_depth", 0);
    scope.set("content_types", std::move(types));
    scope.set("allowed_ports", std::move(ports));
    auto request = Value::object();
    request.set("url", url);
    request.set("scope", std::move(scope));
    request.set("depth", 0);
    request.set("reference_hops", 0);
    request.set("reference_origin", {});
    return record::read("SourceRequest", request);
}

SourceWork::SourceWork(const JournalPolicy& journal, std::string run_id, const Value& config, const std::string& header_sha256, bool create)
    : run_id_(std::move(run_id)), header_sha256_(header_sha256), journal_(journal), policy_(source_work_policy(*config.find("source_work"))) {
    // The Python core's store has a form, and a table of its own, for each place it can go on from. This program keeps
    // that place beside the store, so the table stays empty.
    std::string places;
    int form = 1;
    if (const auto* recovery = config.find("research_recovery"); recovery && recovery->is_object())
        for (const auto& [name, own, columns] : {std::tuple{"source_completion", 2, "operation_id TEXT NOT NULL, operation_sha256 TEXT NOT NULL, "}, {"source_acquisition", 3, ""}, {"source_processing", 4, ""}})
            if (given(*recovery, name)) {
                form = own;
                places += std::string("CREATE TABLE ") + name + "(id INTEGER PRIMARY KEY CHECK(id=1), " + columns + "payload BLOB NOT NULL, sha256 TEXT NOT NULL);";
            }
    form_ = "ghimera.source-work-store/" + std::to_string(form);
    database_ = std::make_unique<PrivateDatabase>(journal.directory + "/" + run_id_ + "/source-work", "operations.sqlite",
                                                  policy_.find("database_timeout_seconds")->as_number(), create);
    if (create) {
        must(database_->take_writer(), "the new store is already taken");
        database_->script("PRAGMA page_size=512");
        database_->transaction([&] {
            database_->script("CREATE TABLE binding(id INTEGER PRIMARY KEY CHECK(id=1), schema TEXT NOT NULL, header TEXT NOT NULL, operation_count INTEGER NOT NULL);"
                              "CREATE TABLE operations(id TEXT PRIMARY KEY, sequence INTEGER UNIQUE NOT NULL, payload BLOB NOT NULL, sha256 TEXT NOT NULL);");
            Sql(database_->db(), "INSERT INTO binding VALUES(1,?,?,0)").text(form_).text(header_sha256_).run();
            if (!places.empty()) database_->script(places);
            if (policy_.has("frontier"))
                database_->script("CREATE TABLE frontier_binding(id INTEGER PRIMARY KEY CHECK(id=1), schema TEXT NOT NULL, entry_count INTEGER NOT NULL);"
                                  "CREATE TABLE frontier(id TEXT PRIMARY KEY, sequence INTEGER UNIQUE NOT NULL, payload BLOB NOT NULL, sha256 TEXT NOT NULL);"
                                  "INSERT INTO frontier_binding VALUES(1,'ghimera.source-frontier-store/1',0);");
        });
        database_->seal_directory();
    }
    load();
}

std::unique_ptr<SourceWork> SourceWork::create(const RunJournal& journal) {
    const auto& config = journal.config();
    if (!given(config, "source_work")) throw std::invalid_argument("keeping originals needs [source_work] in the run's recipe");
    return std::unique_ptr<SourceWork>(new SourceWork(journal.policy(), journal.header().str("run_id"), config, journal.header_sha256(), true));
}

std::unique_ptr<SourceWork> SourceWork::open(const JournalPolicy& policy, const std::string& run_id) {
    const auto journal = read_journal(policy, run_id);
    const auto& config = *journal.header.find("config");
    must(given(config, "source_work"), "the run kept no originals");
    return std::unique_ptr<SourceWork>(new SourceWork(policy, run_id, config, journal.header_sha256, false));
}

bool SourceWork::take_over() {
    std::lock_guard guard(mu_);
    if (!database_->take_writer()) return false;
    load();
    return true;
}

Value SourceWork::checked(const std::string& id, const std::string& payload, const std::string& sha256, long long sequence) const {
    must(sha256_hex(payload) == sha256, "an operation was changed after it was written");
    Value raw;
    try { raw = json::parse(payload); }
    catch (const std::exception&) { must(false, "an operation is not readable"); }
    auto item = record::read(raw.str("schema") == "ghimera.retained-source-operation/1" ? "RetainedSourceOperation" : "SourceOperation", raw);
    must(item.str("operation_id") == id && record::digest(*item.find("request")) == id && item.integer("sequence") == sequence, "an operation stands in another's place");
    check_operation(item);
    return item;
}

long long SourceWork::reserved(const Value& operation, size_t bytes) const {
    // Work in progress holds the room for its largest answer and result, before the request.
    return terminal(operation.str("state")) ? static_cast<long long>(bytes) : policy_.integer("max_operation_bytes");
}

void SourceWork::load() {
    database_->check();
    known_.clear();
    reserved_ = 0;
    auto* db = database_->db();
    // One view of all the tables, also while the run that owns them goes on writing.
    database_->script("BEGIN");
    const std::unique_ptr<PrivateDatabase, void (*)(PrivateDatabase*)> view(database_.get(), [](PrivateDatabase* held) { held->script("ROLLBACK"); });
    Sql binding(db, "SELECT schema,header,operation_count FROM binding WHERE id=1");
    must(binding.step() && binding.bytes(0) == form_ && binding.bytes(1) == header_sha256_, "the store belongs to another run or was made by another kind of run");
    Sql wide(db, "SELECT 1 FROM operations WHERE length(payload)>? LIMIT 1");
    must(!wide.integer(policy_.integer("max_operation_bytes")).step(), "an operation is over max_operation_bytes");
    // One at a time: a run's originals together can be far larger than memory.
    Sql rows(db, "SELECT id,sequence,payload,sha256 FROM operations ORDER BY sequence");
    while (rows.step()) {
        const auto payload = rows.bytes(2);
        const auto item = checked(rows.bytes(0), payload, rows.bytes(3), rows.number(1));
        must(rows.number(1) == static_cast<long long>(known_.size()), "an operation is missing");
        const auto held = reserved(item, payload.size());
        known_.emplace(rows.bytes(0), Known{rows.number(1), held, item.str("state")});
        reserved_ += held;
    }
    must(static_cast<long long>(known_.size()) == binding.number(2), "an operation is missing");
    must(static_cast<int64_t>(known_.size()) <= policy_.integer("max_operations"), "the store holds more than max_operations");
    queue_.clear();
    frontier_bytes_ = 0;
    for (auto& entry : frontier()) {
        frontier_bytes_ += static_cast<long long>(record::text(entry).size());
        queue_.emplace(entry.str("entry_id"), std::move(entry));
    }
    must(reserved_ + frontier_bytes_ <= policy_.integer("max_store_bytes"), "the store is over max_store_bytes");
}

Value SourceWork::read(const std::string& id) const {
    Sql row(database_->db(), "SELECT payload,sha256,sequence FROM operations WHERE id=?");
    must(row.text(id).step(), "there is no such operation");
    return checked(id, row.bytes(0), row.bytes(1), row.number(2));
}

void SourceWork::write(Value operation) {
    must(database_->writing(), "this process does not own the store");
    const auto item = record::read(operation.str("schema") == "ghimera.retained-source-operation/1" ? "RetainedSourceOperation" : "SourceOperation", operation);
    check_operation(item);
    const auto id = item.str("operation_id");
    const auto before = known_.find(id);
    const bool fresh = before == known_.end();
    must(!fresh || static_cast<int64_t>(known_.size()) < policy_.integer("max_operations"), "the run has used up source_work.max_operations");
    const auto size_of = [&](const char* key) { return given(item, key) ? static_cast<int64_t>(record::text(*item.find(key)).size()) : 0; };
    must(size_of("page") <= policy_.integer("max_page_bytes") && size_of("original") <= policy_.integer("max_page_bytes"), "the original is over source_work.max_page_bytes");
    must(size_of("result") <= policy_.integer("max_result_bytes"), "the result is over source_work.max_result_bytes");
    const auto payload = record::text(item);
    must(static_cast<int64_t>(payload.size()) <= policy_.integer("max_operation_bytes"), "the operation is over source_work.max_operation_bytes");
    const auto held = reserved(item, payload.size());
    const auto total = reserved_ + held - (fresh ? 0 : before->second.reserved);
    must(total + frontier_bytes_ <= policy_.integer("max_store_bytes"), "the run has used up source_work.max_store_bytes");
    database_->transaction([&] {
        if (fresh) {
            Sql(database_->db(), "INSERT INTO operations VALUES(?,?,?,?)").text(id).integer(item.integer("sequence")).blob(payload).text(sha256_hex(payload)).run();
            Sql(database_->db(), "UPDATE binding SET operation_count=operation_count+1 WHERE id=1").run();
        } else {
            Sql(database_->db(), "UPDATE operations SET payload=?,sha256=? WHERE id=?").blob(payload).text(sha256_hex(payload)).text(id).run();
        }
    });
    reserved_ = total;
    known_[id] = {item.integer("sequence"), held, item.str("state")};
}

std::string SourceWork::begin(const Value& raw, long long ledger_start) {
    std::lock_guard guard(mu_);
    const auto request = request_record(raw);
    const auto id = record::digest(request);
    must(!known_.contains(id), "this run has read that page already");
    if (policy_.has("frontier")) {
        const auto entry = queue_.find(id);
        must(entry != queue_.end() && !given(entry->second, "discard_reason"), "the page was not queued");
    }
    auto item = Value::object();
    item.set("schema", "ghimera.source-operation/1");
    item.set("operation_id", id);
    item.set("sequence", static_cast<long long>(known_.size()));
    item.set("request", request);
    item.set("state", "fetching");
    item.set("ledger_start", ledger_start);
    item.set("started_at", now_seconds());
    for (const char* key : {"ledger_end", "acquired_at", "finished_at", "page", "result", "reason"}) item.set(key, {});
    write(std::move(item));
    return id;
}

void SourceWork::acquired(const std::string& id, const Value& page) {
    std::lock_guard guard(mu_);
    auto item = read(id);
    must(item.str("state") == "fetching", "that page's original is here already");
    item.set("state", "acquired");
    item.set("page", record::read("Page", page));
    item.set("acquired_at", now_seconds());
    write(std::move(item));
}

void SourceWork::processing(const std::string& id) {
    std::lock_guard guard(mu_);
    auto item = read(id);
    must(item.str("state") == "acquired", "only an original that has just come in can be worked on");
    item.set("state", "processing");
    write(std::move(item));
}

void SourceWork::end(const std::string& id, const std::string& state, const std::string& reason, long long ledger_end, const Value& result) {
    auto item = read(id);
    must(!terminal(item.str("state")), "that operation has ended already");
    must(state != "processed" || item.str("state") == "processing", "that original was not being worked on");
    item.set("state", state);
    item.set("ledger_end", ledger_end);
    item.set("finished_at", now_seconds());
    item.set("reason", reason.empty() ? Value() : Value(reason));
    if (!result.is_null()) item.set("result", result);
    write(std::move(item));
}

void SourceWork::processed(const std::string& id, long long ledger_end, const Value& result) {
    std::lock_guard guard(mu_);
    end(id, "processed", "", ledger_end, result);
}

void SourceWork::refused(const std::string& id, const std::string& reason, long long ledger_end, bool cancelled) {
    std::lock_guard guard(mu_);
    end(id, cancelled ? "cancelled" : "refused", reason, ledger_end, {});
}

std::string SourceWork::retained(const Value& original, long long ledger_start) {
    std::lock_guard guard(mu_);
    auto request = Value::object();
    request.set("schema", "ghimera.retained-source-request/1");
    request.set("url", original.find("document") ? original.find("document")->str("url") : "");
    request.set("origin", original.find("origin") ? *original.find("origin") : Value());
    request = record::read("RetainedSourceRequest", request);
    const auto id = record::digest(request);
    must(!known_.contains(id), "this run has taken that original in already");
    const auto now = now_seconds();
    auto item = Value::object();
    item.set("schema", "ghimera.retained-source-operation/1");
    item.set("operation_id", id);
    item.set("sequence", static_cast<long long>(known_.size()));
    item.set("request", request);
    item.set("state", "acquired");
    item.set("ledger_start", ledger_start);
    item.set("started_at", now);
    item.set("acquired_at", now);
    item.set("original", original);
    for (const char* key : {"ledger_end", "finished_at", "reason"}) item.set(key, {});
    write(std::move(item));
    return id;
}

std::vector<Value> SourceWork::frontier() const {
    std::vector<Value> out;
    const auto* policy = policy_.find("frontier");
    if (!policy) return out;
    Sql binding(database_->db(), "SELECT schema,entry_count FROM frontier_binding WHERE id=1");
    Sql wide(database_->db(), "SELECT 1 FROM frontier WHERE length(payload)>? LIMIT 1");
    must(binding.step() && binding.bytes(0) == "ghimera.source-frontier-store/1" && !wide.integer(policy->integer("max_entry_bytes")).step(), "the queue is not a run's queue, or an entry is too large");
    Sql rows(database_->db(), "SELECT id,sequence,payload,sha256 FROM frontier ORDER BY sequence");
    std::set<std::string> places;
    while (rows.step()) {
        const auto payload = rows.bytes(2);
        must(sha256_hex(payload) == rows.bytes(3), "a queued page was changed");
        auto entry = record::parse("SourceFrontierEntry", payload);
        must(entry.str("entry_id") == rows.bytes(0) && record::digest(*entry.find("request")) == rows.bytes(0) && entry.integer("sequence") == rows.number(1) &&
                 rows.number(1) == static_cast<long long>(out.size()) && places.insert(coordinates(*entry.find("request"))).second,
             "the queue is out of order");
        must(given(entry, "discard_reason") == given(entry, "ledger_end") && (!given(entry, "ledger_end") || entry.integer("ledger_end") >= entry.integer("ledger_start")),
             "a discarded page lacks its reason or its place in the log");
        out.push_back(std::move(entry));
    }
    must(static_cast<long long>(out.size()) == binding.number(1) && static_cast<int64_t>(out.size()) <= policy->integer("max_entries"), "a queued page is missing, or there are too many");
    return out;
}

void SourceWork::write_frontier(const std::vector<Value>& entries) {
    must(database_->writing(), "this process does not own the store");
    const auto& policy = *policy_.find("frontier");
    auto total = frontier_bytes_;
    auto after = queue_;
    std::map<std::string, std::string> places;
    for (const auto& [id, entry] : queue_) places.emplace(coordinates(*entry.find("request")), id);
    std::vector<std::pair<const Value*, bool>> changes;
    for (const auto& entry : entries) {
        const auto id = entry.str("entry_id");
        const auto before = after.find(id);
        const auto bytes = static_cast<long long>(record::text(entry).size());
        const auto place = places.emplace(coordinates(*entry.find("request")), id);
        must(place.first->second == id, "that page is queued already, with another scope or origin");
        total += bytes - (before == after.end() ? 0 : static_cast<long long>(record::text(before->second).size()));
        must((before != after.end() || static_cast<int64_t>(after.size()) < policy.integer("max_entries")) && bytes <= policy.integer("max_entry_bytes") &&
                 total <= policy.integer("max_frontier_bytes") && reserved_ + total <= policy_.integer("max_store_bytes"),
             "the run has used up source_work.frontier");
        changes.emplace_back(&entry, before == after.end());
        after.insert_or_assign(id, entry);
    }
    if (changes.empty()) return;
    database_->transaction([&] {
        for (const auto& [entry, fresh] : changes) {
            const auto payload = record::text(*entry);
            Sql(database_->db(), "INSERT INTO frontier VALUES(?,?,?,?) ON CONFLICT(id) DO UPDATE SET payload=excluded.payload,sha256=excluded.sha256")
                .text(entry->str("entry_id")).integer(entry->integer("sequence")).blob(payload).text(sha256_hex(payload)).run();
            if (fresh) Sql(database_->db(), "UPDATE frontier_binding SET entry_count=entry_count+1 WHERE id=1").run();
        }
    });
    queue_ = std::move(after);
    frontier_bytes_ = total;
}

void SourceWork::enqueue(const std::vector<Value>& requests, double priority, long long ledger_start) {
    std::lock_guard guard(mu_);
    if (!policy_.has("frontier")) return;
    std::vector<Value> entries;
    for (const auto& raw : requests) {
        const auto request = local(raw) ? record::read("LocalSourceRequest", raw) : record::read("SourceCoordinates", raw);
        const auto id = record::digest(request);
        const auto before = queue_.find(id);
        if (known_.contains(id) || std::any_of(entries.begin(), entries.end(), [&](const auto& one) { return one.str("entry_id") == id; })) continue;
        if (before != queue_.end()) {
            must(!given(before->second, "discard_reason"), "a page that was discarded is not queued again");
            if (before->second.find("priority")->as_number() <= priority) continue;  // the most urgent wish stands
            auto entry = before->second;
            entry.set("priority", priority);
            entries.push_back(record::read("SourceFrontierEntry", entry));
            continue;
        }
        auto entry = Value::object();
        entry.set("schema", "ghimera.source-frontier-entry/1");
        entry.set("entry_id", id);
        entry.set("sequence", static_cast<long long>(queue_.size()) + std::count_if(entries.begin(), entries.end(), [&](const auto& one) { return !queue_.contains(one.str("entry_id")); }));
        entry.set("request", request);
        entry.set("priority", priority);
        entry.set("queued_at", now_seconds());
        entry.set("ledger_start", ledger_start);
        entries.push_back(record::read("SourceFrontierEntry", entry));
    }
    write_frontier(entries);
}

void SourceWork::discard(const Value& raw, const std::string& reason, long long ledger_end) {
    std::lock_guard guard(mu_);
    const auto id = record::digest(local(raw) ? record::read("LocalSourceRequest", raw) : record::read("SourceCoordinates", raw));
    if (!policy_.has("frontier") || known_.contains(id)) return;
    const auto before = queue_.find(id);
    must(before != queue_.end(), "the page was not queued");
    if (given(before->second, "discard_reason")) return;
    auto entry = before->second;
    entry.set("discard_reason", reason);
    entry.set("ledger_end", ledger_end);
    write_frontier({record::read("SourceFrontierEntry", entry)});
}

std::vector<Value> SourceWork::queued() const {
    std::lock_guard guard(mu_);
    std::vector<Value> out;
    for (const auto& [id, entry] : queue_)
        if (!known_.contains(id) && !given(entry, "discard_reason")) out.push_back(entry);
    std::sort(out.begin(), out.end(), [](const auto& a, const auto& b) { return a.integer("sequence") < b.integer("sequence"); });
    return out;
}

std::optional<std::string> SourceWork::state(const std::string& id) const {
    std::lock_guard guard(mu_);
    const auto found = known_.find(id);
    return found == known_.end() ? std::nullopt : std::optional(found->second.state);
}

Value SourceWork::operation(const std::string& id) const {
    std::lock_guard guard(mu_);
    return read(id);
}

std::vector<std::string> SourceWork::unfinished() const {
    std::lock_guard guard(mu_);
    std::vector<std::pair<long long, std::string>> open;
    for (const auto& [id, item] : known_)
        if (!terminal(item.state)) open.emplace_back(item.sequence, id);
    std::sort(open.begin(), open.end());
    std::vector<std::string> out;
    for (auto& [_, id] : open) out.push_back(std::move(id));
    return out;
}

std::vector<std::string> SourceWork::operations() const {
    std::lock_guard guard(mu_);
    std::vector<std::string> out(known_.size());
    for (const auto& [id, item] : known_) out[static_cast<size_t>(item.sequence)] = id;
    return out;
}

SourceWork::Report SourceWork::report() const {
    std::lock_guard guard(mu_);
    Report out;
    const auto rows = static_cast<long long>(read_journal(journal_, run_id_).entries.size());
    out.writer_active = database_->writing() || !database_->take_writer();
    const bool borrowed = !out.writer_active;
    const auto in_log = [&](const Value& item) {
        must(item.integer("ledger_start") <= rows && (!given(item, "ledger_end") || item.integer("ledger_end") <= rows), "an operation counts rows that the run's log does not have");
    };
    for (const auto& [id, _] : known_) in_log(read(id));
    for (const auto& [_, entry] : queue_) in_log(entry);
    out.operations = static_cast<long long>(known_.size());
    out.frontier = policy_.has("frontier");
    for (const auto& entry : queued()) ++(local(*entry.find("request")) ? out.local_queued : out.queued);
    if (!out.writer_active) out.unresolved = unfinished();
    if (borrowed) database_->release_writer();
    return out;
}

}  // namespace ghn
