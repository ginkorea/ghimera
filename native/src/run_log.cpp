#include "run_log.hpp"

#include <algorithm>

#include "item.hpp"
#include "record_shapes.hpp"
#include "run_steps.hpp"
#include "url.hpp"
#include "util.hpp"

namespace ghn {

using json::Value;
using record::given;

namespace {

// The refusal codes of the records are a closed list; the collector's own word stands beside them.
std::string refusal_code(const std::string& reason) {
    static const std::map<std::string, std::string> codes{
        {"robots_disallowed", "robots_disallowed"}, {"robots_wait", "robots_disallowed"}, {"out_of_scope", "out_of_scope"},
        {"redirect_out_of_scope", "out_of_scope"}, {"port_not_allowed", "out_of_scope"}, {"invalid_url", "out_of_scope"},
        {"terms_undecided", "out_of_scope"}, {"terms_refused", "out_of_scope"}, {"tor_out_of_scope", "out_of_scope"},
        {"content_type_unwanted", "content_type_unwanted"}, {"extraction_failed", "extraction_failed"}, {"tor_unavailable", "tor_unavailable"},
        {"session_unavailable", "source_session_unavailable"}, {"search_failed", "search_unavailable"}, {"search_limit", "search_unavailable"},
        {"search_unavailable", "search_unavailable"}, {"sink_failed", "adapter_contract"}, {"site_failed", "adapter_contract"}};
    const auto found = codes.find(reason);
    return found == codes.end() ? "fetch_failed" : found->second;
}

Value page_row(const char* event, const std::string& reason, const std::string& url, const std::string& detail) {
    auto row = ledger_row(event, reason);
    if (!url.empty()) row.set("url", utf8_sanitize(url));
    const auto said = collapse(utf8_sanitize(detail));
    if (!said.empty()) row.set("detail", py_prefix(said, 400));
    return row;
}

Value page_record(const std::string& url, const Response& response) {
    auto headers = Value::array();
    const auto add = [&](const std::string& name, const std::string& value) {
        if (name == "set-cookie" || name == "set-cookie2") return;
        auto pair = Value::array();
        pair.push(utf8_sanitize(name));
        pair.push(utf8_sanitize(value));
        headers.push(std::move(pair));
    };
    if (response.header_list.empty()) for (const auto& [name, value] : response.headers) add(name, value);
    else for (const auto& [name, value] : response.header_list) add(name, value);
    const auto type = response.content_type();
    auto page = Value::object();
    page.set("url", url);
    page.set("final_url", response.final_url);
    page.set("status", response.status);
    page.set("content_type", type.empty() ? "application/octet-stream" : type);
    page.set("body", record::pack(response.body));
    page.set("headers", std::move(headers));
    return record::read("Page", page);
}

Response response_of(const Value& page) {
    Response out;
    out.url = page.str("url");
    out.final_url = page.str("final_url");
    out.status = static_cast<int>(page.integer("status"));
    for (const auto& pair : page.find("headers")->as_array()) {
        const auto& name = pair.as_array()[0].as_string();
        out.headers[name] = pair.as_array()[1].as_string();
        out.header_list.emplace_back(name, out.headers[name]);
    }
    out.body = record::unpack(page.str("body"));
    out.bytes = out.body.size();
    if (out.final_url != out.url) out.hops.push_back(out.url);
    return out;
}

bool item_page(const Value& operation) { return operation.find("request")->integer("depth") == 1; }

}  // namespace

RecordsPolicy records_policy(const Value& file) {
    if (!file.is_object()) record::refuse("a records file is a table");
    RecordsPolicy policy;
    const bool own = file.str("schema") == "ghimera.records/1";
    if (own)
        for (const auto& [key, _] : file.members())
            if (key != "schema" && key != "journal" && key != "source_work" && key != "model_work" && key != "research_recovery")
                record::refuse(key + " is not a table here (journal, source_work, model_work, research_recovery)");
    if (!given(file, "journal")) record::refuse("a records file needs [journal]");
    policy.journal = journal_policy(*file.find("journal"));
    policy.tables.set("journal", policy.journal.record);
    if (given(file, "source_work")) policy.tables.set("source_work", source_work_policy(*file.find("source_work")));
    if (given(file, "model_work")) policy.tables.set("model_work", record::read("ModelWorkConfig", *file.find("model_work")));
    if (given(file, "research_recovery")) {
        const auto recovery = record::read("ResearchRecoveryConfig", *file.find("research_recovery"));
        // Each version turns on its own parts, and no others.
        static const std::map<char, std::set<std::string>> parts{
            {'1', {}}, {'2', {"source_completion"}}, {'3', {"model_reconciliation"}}, {'4', {"query_control"}}, {'5', {"source_acquisition"}},
            {'6', {"query_control", "source_acquisition"}}, {'7', {"source_acquisition", "source_processing"}}};
        const auto version = recovery.str("schema").back();
        for (const std::string part : {"source_completion", "model_reconciliation", "query_control", "source_acquisition", "source_processing"})
            if (given(recovery, part) != parts.at(version).contains(part) && !(version == '3' && part == "source_completion"))
                record::refuse("research_recovery." + part + (given(recovery, part) ? " does not belong to " : " is required by ") + recovery.str("schema"));
        policy.tables.set("research_recovery", recovery);
    }
    return policy;
}

RecordsPolicy load_records_file(const std::string& path) { return records_policy(toml_to_json(read_file(path))); }

RunLog::RunLog(const RecordsPolicy& policy, const Spec& spec, const std::string& run_id, const std::string& egress, State& state)
    : state_(state), scope_("run_log_open:" + spec.watch_id) {
    auto config = policy.tables;
    auto watch = Value::object();
    watch.set("watch_id", spec.watch_id);
    watch.set("spec_sha256", spec.digest);  // the recipe itself can hold cookies
    watch.set("record_source", spec.record_source);
    watch.set("egress", egress);
    watch.set("collector", std::string(kCollector) + "/" + kVersion);
    config.set("watch", std::move(watch));
    auto goal = Value::object();
    goal.set("text", py_strip(spec.title).empty() ? spec.watch_id : spec.title);
    auto seeds = Value::array();
    for (const auto& site : spec.sites)
        for (const auto& seed : site.seeds) seeds.push(seed.url);
    goal.set("seeds", std::move(seeds));
    // Watches started together share a run id, and a run can be picked up again. Each gets a log: RUN_ID, RUN_ID.2 ...
    auto id = run_id;
    for (int again = 2; !journal_; ++again) {
        try {
            journal_ = RunJournal::start(policy.journal, id, goal, config, model_identity("none", "none"));
        } catch (const RunHasLog&) {
            id = run_id + "." + std::to_string(again);
        }
    }
    searches_ = std::make_unique<SearchHistory>(*journal_);
    if (!policy.tables.has("source_work")) return;
    pages_ = SourceWork::create(*journal_);
    adopt(policy);
    state_.control_set(scope_, id, utc_iso(now_seconds()));
}

void RunLog::adopt(const RecordsPolicy& policy) {
    for (const auto& [id, _] : state_.control_list(scope_)) {
        try {
            auto work = SourceWork::open(policy.journal, id);
            if (!work->take_over()) continue;  // that run is alive
            const auto rows = static_cast<long long>(read_journal(policy.journal, id).entries.size());
            bool left = false;
            for (const auto& operation : work->unfinished()) {
                const auto item = work->operation(operation);
                if (item.str("state") == "fetching") work->refused(operation, "no answer came before the run ended", rows, true);
                else if (!item_page(item)) work->refused(operation, "a list that is out of date after the run ended", rows, true);
                else left = waiting_.insert_or_assign(item.find("request")->str("url"), std::pair{old_.size(), operation}).second || left;
            }
            if (left) old_.push_back({id, std::move(work), rows});
            else state_.control_erase(scope_, id);
        } catch (const std::exception&) {
            // Its files are gone or damaged. They are left as they are, and the pages are read again.
            state_.control_erase(scope_, id);
        }
    }
}

void RunLog::fetched(const std::string& url, const std::string& route, int status, long long bytes, double seconds) {
    auto row = page_row("fetch", "http_response", url, "");
    row.set("route", route);
    row.set("status", status);
    row.set("bytes_read", bytes);
    row.set("latency_seconds", std::max(0.0, seconds));
    journal_->append(std::move(row));
}

void RunLog::failed(const std::string& url, const std::string& route, const std::string& why) {
    auto row = page_row("fetch", "fetch_failed", url, why);
    row.set("route", route);
    row.set("refusal", "fetch_failed");
    journal_->append(std::move(row));
}

void RunLog::enter(Value row) {
    journal_->append(record::read("LedgerRow", ai::whole_step(row, 0)));
}

long long RunLog::max_row_bytes() const { return journal_->policy().max_record_bytes; }

void RunLog::lost(const std::string& why) noexcept {
    std::lock_guard guard(mu_);
    if (lost_.empty()) lost_ = why;
}

void RunLog::refused(const std::string& url, const std::string& reason, const std::string& detail) noexcept {
    try {
        auto row = page_row("refusal", reason, url, detail);
        row.set("refusal", refusal_code(reason));
        journal_->append(std::move(row));
    } catch (const std::exception& e) { lost(e.what()); }  // the next request is refused by check_open()
}

void RunLog::kept(const std::vector<Value>& items) {
    std::vector<Value> rows;
    for (const auto& item : items) {
        const auto url = item.str("url");
        rows.push_back(page_row("extraction", "item_kept", url, item.str("item_id") + " version " + std::to_string(item.integer("version"))));
        const auto* held = item.find("provider_record");
        const auto* raw = held ? held->find("raw") : nullptr;
        if (!raw || !raw->is_object()) continue;
        std::lock_guard guard(mu_);
        if (!documents_seen_.insert(url + "\n" + raw->str("sha256")).second) continue;
        auto document = Value::object();
        document.set("url", utf8_sanitize(url));
        document.set("sha256", raw->str("sha256"));
        document.set("native_text_sha256", sha256_hex(item.str("text")));
        document.set("raw_bytes", raw->integer("bytes"));
        documents_.push_back(std::move(document));
    }
    try { journal_->append_all(std::move(rows)); }
    catch (const std::exception& e) { lost(e.what()); }
}

bool RunLog::begin_page(const std::string& site, const std::string& url, const std::vector<std::string>& content_types, bool item) {
    if (!pages_ || !is_authored_http_url(url) || url.find(' ') != std::string::npos) return false;
    auto request = source_request(url, content_types);
    if (item) {
        request.find("scope")->set("max_depth", 1);
        request.set("depth", 1);
    }
    std::lock_guard guard(mu_);
    if (pages_->state(record::digest(request))) return false;  // two sites of a watch can name one page
    open_[url] = {pages_->begin(request, journal_->size()), site, false};
    return true;
}

std::optional<Response> RunLog::saved(const std::string& url) {
    std::string from;
    Response response;
    {
        std::lock_guard guard(mu_);
        const auto held = waiting_.find(url);
        if (held == waiting_.end()) return std::nullopt;
        const auto& [run, operation] = held->second;
        from = old_[run].run_id;
        response = response_of(*old_[run].work->operation(operation).find("page"));
        ++reused_;
    }
    journal_->append(page_row("policy", "saved_original_reused", url, "received by run " + from));
    return response;
}

void RunLog::keep_page(const std::string& url, const Response& response) {
    std::lock_guard guard(mu_);
    const auto page = open_.find(url);
    if (page == open_.end()) return;
    if (response.status != 200 || response.truncated) {
        pages_->refused(page->second.id, response.truncated ? "over the response limit" : "HTTP " + std::to_string(response.status), journal_->size());
        open_.erase(page);
        return;
    }
    pages_->acquired(page->second.id, page_record(url, response));
    // From here on this run answers for the page.
    if (waiting_.contains(url)) close_old(url);
    pages_->processing(page->second.id);
    page->second.working = true;
}

void RunLog::close_old(const std::string& url) noexcept {
    const auto held = waiting_.find(url);
    auto& old = old_[held->second.first];
    try {
        old.work->refused(held->second.second, "taken on by run " + journal_->header().str("run_id"), old.rows, true);
        if (old.work->unfinished().empty()) state_.control_erase(scope_, old.run_id);
    } catch (const std::exception&) {}  // offered again next time, and then found to be done
    waiting_.erase(held);
}

void RunLog::end_page(const std::string& url, const std::string& refused) noexcept {
    std::lock_guard guard(mu_);
    const auto page = open_.find(url);
    if (page == open_.end()) return;
    try {
        if (refused.empty() && page->second.working) pages_->processed(page->second.id, journal_->size());
        else pages_->refused(page->second.id, refused.empty() ? "no usable answer" : refused, journal_->size());
    } catch (const std::exception& e) {
        if (lost_.empty()) lost_ = e.what();
    }
    open_.erase(page);
}

void RunLog::end_site(const std::string& site) noexcept {
    std::vector<std::string> urls;
    {
        std::lock_guard guard(mu_);
        for (const auto& [url, page] : open_)
            if (page.site == site) urls.push_back(url);
    }
    for (const auto& url : urls) end_page(url);
}

std::unique_lock<std::mutex> RunLog::search_turn(SearchAsk& ask) {
    std::unique_lock turn(search_mu_, std::defer_lock);
    if (searches_->one_at_a_time()) {
        turn.lock();
        searches_->at(1, asked_++);
    }
    ask.log = searches_.get();
    return turn;
}

Value RunLog::finish(bool stopped, double seconds) {
    auto said = Value::object();
    said.set("run_id", journal_->header().str("run_id"));
    const auto lose = [&](const std::string& why) {
        said.set("sealed", false);
        said.set("why", why);
    };
    std::lock_guard guard(mu_);
    if (reused_) said.set("originals_reused", reused_);
    try {
        if (pages_ && pages_->unfinished().empty()) state_.control_erase(scope_, journal_->header().str("run_id"));
        if (!lost_.empty()) {
            lose(lost_);
            return said;
        }
        const std::string stop = stopped ? "failed" : "frontier_empty";
        journal_->append(ledger_row("stop", stop));
        const auto rows = journal_->rows();
        long long bytes = 0;
        for (const auto* row : rows) bytes += row->integer("bytes_read");
        auto receipt = Value::object();
        receipt.set("fetches", count_fetches(journal_->config(), rows));
        receipt.set("bytes_read", bytes);
        receipt.set("judge_calls", 0);
        receipt.set("accepted_documents", static_cast<long long>(documents_.size()));
        receipt.set("elapsed_seconds", std::max(0.0, seconds));
        receipt.set("stop_reason", stop);
        receipt.set("effective_config", journal_->config());
        receipt.set("judge", *journal_->header().find("judge"));
        said.set("rows", static_cast<long long>(rows.size()));
        journal_->finish(receipt, documents_);
        said.set("sealed", true);
    } catch (const std::exception& e) { lose(e.what()); }
    return said;
}

}  // namespace ghn
