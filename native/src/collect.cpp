#include "collect.hpp"

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <future>

#include "page_record.hpp"
#include "record_json.hpp"
#include "record_shapes.hpp"
#include "rx.hpp"
#include "strict.hpp"
#include "url.hpp"
#include "util.hpp"

namespace ghn::ai {

using strict::refuse;

namespace {

struct Halted {};  // the run ends while a page is in progress

bool contract(const std::string& code) {
    return code == "adapter_contract" || code == "ledger_sink_failed" || code == "graph_contract" || code == "graph_sink_failed" || code == "research_contract";
}

// One line of at most 400 characters, as every refusal in the log.
std::string brief(const std::string& text) {
    const auto line = collapse(text);
    return py_len(line) <= 400 ? line : py_prefix(line, 397) + "...";
}

class Slot {
public:
    explicit Slot(std::counting_semaphore<>* of) : of_(of) { if (of_) of_->acquire(); }
    ~Slot() { if (of_) of_->release(); }
    Slot(const Slot&) = delete;
    Slot& operator=(const Slot&) = delete;

private:
    std::counting_semaphore<>* of_;
};

json::Value text_fingerprint(const KeptPage& page, const TextPrint& print, const SamePage& rules) {
    const auto omitted = static_cast<long long>(py_len(page.text)) - std::min(static_cast<long long>(py_len(page.text)), static_cast<long long>(rules.max_text_chars));
    char bits[17];
    std::snprintf(bits, sizeof bits, "%016llx", static_cast<unsigned long long>(print.simhash));
    auto current = fields({{"schema", "chimera.content-fingerprint/1"}, {"revision", "unicode-char-simhash64@1"}, {"source_sha256", page.sha256},
                           {"normalized_text_sha256", print.text_sha256}, {"simhash", bits}, {"normalized_chars", print.chars}});
    if (omitted) current.set("omitted_chars", omitted);
    current.set("language", page.language);
    const bool own = page.canonical_url && url_host(*page.canonical_url) == url_host(page.url);
    current.set("canonical_url", without_tracking(own ? *page.canonical_url : page.url, rules));
    current.set("config_digest", rules.revision);
    return current;
}

json::Value dedup_evidence(const json::Value& current, const CopyMatch& match, const SamePage& rules) {
    return fields({{"schema", "chimera.dedup-evidence/1"}, {"reason", match.reason}, {"representative_sha256", match.main.source_sha256}, {"current", current},
                   {"hamming_distance", match.distance}, {"config_digest", rules.revision}});
}

const char* drift_reason(const json::Value& before, const json::Value& now) {
    return before.str("normalized_text_sha256") != now.str("normalized_text_sha256") ? "changed_native_text" : "changed_source_bytes";
}

json::Value drift_evidence(const json::Value& before, const json::Value& now, const SamePage& rules) {
    return fields({{"schema", "chimera.content-drift/1"}, {"canonical_url", now.str("canonical_url")}, {"previous_sha256", before.str("source_sha256")},
                   {"current_sha256", now.str("source_sha256")}, {"reason", drift_reason(before, now)}, {"config_digest", rules.revision}});
}

TextPrint print_of(const KeptPage& page, const SamePage& rules) { return text_print(page.title, page.text, page.language, rules); }

}  // namespace

json::Value copy_evidence(const KeptPage& main, const KeptPage& page, const SamePage& rules) {
    const auto print = print_of(page, rules);
    const auto match = compare_copies({main.sha256, main.sha256, main.url, main.sha256, print_of(main, rules), 0}, page.sha256, print, rules);
    return match ? dedup_evidence(text_fingerprint(page, print, rules), match->second, rules) : json::Value();
}

json::Value change_evidence(const KeptPage& before, const KeptPage& now, const SamePage& rules) {
    return drift_evidence(text_fingerprint(before, print_of(before, rules), rules), text_fingerprint(now, print_of(now, rules), rules), rules);
}

struct Collection::Slots {
    explicit Slots(const Execution& e) : extraction(e.extraction_workers), scoring(e.scoring_workers), judge(e.judge_workers) {}
    std::counting_semaphore<> extraction, scoring, judge;
};

Execution read_execution(const json::Value& raw, const std::string& where) {
    strict::Model m(raw, where);
    Execution e;
    m.literal("schema", "", {"ghimera.execution/1"}, true);
    const auto workers = [&](const char* key) {
        if (!m.get(key)) refuse(where + "." + key, "is required");
        return m.integer(key, 0, 1, 1024);
    };
    e.active_sources = workers("active_sources");
    e.extraction_workers = workers("extraction_workers");
    e.scoring_workers = workers("scoring_workers");
    e.judge_workers = workers("judge_workers");
    workers("semantic_workers");  // the graph's and the images' stages, which take these from `record`
    workers("visual_workers");
    m.finish();
    e.record = m.out();
    return e;
}

SamePage read_dedup(const json::Value& raw, const std::string& where) {
    strict::Model m(raw, where);
    SamePage d;
    m.literal("schema", "", {"chimera.dedup/1"}, true);
    d.tracking_parameters = m.strs("tracking_parameters");
    d.tracking_prefixes = m.strs("tracking_prefixes");
    for (const auto* names : {&d.tracking_parameters, &d.tracking_prefixes})
        for (const auto& name : *names)
            if (name.empty() || name != ascii_lower(name) || name != py_strip(name) || name.find_first_of("&=?#") != std::string::npos || std::count(names->begin(), names->end(), name) > 1)
                refuse(where, "tracking rules are lower-case parameter names, each once");
    for (const char* key : {"tracking_parameters", "tracking_prefixes", "shingle_chars", "max_hamming_distance", "min_near_chars", "max_index_documents", "max_text_chars", "min_length_ratio"})
        if (!raw.has(key)) refuse(where + "." + key, "is required");
    d.shingle_chars = static_cast<int>(m.integer("shingle_chars", 0, 1, 32));
    d.max_hamming_distance = static_cast<int>(m.integer("max_hamming_distance", 0, 0, 8));
    d.min_near_chars = static_cast<int>(m.integer("min_near_chars", 0, 1, 1 << 30));
    d.max_index_documents = static_cast<int>(m.integer("max_index_documents", 0, 1, 1 << 30));
    d.max_text_chars = static_cast<int>(m.integer("max_text_chars", 0, 1, 1 << 30));
    d.min_length_ratio = m.flt("min_length_ratio", 0, 0, false, 1);
    m.finish();
    d.revision = record_digest(m.out());
    return d;
}

CollectRules read_collect(strict::Model& recipe) {
    CollectRules r;
    const auto need = [&](const char* key) { if (!recipe.get(key)) refuse(key, "is required"); };
    const auto count = [&](const char* key) { need(key); return recipe.integer(key, 0, 1); };
    const auto share = [&](const char* key) { need(key); return recipe.flt(key, 0, 0, true, 1); };
    r.grade_interval = count("grade_interval");
    r.grade_threshold = share("grade_threshold");
    r.saturation_window = count("saturation_window");
    r.saturation_min_new = count("saturation_min_new");
    r.max_links_per_page = count("max_links_per_page");
    r.min_link_score = share("min_link_score");
    if (r.saturation_min_new > r.saturation_window) refuse("saturation_min_new", "is at most saturation_window");
    if (const auto* raw = recipe.get("model_retry")) r.model_retry = read_retry(*raw, "model_retry");
    if (const auto* raw = recipe.get("execution")) r.execution = read_execution(*raw);
    if (const auto* raw = recipe.get("document_judgment")) r.judgment = read_judgment(*raw);
    if (const auto* raw = recipe.get("dedup")) r.dedup = read_dedup(*raw);
    return r;
}

void check_together(const CollectRules& rules, const ModelService& judge, const std::optional<ScoringRules>& scoring) {
    if (!rules.judgment) return;
    const auto& context = judge.context;
    if (!scoring || !scoring->by_intent) refuse("document_judgment", "needs [scoring] with reference_source = \"intent\"");
    if (rules.judgment->max_windows > context.max_windows_per_document) refuse("document_judgment.max_windows", "is at most models.judge.context.max_windows_per_document");
    if (rules.judgment->expanded_look_max_chars > context.max_chars) refuse("document_judgment.expanded_look_max_chars", "is at most models.judge.context.max_chars");
    if (scoring->window_chars > std::min(context.window_chars, rules.judgment->first_look_max_chars))
        refuse("scoring.window_chars", "is at most models.judge.context.window_chars and document_judgment.first_look_max_chars");
}

Collection::Collection(CollectRules rules, Question question, Ports ports, Options options)
    : rules_(std::move(rules)), question_(std::move(question)), ports_(ports), options_(std::move(options)), references_(rules_.references, rules_.min_link_score, rules_.research) {
    if (py_strip(question_.text).empty()) throw std::invalid_argument("the question is empty");
    if (rules_.dedup.has_value() != (options_.copies != nullptr)) throw std::invalid_argument("[dedup] and its index go together");
    if (rules_.execution) slots_ = std::make_unique<Slots>(*rules_.execution);
    if (!options_.clock) options_.clock = [] { return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count(); };
    if (!options_.cancelled) options_.cancelled = [] { return false; };
    started_ = options_.clock();
}

Collection::~Collection() = default;

void Collection::still_wanted() const {
    if (halting_ || options_.cancelled()) throw Halted{};
}

json::Value Collection::request(const std::string& url, long long depth, const Scope& scope) const {
    if (const auto own = own_.find(url); own != own_.end()) return own->second;
    if (const auto wished = wished_.find({url, depth}); wished != wished_.end()) return wished->second;
    const auto cited = cited_.find(url);
    const bool own = cited != cited_.end();
    return record::read("SourceRequest", fields({{"url", url}, {"scope", (own ? cited->second.scope : scope).json()}, {"depth", depth}, {"reference_hops", own ? cited->second.hops : 0},
                                                 {"reference_origin", own ? json::Value(cited->second.origin) : json::Value()}}));
}

void Collection::queue(double priority, const std::string& url, long long depth, const Scope& scope) {
    if (ports_.work) {
        const auto wanted = request(url, depth, scope);
        ports_.work->enqueue({wanted}, priority, static_cast<long long>(ports_.log.rows().size()));
        wished_.emplace(std::pair(url, depth), wanted);
    }
    frontier_.emplace_back(priority, url, depth);
    std::push_heap(frontier_.begin(), frontier_.end(), std::greater<>());
}

std::optional<Collection::Place> Collection::next() {
    std::lock_guard lock(mu_);
    while (!frontier_.empty()) {
        std::pop_heap(frontier_.begin(), frontier_.end(), std::greater<>());
        auto place = std::move(frontier_.back());
        frontier_.pop_back();
        // Taken before any work on it starts, so no other page can send it out a second time.
        if (!visited_.insert(std::get<1>(place)).second) {
            const auto wished = wished_.find({std::get<1>(place), std::get<2>(place)});
            if (ports_.work && wished != wished_.end()) ports_.work->discard(wished->second, "already_visited", static_cast<long long>(ports_.log.rows().size()));
            continue;
        }
        busy_[std::get<1>(place)] = place;
        return place;
    }
    return std::nullopt;
}

std::string Collection::collect(const Scope& scope, const std::vector<std::string>& seeds, std::optional<long long> fetch_limit, bool allow_grade) {
    if (fetch_limit && *fetch_limit < 0) throw std::invalid_argument("the page limit of a round is not negative");
    scope.check();
    {
        std::lock_guard lock(mu_);
        for (const auto& seed : seeds)
            if (!visited_.count(seed)) queue(-1.0, seed, 0, scope);
    }
    return rules_.execution ? parallel(scope, fetch_limit, allow_grade) : serial(scope, fetch_limit, allow_grade);
}

std::string Collection::import_local(const std::vector<json::Value>& requests) {
    std::vector<std::string> addresses;
    {
        std::lock_guard lock(mu_);
        for (const auto& request : requests) {
            addresses.push_back(local_address(request));
            own_.emplace(addresses.back(), request);
            if (ports_.work && !imported_.count(addresses.back())) ports_.work->enqueue({request}, -1.0, static_cast<long long>(ports_.log.rows().size()));
        }
    }
    for (const auto& address : addresses) {
        if (options_.cancelled()) return "cancelled";
        if (imported_.count(address)) continue;
        if (const auto stop = source(Scope{}, {-1.0, address, 0})) return *stop;
    }
    return options_.cancelled() ? "cancelled" : "imported";
}

std::string Collection::collect_rounds(const Scope& scope, const std::vector<std::string>& seeds, long long pages_per_round, long long saturation_rounds) {
    for (long long idle = 0;;) {
        const auto before = pages().size();
        const auto stop = collect(scope, seeds, pages_per_round);
        if (stop != "round_limit") return stop;
        idle = pages().size() > before ? 0 : idle + 1;
        if (idle >= saturation_rounds) return "saturated";
    }
}

bool Collection::saturated() {
    std::lock_guard lock(mu_);
    if (spend_.page_fetches() - window_start_ < rules_.saturation_window) return false;
    if (window_new_ < rules_.saturation_min_new) return true;
    window_start_ = spend_.page_fetches();
    window_new_ = 0;
    return false;
}

std::string Collection::serial(const Scope& scope, std::optional<long long> limit, bool allow_grade) {
    const auto start = spend_.fetches.load();
    for (;;) {
        if (options_.cancelled()) return "cancelled";
        if (limit && spend_.fetches - start >= *limit && !frontier_.empty() && received_.empty()) return "round_limit";
        const auto place = next();
        if (!place) return "frontier_empty";
        if (const auto stop = source(scope, *place)) return *stop;
        if (options_.cancelled()) return "cancelled";
        if (saturated()) return "saturated";
        if (allow_grade && spend_.fetches - last_grade_ >= rules_.grade_interval)
            if (const auto stop = grade(pages(), spend_.fetches)) return *stop;
    }
}

std::string Collection::parallel(const Scope& scope, std::optional<long long> limit, bool allow_grade) {
    const auto start = spend_.fetches.load();
    std::mutex mu;
    std::condition_variable ended;
    std::deque<long long> done;
    std::map<long long, std::future<Stop>> work;  // by the order it began in; -1 is the grade
    // Nothing goes on after this returns: each piece of work ends its step, logs what it used and stops.
    struct Drain {
        std::map<long long, std::future<Stop>>& work;
        std::atomic<bool>& halting;
        ~Drain() {
            halting = true;
            for (auto& [_, one] : work) if (one.valid()) one.wait();
            halting = false;
        }
    } drain{work, halting_};
    const auto begin = [&](long long id, std::function<Stop()> job) {
        work[id] = std::async(std::launch::async, [&, id, job = std::move(job)] {
            struct Tell {
                std::mutex& mu; std::condition_variable& ended; std::deque<long long>& done; long long id;
                ~Tell() { std::lock_guard lock(mu); done.push_back(id); ended.notify_one(); }
            } tell{mu, ended, done, id};
            return job();
        });
    };
    long long admitted = 0;
    std::optional<size_t> graded;
    std::string stop;
    const auto sources = [&] { return static_cast<long long>(work.size() - work.count(-1)); };
    while (stop.empty()) {
        // Pages still in progress may yet bring something new, so they end before a run counts as saturated.
        const bool dry = saturated();
        if (dry && !sources()) { stop = "saturated"; break; }
        const bool full = limit && spend_.fetches - start >= *limit, cancelled = options_.cancelled();
        bool empty = false;
        while (!dry && !full && !cancelled && sources() < rules_.execution->active_sources) {
            if (limit && spend_.fetches - start + sources() >= *limit) break;
            auto place = next();
            if (!place) { empty = true; break; }
            begin(admitted++, [this, &scope, place = std::move(*place)] { return source(scope, place); });
        }
        if (allow_grade && !cancelled && !work.count(-1)) {
            auto kept = pages();
            if (spend_.fetches - last_grade_ >= rules_.grade_interval || (empty && !sources() && graded && kept.size() > *graded)) {
                graded = kept.size();
                begin(-1, [this, kept = std::move(kept), fetches = spend_.fetches.load()] { return grade(kept, fetches); });
            }
        }
        if (work.empty()) { stop = cancelled ? "cancelled" : full ? "round_limit" : "frontier_empty"; break; }
        std::deque<long long> now;
        {
            std::unique_lock lock(mu);
            ended.wait(lock, [&] { return !done.empty(); });
            now.swap(done);
        }
        std::sort(now.begin(), now.end());
        for (const auto id : now) {
            auto one = std::move(work.at(id));
            work.erase(id);
            const auto said = one.get();
            if (said && (*said == "failed" || stop.empty())) stop = *said;
        }
    }
    halting_ = true;
    std::exception_ptr failed;  // a log that cannot be written is not hidden behind an early stop
    for (auto& [_, one] : work) {
        try { one.get(); } catch (...) { if (!failed) failed = std::current_exception(); }
    }
    work.clear();
    halting_ = false;
    if (failed) std::rethrow_exception(failed);
    return stop;
}

Collection::Stop Collection::source(const Scope& scope, const Place& place) {
    const auto& [_, url, depth] = place;
    const bool own = own_.count(url);
    // `again`: the page is read when the run is gone on with. Its operation says how it ended.
    const auto end = [&](bool again, const std::string& reason = "", bool cancelled = false, const std::optional<KeptPage>& result = {}) {
        {
            std::lock_guard lock(mu_);
            busy_.erase(url);
            const auto operation = working_.extract(url);
            received_.erase(url);
            if (ports_.work && !again) {  // else it stays open, and the run that goes on takes it up
                const auto row = static_cast<long long>(ports_.log.rows().size());
                if (operation.empty()) ports_.work->discard(request(url, depth, scope), reason, row);
                else if (reason.empty()) ports_.work->processed(operation.mapped(), row, result ? document_record(*result) : json::Value());
                else ports_.work->refused(operation.mapped(), reason, row, cancelled);
            }
            if (own && !again) imported_.insert(url);
            if (again && !own) {
                visited_.erase(url);
                queue(std::get<0>(place), url, depth, scope);
            }
        }
        if (options_.progressed) options_.progressed();
    };
    const auto refused = [&](const std::string& code, const std::string& reason, const std::string& detail) {
        auto row = step("refusal", reason, {{"url", url}, {"refusal", code}});
        if (!detail.empty()) row.set("detail", brief(detail));
        ports_.log.append(std::move(row));
    };
    Stop stop;
    try {
        const auto kept = page(scope, url, depth);
        end(false, "", false, kept);
    } catch (const Halted&) {
        const std::string reason = own ? "local_document_processing_cancelled" : "source_processing_cancelled";
        refused(own ? "local_input_failed" : "extraction_failed", reason, "");
        end(options_.cancelled(), reason, true);  // a run that is gone on with later reads it then
    } catch (const AiError& e) {
        if (e.code == "ledger_sink_failed" || e.code == "graph_contract" || e.code == "graph_sink_failed") throw;
        refused(e.code, own ? "local_document_processing_refused" : e.code, e.what());
        end(false, e.code);
        // A page that is too large, or an outage that lasts, costs this page only.
        if (e.code == "adapter_contract" || dynamic_cast<const RunStops*>(&e)) {
            std::lock_guard lock(mu_);
            failure_ = e.code + " at " + url + ": " + brief(e.what());
            stop = "failed";
        }
    }
    return stop;
}

// Asks the site, or takes the answer that an earlier process of this run got and did not finish with.
KeptPage Collection::fetch(const std::string& url, const Scope& scope, long long depth) {
    if (!ports_.work) return ports_.source.fetch(url, scope, ports_.log, spend_);
    json::Value wanted;
    {
        std::lock_guard lock(mu_);
        wanted = request(url, depth, scope);
    }
    std::string id;
    for (const auto& open : ports_.work->unfinished())
        if (*ports_.work->operation(open).find("request") == wanted) id = open;
    if (id.empty()) id = ports_.work->begin(wanted, static_cast<long long>(ports_.log.rows().size()));
    {
        const std::lock_guard lock(mu_);
        working_[url] = id;
    }
    if (const auto operation = ports_.work->operation(id); record::given(operation, "page")) {
        const auto& held = *operation.find("page");
        KeptPage page;
        page.url = held.str("final_url");
        page.raw = record::unpack(held.str("body"));
        page.sha256 = sha256_hex(page.raw);
        page.response = held;
        for (const char* key : {"transport", "source_session", "rendered", "source_refresh", "challenge_use", "local_input", "human_browser"})
            if (record::given(held, key)) page.about.set(key, *held.find(key));
        return page;
    }
    auto page = ports_.source.fetch(url, scope, ports_.log, spend_);
    auto answer = fields({{"url", url}, {"final_url", page.url}, {"status", 200}, {"content_type", "text/html"}, {"body", record::pack(page.raw)}});
    for (const auto& [key, value] : page.response.members()) answer.set(key, value);
    for (const auto& [key, value] : page.about.members())
        if (key != "extracted" && key != "images" && key != "occurrences") answer.set(key, value);
    answer = record::read("Page", answer);
    if (options_.tells_acquired)
        ports_.log.append(step("source_acquisition", "native_original_returned_before_processing",
                               {{"url", url}, {"source_acquisition", fields({{"schema", "ghimera.source-acquisition-return/1"}, {"operation_id", id}, {"request_sha256", record::digest(*ports_.work->operation(id).find("request"))},
                                                                             {"page_sha256", record::digest(answer)}, {"source_sha256", page.sha256}, {"source_url", url}, {"kind", own_.count(url) ? "owned_file" : "fetched"}})}}));
    ports_.work->acquired(id, answer);
    return page;
}

std::optional<KeptPage> Collection::page(const Scope& given, const std::string& url, long long depth) {
    long long hops = 0;
    Scope scope = given;
    std::string origin;
    {
        std::lock_guard lock(mu_);
        if (const auto cited = cited_.find(url); cited != cited_.end()) scope = cited->second.scope, hops = cited->second.hops, origin = cited->second.origin;
    }
    if (depth > scope.max_depth) throw PageRefused("out_of_scope", "link depth " + std::to_string(depth) + " exceeds max_depth=" + std::to_string(scope.max_depth));
    const int site_depth = ports_.source.discovery_depth(url);
    if (site_depth && depth > site_depth) throw PageRefused("out_of_scope", "site discovery depth exhausted");
    if (!ports_.source.owns(url) && !scope.permits(url)) throw PageRefused("out_of_scope", "host, port or content scope does not permit this URL");
    still_wanted();
    auto page = fetch(url, scope, depth);
    still_wanted();
    if (hops) {
        std::lock_guard lock(mu_);
        cited_[page.url] = {scope, hops, origin};
    }
    if (ports_.work) {
        std::lock_guard lock(mu_);
        if (const auto& id = working_.at(url); ports_.work->state(id) == "acquired") ports_.work->processing(id);
    }
    {
        const Slot slot(slots_ ? &slots_->extraction : nullptr);
        const auto began = options_.clock();
        try {
            ports_.source.read(page);
        } catch (const PageRefused& e) {
            if (e.code == "content_type_unwanted" || !options_.keep_unread) throw;
            throw PageRefused(e.code, std::string(e.what()) + "; fetched bytes kept as " + options_.keep_unread(page));
        }
        // A page read again after a stop has its row already, and what was scored is bound to that row.
        if (!page.parse.is_null() && parser_row(page, ports_.log.rows()) < 0)
            ports_.log.append(step("extraction", page.parse.str("parser_revision"), {{"url", page.url}, {page.parsed_as, page.parse}, {"latency_seconds", std::max(0.0, options_.clock() - began)}}));
    }
    if (ports_.use) ports_.use->read(page);
    still_wanted();
    std::vector<PageLink> ranked;
    {
        const Slot slot(slots_ ? &slots_->scoring : nullptr);
        ranked = ports_.scorer.score(question_, page, ports_.log, spend_);
    }
    // Scoring can cap its input before the per-page follow budget is applied.
    if (site_depth && ranked.size() < page.links.size()) {
        std::set<std::string> scored;
        for (const auto& link : ranked) scored.insert(link.url);
        size_t omitted = 0;
        for (const auto& link : page.links) {
            if (scored.contains(link.url)) continue;
            if (++omitted > 256) {
                ports_.log.append(step("policy", "omissions_truncated", {{"url",page.url}}));
                break;
            }
            ports_.log.append(step("policy", "scoring_limit", {{"url",link.url}}));
        }
    }
    // A bounded audit of ranked omissions keeps scoring decisions visible on replay.
    for (size_t i = 0, reported = 0; site_depth && i < ranked.size(); ++i) {
        const auto& candidate = ranked[i];
        if (i < static_cast<size_t>(rules_.max_links_per_page) && candidate.score >= rules_.min_link_score) continue;
        if (reported++ == 256) {
            ports_.log.append(step("policy", "omissions_truncated", {{"url",page.url}}));
            break;
        }
        ports_.log.append(step("policy", i >= static_cast<size_t>(rules_.max_links_per_page) ? "link_limit" : "below_score",
                               {{"url",candidate.url}}));
    }
    Reading reading;
    for (const bool second : {false, true}) {
        still_wanted();
        try {
            reading = look(page, rules_.judgment ? page.url : url, second);
        } catch (const AiCallError& e) {
            // The judge guides and never discards: a page it could not read is kept without a grade.
            PageReading unread;
            unread.decision = "accept";
            unread.kind = unread.relevance = "unjudged";
            unread.publisher = "unknown";
            unread.language = page.language.empty() ? "und" : page.language;
            unread.reason = brief("unjudged: judge refused " + e.code + ": " + e.what());
            reading = {std::move(unread), {"accept", "unjudged", ""}, ""};
        }
        if (reading.word.decision != "hold") break;
    }
    if (reading.verdict.relevance != "unjudged") {
        auto& verdict = reading.verdict;
        auto note = reading.kept_because;
        std::string relevance = reading.word.relevance;
        if (note.empty()) {
            if (verdict.decision == "hold" || reading.word.decision == "hold") relevance = "background", note = "undecided after the second look";
            else if (verdict.decision == "reject") relevance = "unrelated", note = "graded unrelated; kept, not used for answers";
        }
        if (!note.empty()) {
            verdict.reason = note + " (model said: " + verdict.decision + ": " + verdict.reason + ")";
            verdict.decision = "accept";
            verdict.relevance = relevance;
            ports_.log.append(step("policy", py_prefix("reading_kept: " + verdict.grade() + ": " + verdict.reason, 4000), {{"url", page.url}}));
        }
    }
    page.reading = reading.verdict;
    if (options_.judged) options_.judged(page);
    const auto links = page.links;
    const auto held = keep(std::move(page), url);
    if (ports_.use) ports_.use->kept(*held);
    if (own_.count(url)) return *held;
    std::set<std::string> cites;  // the page's citations have rules of their own
    if (const auto* extracted = held->about.find("extracted"); extracted && (rules_.references || rules_.research.is_object()))
        if (const auto* found = extracted->find("references")) {
            std::map<std::string, const json::Value*> by_target;
            for (const auto& reference : found->as_array()) by_target[reference.str("target_url")] = &reference, cites.insert(reference.str("target_url"));
            long long left = rules_.references && held->reading.grade() != "unrelated" ? rules_.references->max_candidates_per_parent : 0;
            for (const auto& link : ranked)
                if (left > 0 && by_target.count(link.url)) --left, follow(*held, *by_target[link.url], link.score, scope, hops, origin.empty() ? std::nullopt : std::optional(origin));
        }

    std::unique_lock lock(mu_);
    std::set<std::string> queued;
    const auto lead = [&](double priority, const std::string& target) {
        queued.insert(target);
        if (hops) cited_.emplace(target, Cited{scope, hops, origin.empty() ? url : origin});
        queue(priority, target, depth + 1, scope);
    };
    for (size_t i = 0; i < ranked.size() && i < static_cast<size_t>(rules_.max_links_per_page); ++i) {
        const auto& link = ranked[i];
        if (link.score < rules_.min_link_score || visited_.count(link.url) || cites.count(link.url)) continue;
        if (ports_.use) ports_.use->leads(*held, link.url);
        lead(-link.score, link.url);
    }
    for (const auto& named : reading.verdict.follow) {
        // An address that a model names is followed only when the page really has it.
        if (named.kind != "link" || visited_.count(named.value) || queued.count(named.value) || cites.count(named.value) ||
            std::none_of(links.begin(), links.end(), [&](const auto& link) { return link.url == named.value; })) continue;
        lead(-1.0, named.value);
        followed_.push_back(named.value);
    }
    return *held;
}

Collection::Reading Collection::look(const KeptPage& page, const std::string& url, bool second) {
    const auto& service = ports_.judge.service();
    if (!rules_.judgment) {
        const Slot slot(slots_ ? &slots_->judge : nullptr);
        // Each try is a call of its own in the log and in the counts.
        const auto once = [&] { return ask(page, url, second, nullptr); };
        auto verdict = ports_.models ? once() : retry_transient(rules_.model_retry, once, options_.sleep);
        ports_.log.append(step("verdict", verdict.decision + ": " + verdict.reason, {{"url", url}, {"model", service.identity()}, {"model_call", verdict.call}}));
        const auto word = verdict.decision == "hold" ? "hold" : "accept";
        return {std::move(verdict), {word, "", ""}, ""};
    }
    const auto& rules = *rules_.judgment;
    const auto policy = record_digest(rules.record);
    const auto passages = scored_passages(page, question_.text, ports_.log.rows(), rules, service.context.window_chars, second);
    const auto cosine = (*ports_.log.rows()[static_cast<size_t>(passages.integer("scoring_sequence"))]).find("similarity")->find("document_cosine")->as_number();
    const Slot slot(slots_ ? &slots_->judge : nullptr);
    const auto input = judge_input(page, second, &passages);
    const auto reserved = ports_.log.append(step("judgment_context", "scored_native_context_before_model_intent",
        {{"url", url}, {"judgment_context", fields({{"schema", "ghimera.judgment-context-reservation/1"}, {"context", passages}, {"policy_sha256", policy},
                                                    {"second_look", second}, {"input_sha256", sha256_hex(input)}, {"input_bytes", input.size()}})}}));
    auto verdict = ask(page, url, second, &passages);
    const auto word = reading_disposition(verdict, passages.integer("omitted_chars"), second, cosine, rules.keep_at_or_above);
    auto row = step("verdict", verdict.decision + ": " + verdict.reason, {{"url", url}, {"model", service.identity()}, {"model_call", verdict.call}});
    // With a log of the model calls themselves, the row also names the call that gave this answer.
    const auto rows = ports_.log.rows();
    std::vector<const json::Value*> answers;
    for (size_t i = static_cast<size_t>(reserved) + 1; i < rows.size(); ++i) {
        const auto* ack = rows[i]->find("model_ack");
        const auto asked = ack ? ack->integer("intent_sequence", -1) : -1;
        if (asked <= reserved || asked >= static_cast<long long>(rows.size()) || rows[static_cast<size_t>(asked)]->find("model_intent")->str("phase") != "verdict") continue;
        if (const auto about = rows[static_cast<size_t>(asked)]->str("url"); about.empty() || about == url) answers.push_back(rows[i]);
    }
    if (answers.size() == 1) {
        const auto& ack = *answers.front()->find("model_ack");
        auto evidence = fields({{"schema", "ghimera.document-judgment-evidence/1"}, {"policy_sha256", policy}, {"context", passages}, {"context_sequence", reserved},
                                {"second_look", second}, {"intent_sequence", ack.integer("intent_sequence")}, {"ack_sequence", answers.front()->integer("sequence")},
                                {"output_sha256", ack.str("output_sha256")}, {"original_model_decision", verdict.decision}});
        if (!verdict.relevance.empty()) evidence.set("original_relevance", verdict.relevance);
        evidence.set("client_disposition", word.decision);
        if (!word.relevance.empty()) evidence.set("client_relevance", word.relevance);
        evidence.set("document_cosine", cosine);
        evidence.set("keep_at_or_above", rules.keep_at_or_above);
        evidence.set("reason", word.reason);
        row.set("document_judgment", std::move(evidence));
    }
    ports_.log.append(std::move(row));
    const std::string note = word.reason == "similarity_floor" ? "kept by similarity floor " + record_json(rules.keep_at_or_above) + " at " + record_json(cosine)
                           : word.reason == "undecided_after_second_look" ? "undecided after the second look"
                           : word.reason == "unrelated_kept" ? "graded unrelated; kept, not used for answers" : "";
    return {std::move(verdict), word, note};
}

// The arguments of the judge's call as the Python core has them.
std::string Collection::judge_input(const KeptPage& page, bool second, const json::Value* passages) const {
    if (!ports_.models) return "";
    json::Array records{question_.json(), extracted_record(page)};
    if (passages) records.push_back(*passages);
    auto values = fields({{"second_look", second}});
    if (questions_.size()) values.set("questions", questions_);
    return port_input(records, values);
}

PageReading Collection::ask(const KeptPage& page, const std::string& url, bool second, const json::Value* passages) {
    ++spend_.judge_calls;
    const auto failed = [&](const AiError& e, const json::Value& call) {
        ports_.log.append(step("verdict", "served_judge_failed", {{"url", url}, {"refusal", e.code}, {"detail", brief(e.what())}, {"model", ports_.judge.service().identity()}, {"model_call", call}}));
    };
    const auto judge = [&] {
        return passages ? ports_.judge.judge_passages(question_.text, *passages, rules_.judgment->schema, second, questions_)
                        : ports_.judge.judge(question_.text, page, second, questions_);
    };
    try {
        if (!ports_.models) return judge();
        return PageReading::from(ports_.models->record({.phase = "verdict", .model = ports_.judge.service().identity(), .request = judge_input(page, second, passages), .url = url},
                                                       [&] { return judge().json(); }));
    } catch (const AiCallError& e) {
        failed(e, e.evidence);
        throw;
    } catch (const AiError& e) {
        failed(e, {});
        throw AiCallError(e.code, e.what(), {});
    }
}

std::shared_ptr<const KeptPage> Collection::keep(KeptPage page, const std::string& url) {
    std::lock_guard lock(mu_);
    std::optional<CopyMatch> copy;
    TextPrint print;
    json::Value current;
    if (rules_.dedup) {
        print = print_of(page, *rules_.dedup);
        copy = options_.copies->match(page.sha256, page.sha256, print);
        current = text_fingerprint(page, print, *rules_.dedup);
        const auto same = [&](const json::Value& one) { return one.str("canonical_url") == current.str("canonical_url"); };
        const auto before = std::find_if(revisions_.begin(), revisions_.end(), same);
        if (before != revisions_.end() && before->str("source_sha256") != page.sha256) {
            ports_.log.append(step("content_drift", drift_reason(*before, current), {{"url", page.url}, {"content_drift", drift_evidence(*before, current, *rules_.dedup)}}));
        }
        before == revisions_.end() ? revisions_.push_back(current) : void(*before = current);
    }
    const auto held = held_.find(copy ? copy->main.source_sha256 : page.sha256);
    if (held == held_.end()) {
        if (rules_.dedup) options_.copies->put({page.sha256, page.sha256, page.url, page.sha256, print, 0});
        held_[page.sha256] = pages_.size();
        pages_.push_back(std::make_shared<const KeptPage>(std::move(page)));
        ++window_new_;
        if (options_.kept) options_.kept(*pages_.back());
        return pages_.back();
    }
    const auto candidate = std::make_shared<const KeptPage>(page);
    auto& first = pages_[held->second];
    auto& known = first->duplicate_urls;
    if (page.url != first->url && std::find(known.begin(), known.end(), page.url) == known.end()) {
        auto more = std::make_shared<KeptPage>(*first);  // a grade in progress may be reading the old one
        more->duplicate_urls.push_back(page.url);
        first = std::move(more);
    }
    if (copy && (page.url != first->url || page.sha256 != first->sha256)) {
        auto more = std::make_shared<KeptPage>(*first);
        auto others = more->about.has("occurrences") ? *more->about.find("occurrences") : json::Value::array();
        if (std::none_of(others.as_array().begin(), others.as_array().end(), [&](const auto& one) { return one.str("url") == page.url && one.str("sha256") == page.sha256; })) {
            auto other = document_record(page);
            other.erase("duplicate_urls");
            other.erase("occurrences");
            other.set("dedup", dedup_evidence(current, *copy, *rules_.dedup));
            others.push(std::move(other));
            more->about.set("occurrences", std::move(others));
            first = std::move(more);
        }
    }
    if (options_.kept) options_.kept(*first);
    auto row = step("duplicate", copy ? copy->reason : "content_sha256", {{"url", url}});
    if (copy) row.set("dedup", dedup_evidence(current, *copy, *rules_.dedup));
    ports_.log.append(std::move(row));
    return candidate;
}

Collection::Stop Collection::grade(const std::vector<std::shared_ptr<const KeptPage>>& pages, long long fetches) {
    const auto model = ports_.judge.service().identity();
    std::vector<const KeptPage*> shown;
    for (const auto& page : pages) shown.push_back(page.get());
    const Slot slot(slots_ ? &slots_->judge : nullptr);
    if (halting_) return std::nullopt;
    ++spend_.judge_calls;
    const auto failed = [&](const AiError& e, const json::Value& call) -> Stop {
        ports_.log.append(step("grade", "served_grade_failed", {{"refusal", e.code}, {"model", model}, {"model_call", call}}));
        if (!contract(e.code)) return std::nullopt;  // without a grade the run just goes on
        std::lock_guard lock(mu_);
        failure_ = "served grade " + e.code + ": " + brief(e.what());
        return "failed";
    };
    Grade grade;
    try {
        if (!ports_.models) grade = ports_.judge.grade(question_.text, shown);
        else {
            json::Array records{question_.json()};
            for (const auto* page : shown) records.push_back(document_record(*page));
            const auto said = ports_.models->record({.phase = "grade", .model = model, .request = port_input(records)}, [&] { return ports_.judge.grade(question_.text, shown).json(); });
            grade = {said.find("satisfied")->as_bool(), said.find("confidence")->as_number(), said.str("reason"), *said.find("model_call")};
        }
    } catch (const AiCallError& e) {
        return failed(e, e.evidence);
    } catch (const AiError& e) {
        return failed(e, {});
    }
    ports_.log.append(step("grade", std::string(grade.satisfied ? "True" : "False") + ": " + grade.reason, {{"model", model}, {"model_call", grade.call}}));
    std::lock_guard lock(mu_);
    last_grade_ = fetches;
    return grade.satisfied && grade.confidence >= rules_.grade_threshold ? Stop("goal_satisfied") : std::nullopt;
}

const std::vector<std::string> Collection::reference_hosts() const {
    std::lock_guard lock(mu_);
    return references_.hosts();
}

long long Collection::reference_hops(const std::string& url) const {
    std::lock_guard lock(mu_);
    const auto cited = cited_.find(url);
    return cited == cited_.end() ? 0 : cited->second.hops;
}

std::optional<std::string> Collection::reference_origin(const std::string& url) const {
    std::lock_guard lock(mu_);
    const auto cited = cited_.find(url);
    return cited == cited_.end() ? std::nullopt : std::optional(cited->second.origin);
}

bool Collection::claim_cited_by(const KeptPage& page) {
    const auto hops = reference_hops(page.url);
    std::lock_guard lock(mu_);
    return rules_.references && hops < rules_.references->max_hops && references_.claim_query(page);
}

bool Collection::follow(const KeptPage& page, const json::Value& reference, double score, const Scope& scope, long long hops, const std::optional<std::string>& origin) {
    const auto target = reference.str("target_url");
    {
        std::lock_guard lock(mu_);
        const auto chosen = references_.consider(page, reference, score, scope, hops, visited_, ports_.log, origin);
        if (!chosen) return false;
        cited_[target] = {*chosen, hops + 1, target};
        queue(-score, target, 0, *chosen);
    }
    if (ports_.use) ports_.use->leads(page, target);
    return true;
}

std::vector<PageLink> Collection::score(const KeptPage& page, std::vector<PageLink> links) {
    auto about = page;
    about.links = std::move(links);
    return ports_.scorer.score(question_, about, ports_.log, spend_);
}

std::vector<std::shared_ptr<const KeptPage>> Collection::pages() const {
    std::lock_guard lock(mu_);
    return pages_;
}

std::vector<std::string> Collection::followed_leads() const {
    std::lock_guard lock(mu_);
    return followed_;
}

json::Value Collection::state() const {
    std::lock_guard lock(mu_);
    auto places = frontier_;
    auto visited = visited_;
    for (const auto& [url, place] : busy_) {
        places.push_back(place);
        visited.erase(url);
    }
    std::sort(places.begin(), places.end());
    json::Array frontier;
    for (const auto& [priority, url, depth] : places) frontier.push_back(json::Array{std::max(-1.0, priority), url, depth});
    auto scopes = json::Value::object(), hops = json::Value::object(), origins = json::Value::object();
    for (const auto& [url, cited] : cited_) {
        scopes.set(url, cited.scope.json());
        hops.set(url, cited.hops);
        origins.set(url, cited.origin);
    }
    return fields({{"frontier", frontier}, {"visited", strings({visited.begin(), visited.end()})}, {"reference_hosts", strings(references_.hosts())}, {"reference_scopes", scopes},
                   {"reference_hops", hops}, {"reference_origins", origins}, {"window_start", window_start_}, {"window_new", window_new_},
                   {"last_grade", last_grade_}, {"semantic_sources", json::Array{}}, {"content_revisions", json::Array(revisions_.begin(), revisions_.end())}});
}

void Collection::restore(const json::Value& state, const std::vector<KeptPage>& pages, std::optional<long long> since) {
    spend_.restore(ports_.log.rows(), rules_.record);
    std::lock_guard lock(mu_);
    if (!frontier_.empty() || !visited_.empty() || !pages_.empty()) throw std::logic_error("a run is restored before it collects");
    for (const char* key : {"frontier", "visited"})
        if (!state.find(key) || !state.find(key)->is_array()) throw std::invalid_argument(std::string("the saved state has no ") + key);
    // Its places are in the queue of `work` already.
    for (const auto& place : state.find("frontier")->as_array()) frontier_.emplace_back(place.as_array().at(0).as_number(), place.as_array().at(1).as_string(), place.as_array().at(2).as_int());
    std::make_heap(frontier_.begin(), frontier_.end(), std::greater<>());
    if (const auto* scopes = state.find("reference_scopes"))
        for (const auto& [url, scope] : scopes->members())
            cited_[url] = {Scope::from(scope), state.find("reference_hops")->integer(url), state.find("reference_origins")->str(url)};
    if (const auto* hosts = state.find("reference_hosts")) {
        std::vector<std::string> names;
        for (const auto& host : hosts->as_array()) names.push_back(host.as_string());
        auto rows = ports_.log.rows();
        if (since) rows.resize(static_cast<size_t>(*since));  // later decisions are made once more, and their pages queued
        references_.restore(rows, names);
    }
    if (const auto* revisions = state.find("content_revisions")) revisions_ = revisions->as_array();
    for (const auto& url : state.find("visited")->as_array()) visited_.insert(url.as_string());
    window_start_ = state.integer("window_start");
    window_new_ = state.integer("window_new");
    last_grade_ = state.integer("last_grade");
    for (const auto& page : pages) {
        if (held_.count(page.sha256)) throw std::invalid_argument("the same page was saved twice");
        adopt(page);
    }
    if (ports_.work) catch_up();
}

void Collection::adopt(const KeptPage& page) {
    held_.emplace(page.sha256, pages_.size());
    if (rules_.dedup) options_.copies->put({page.sha256, page.sha256, page.url, page.sha256, print_of(page, *rules_.dedup), 0});
    pages_.push_back(std::make_shared<const KeptPage>(page));
}

// What was read after `state` was saved stands in the source work, so no page is read twice and none is lost.
void Collection::catch_up() {
    const auto seen = [&](const json::Value& request) {
        const auto url = request.str("url");
        if (request.integer("reference_hops")) cited_[url] = {Scope::from(*request.find("scope")), request.integer("reference_hops"), request.str("reference_origin")};
        wished_[{url, request.integer("depth")}] = request;
        return url;
    };
    std::vector<Place> open;
    const bool from_start = pages_.empty() && visited_.empty();
    const bool queues = ports_.work->report().frontier;
    for (const auto& id : ports_.work->operations()) {
        const auto operation = ports_.work->operation(id);
        if (operation.str("schema") != "ghimera.source-operation/1") continue;
        const auto& request = *operation.find("request");
        if (request.has("seed")) {
            const auto address = local_address(request);
            own_[address] = request;
            if (!record::given(operation, "finished_at")) continue;  // read once more, from the bytes that came if they did
            imported_.insert(address);
            if (!record::given(operation, "result")) continue;
            const auto page = page_of(*operation.find("result"));  // a saved state has these pages already
            if (from_start && !held_.count(page.sha256)) adopt(page), ++window_new_;
            continue;
        }
        const auto url = seen(request);
        if (!record::given(operation, "finished_at")) {
            visited_.erase(url);
            const bool came = record::given(operation, "page");
            if (came) received_.insert(url);
            open.emplace_back(came ? -2.0 : -1.0, url, request.integer("depth"));
        } else if (visited_.insert(url).second) {
            if (!queues) throw std::invalid_argument("a page was finished after the run was last saved, and which pages it led to is kept only with [source_work.frontier]");
            if (!record::given(operation, "result")) continue;
            const auto page = page_of(*operation.find("result"));
            if (held_.count(page.sha256)) continue;
            adopt(page);
            ++window_new_;
        }
    }
    for (const auto& entry : ports_.work->queued()) {
        const auto& request = *entry.find("request");
        if (request.has("url")) open.emplace_back(entry.find("priority")->as_number(), seen(request), request.integer("depth"));
    }
    if (queues) frontier_ = std::move(open);
    else frontier_.insert(frontier_.end(), open.begin(), open.end());
    std::make_heap(frontier_.begin(), frontier_.end(), std::greater<>());
}

json::Value Collection::receipt(const std::string& stop) const {
    return fields({{"fetches", spend_.fetches.load()}, {"bytes_read", spend_.bytes_read.load()}, {"judge_calls", spend_.judge_calls.load()},
                   {"encoding_calls", spend_.encoding_calls.load()}, {"encoding_chars", spend_.encoding_chars.load()}, {"accepted_documents", pages().size()},
                   {"elapsed_seconds", std::max(0.0, options_.clock() - started_)}, {"stop_reason", stop}, {"effective_config", rules_.record},
                   {"judge", ports_.judge.service().identity()}});
}

}  // namespace ghn::ai
