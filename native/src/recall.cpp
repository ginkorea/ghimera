#include "recall.hpp"

#include <algorithm>
#include <chrono>
#include <map>
#include <set>

#include "url.hpp"
#include "util.hpp"

namespace ghn::corpus {
namespace {

using json::Value;
using strict::refuse;

const Value& need(const Value& record, const char* key) {
    const auto* value = record.is_object() ? record.find(key) : nullptr;
    if (!value) throw CorpusError(std::string("a record of kept pages has no ") + key);
    return *value;
}

long long bytes_in(const Value& record) { return static_cast<long long>(record_json(record).size()); }

void read_shared(Fields& m, ReaderPolicy& p) {
    p.corpus_id = m.digest("corpus_id", 32);
    p.config_sha256 = m.digest("corpus_config_sha256");
    p.query_encoder = ai::read_embedding_service(m.need("query_encoder"), m.where() + ".query_encoder");
    m.put("query_encoder", p.query_encoder.record);
    p.max_query_chars = m.count("max_query_chars");
    p.max_passage_hits = m.count("max_passage_hits");
}

void read_rest(Fields& m, ReaderPolicy& p, const char* pages) {
    if (const auto* raw = m.get("retrieval")) {
        p.retrieval = read_hybrid(*raw, m.where() + ".retrieval");
        m.put("retrieval", p.retrieval->record);
    }
    m.finish();
    if (p.max_pages > p.max_passage_hits) refuse(m.where() + "." + pages, "is at most max_passage_hits");
    if (p.max_query_chars + static_cast<long long>(py_len(p.query_encoder.text_prefix)) > std::min(p.query_encoder.max_text_chars, p.query_encoder.max_input_chars))
        refuse(m.where() + ".max_query_chars", "with query_encoder.text_prefix is over query_encoder.max_text_chars or max_input_chars");
    p.record = m.out();
}

void check_reader(const ReaderPolicy& p, const Corpus& corpus) {
    corpus.check_ready();
    const auto& c = corpus.config();
    if (corpus.id() != p.corpus_id) throw CorpusError("corpus_id names another store than the one that is open");
    if (c.identity() != p.config_sha256) throw CorpusError("corpus_config_sha256 is not that of the open store: its settings changed, or it is another");
    if (!(c.query_encoder.record == p.query_encoder.record)) throw CorpusError("query_encoder is not the one of the open store");
    if (p.max_query_chars > c.max_query_chars || p.max_passage_hits > c.max_top_k || p.minimum_cosine < c.minimum_cosine)
        throw CorpusError("max_query_chars, max_passage_hits or minimum_cosine goes beyond what the store allows");
}

// The query a bundle or a list of leads holds must be the one its own text and settings describe.
void check_query(const Value& query, const std::string& question, const ReaderPolicy& p) {
    const auto encoded = p.query_encoder.text_prefix + question;
    const auto& call = need(query, "encoding_call");
    const auto* retrieval = query.find("retrieval");
    if (query.str("corpus_id") != p.corpus_id || query.str("config_sha256") != p.config_sha256 || query.str("query_sha256") != sha256_hex(question) ||
        !(need(call, "service") == p.query_encoder.record) || !(need(call, "input_sha256") == Value(json::Array{sha256_hex(encoded)})) ||
        call.integer("input_chars") != static_cast<long long>(py_len(encoded)) || call.str("outcome") != "success" ||
        (retrieval ? !p.retrieval || !(need(*retrieval, "policy") == p.retrieval->record) : p.retrieval.has_value()) ||
        static_cast<long long>(need(query, "hits").size()) > p.max_passage_hits)
        throw CorpusError("a kept answer of the store is not the one to its question and settings");
}

void check_question(const std::string& question, const ReaderPolicy& p) {
    if (py_strip(question).empty() || static_cast<long long>(py_len(question)) > p.max_query_chars) throw CorpusError("the question is empty or over max_query_chars");
}

Question question_for(const std::string& text, const ReaderPolicy& p, PassageReranker* reranker, RerankInvoker* invoker) {
    Question q;
    q.text = text;
    q.top_k = p.max_passage_hits;
    q.languages = p.languages;
    q.retrieval = p.retrieval;
    q.reranker = reranker;
    q.invoker = invoker;
    return q;
}

class Limit {
public:
    explicit Limit(double seconds) : end_(std::chrono::steady_clock::now() + std::chrono::duration<double>(seconds)) {}
    void check() const { if (std::chrono::steady_clock::now() > end_) throw CorpusError("timeout_seconds has passed"); }

private:
    std::chrono::time_point<std::chrono::steady_clock, std::chrono::duration<double>> end_;
};

void check_bundle(const Value& bundle, const ReaderPolicy& p) {
    const auto wrong = [] { throw CorpusError("a kept answer of the store does not hold together"); };
    const auto& question = need(bundle, "query_text").as_string();
    const auto& query = need(bundle, "query");
    if (bundle.str("schema") != "ghimera.corpus-evidence/1" || !(need(bundle, "policy") == p.record) || bundle.str("source_mode") != "retained_snapshot" ||
        bundle.str("source_age") != "unknown" || !(need(bundle, "current_intent_verified") == Value(false)) || bytes_in(bundle) > p.max_response_bytes) wrong();
    check_question(question, p);
    check_query(query, question, p);
    std::map<std::string, Original> pages;
    for (const auto& source : need(bundle, "sources").as_array()) {
        auto page = read_original(source);
        if (static_cast<long long>(page.bytes.size()) > p.max_original_bytes) wrong();
        const auto id = page.id;
        if (!pages.emplace(id, std::move(page)).second) wrong();
    }
    std::set<long long> omitted;
    for (const auto& one : need(bundle, "omissions").as_array()) omitted.insert(one.integer("passage_id"));
    auto selected = Value::array();
    std::set<std::string> used;
    for (const auto& hit : need(query, "hits").as_array()) {
        const auto& passage = need(hit, "passage");
        if (!p.languages.empty() && !std::count(p.languages.begin(), p.languages.end(), passage.str("language"))) wrong();
        if (omitted.erase(hit.integer("passage_id"))) continue;
        const auto page = pages.find(passage.str("document_id"));
        if (page == pages.end() || need(hit, "cosine").as_number() < p.minimum_cosine) wrong();
        check_passage(passage, page->second);
        used.insert(page->first);
        selected.push(hit.integer("passage_id"));
    }
    if (!omitted.empty() || used.size() != pages.size() || static_cast<long long>(pages.size()) > p.max_pages || !(need(bundle, "selected_passages") == selected)) wrong();
}

bool lead_address(const std::string& url) {
    if (std::any_of(url.begin(), url.end(), [](unsigned char c) { return c < 33 || c == 127; })) return false;
    const auto parts = url_split(url);
    const auto host = parts.hostname();
    const auto last = parts.netloc.rfind(':');
    const auto port = last == std::string::npos || parts.netloc.find(']', last) != std::string::npos ? "" : parts.netloc.substr(last + 1);
    return (parts.scheme == "http" || parts.scheme == "https") && !host.empty() && host.find('[') == std::string::npos && parts.netloc.find('@') == std::string::npos &&
           port.find_first_not_of("0123456789") == std::string::npos && port.size() <= 5 && (port.empty() || std::stoi(port) < 65536);
}

}  // namespace

ReaderPolicy read_reader_policy(const Value& raw, const std::string& where) {
    Fields m(raw, where);
    ReaderPolicy p;
    m.one_of("schema", {"ghimera.corpus-evidence-config/1"});
    read_shared(m, p);
    p.max_pages = m.count("max_documents");
    p.max_original_bytes = m.count("max_original_bytes");
    p.max_response_bytes = m.count("max_response_bytes");
    p.minimum_cosine = m.cosine("minimum_cosine");
    p.languages = m.languages("languages");
    p.timeout_seconds = m.above_zero("timeout_seconds");
    m.one_of("source_mode", {"retained_snapshot"});
    read_rest(m, p, "max_documents");
    return p;
}

ReaderPolicy read_leads_policy(const Value& raw, const std::string& where) {
    Fields m(raw, where);
    ReaderPolicy p;
    m.one_of("schema", {"ghimera.corpus-search/1"});
    read_shared(m, p);
    p.max_pages = m.count("max_results");
    p.max_original_bytes = m.count("max_original_bytes");
    p.max_response_bytes = m.count("max_response_bytes");
    p.max_title_chars = m.count("max_title_chars");
    p.max_snippet_chars = m.count("max_snippet_chars");
    p.minimum_cosine = m.cosine("minimum_cosine");
    p.languages = m.languages("languages");
    read_rest(m, p, "max_results");
    return p;
}

ReusePolicy read_reuse_policy(const Value& raw, const std::string& where) {
    Fields m(raw, where);
    ReusePolicy p;
    m.one_of("schema", {"ghimera.research-reuse/1"});
    p.reader = read_reader_policy(m.need("reader"), where + ".reader");
    m.put("reader", p.reader.record);
    p.max_queries = m.count("max_queries");
    p.max_input_chars = m.count("max_input_chars");
    p.max_snapshot_bytes = m.count("max_snapshot_bytes");
    p.max_source_documents = m.count("max_source_documents");
    m.one_of("query_mode", {"intent_and_planned_queries"});
    p.assess_before_discovery = m.flag("assess_before_discovery");
    m.one_of("source_age_policy", {"explicit_unknown"});
    m.finish();
    if (p.max_input_chars <= static_cast<long long>(py_len(p.reader.query_encoder.text_prefix))) refuse(where + ".max_input_chars", "leaves room for a question after text_prefix");
    if (p.max_snapshot_bytes < p.reader.max_response_bytes) refuse(where + ".max_snapshot_bytes", "is at least reader.max_response_bytes");
    if (p.max_source_documents < p.reader.max_pages) refuse(where + ".max_source_documents", "is at least reader.max_documents");
    p.record = m.out();
    return p;
}

RetainedReader::RetainedReader(ReaderPolicy policy, Corpus& corpus, Encoder& query_encoder, PassageReranker* reranker)
    : policy_(std::move(policy)), corpus_(corpus), encoder_(query_encoder), reranker_(reranker) { check_reader(policy_, corpus_); }

Value RetainedReader::read(const std::string& question, RerankInvoker* invoker, const std::function<void(const Value&)>& observe, const Value& reserved) const {
    check_reader(policy_, corpus_);
    check_question(question, policy_);
    const Limit limit(policy_.timeout_seconds);
    auto ask = question_for(question, policy_, reranker_, invoker);
    ask.observe = observe;
    ask.reserved = reserved;
    const auto query = corpus_.search(ask, encoder_);
    const auto& hits = need(query, "hits").as_array();
    const auto omission = [](long long id, const char* reason) { return object({{"passage_id", id}, {"reason", reason}}); };
    const auto bundle = [&](const json::Array& sources, const json::Array& selected, json::Array omissions, size_t undecided) {
        for (size_t i = undecided; i < hits.size(); ++i) omissions.push_back(omission(hits[i].integer("passage_id"), "response_bytes"));
        return object({{"schema", "ghimera.corpus-evidence/1"}, {"policy", policy_.record}, {"query_text", question}, {"query", query}, {"sources", sources},
                       {"selected_passages", selected}, {"omissions", omissions}, {"source_mode", "retained_snapshot"}, {"source_age", "unknown"},
                       {"current_intent_verified", false}});
    };
    json::Array sources, selected, omissions;
    if (bytes_in(bundle(sources, selected, omissions, 0)) > policy_.max_response_bytes) throw CorpusError("even the list of passages found is over max_response_bytes");
    std::set<std::string> held;
    for (size_t i = 0; i < hits.size(); ++i) {
        limit.check();
        const auto id = hits[i].integer("passage_id");
        const auto page = need(hits[i], "passage").str("document_id");
        const char* reason = nullptr;
        auto more = sources;
        if (need(hits[i], "cosine").as_number() < policy_.minimum_cosine) reason = "minimum_cosine";
        else if (!held.count(page)) {
            if (static_cast<long long>(sources.size()) >= policy_.max_pages) reason = "document_limit";
            else {
                auto original = corpus_.document(page);
                if (static_cast<long long>(original.bytes.size()) > policy_.max_original_bytes) reason = "original_bytes";
                else more.push_back(std::move(original.record));
            }
        }
        if (!reason) {
            auto chosen = selected;
            chosen.push_back(id);
            if (bytes_in(bundle(more, chosen, omissions, i + 1)) > policy_.max_response_bytes) reason = "response_bytes";
            else {
                sources = std::move(more);
                selected = std::move(chosen);
                held.insert(page);
            }
        }
        if (reason) omissions.push_back(omission(id, reason));
    }
    auto result = bundle(sources, selected, omissions, hits.size());
    check_bundle(result, policy_);
    return result;
}

Recall::Recall(ReusePolicy policy, const RetainedReader& reader, std::string intent, RunReranking* reranking, const Value& earlier)
    : policy_(std::move(policy)), reader_(&reader), intent_(std::move(intent)), reranking_(reranking) {
    if (!(reader_->policy().record == policy_.reader.record)) throw CorpusError("the store is opened with another reader than research.retained_evidence names");
    if (reader_->reranks() && !reranking_) throw CorpusError("this store re-ranks, so research.reranking and the run's log are needed");
    if (py_strip(intent_).empty()) throw CorpusError("there is no question to answer");
    if (!earlier.is_null()) take_up(earlier);
}

Recall::Recall(ReusePolicy policy, std::string intent, RunReranking* reranking, const Value& report)
    : policy_(std::move(policy)), reader_(nullptr), intent_(std::move(intent)), reranking_(reranking) { take_up(report); }

void Recall::take_up(const Value& earlier) {
    if (earlier.str("schema") != report().str("schema") || !(need(earlier, "policy") == policy_.record) || earlier.str("intent") != intent_ ||
        (reranking_ && !(need(earlier, "reranking_policy") == reranking_->policy().record)))
        throw CorpusError("the earlier report is about another question or was made under other settings");
    std::set<std::string> found;
    for (const auto& bundle : need(earlier, "snapshots").as_array()) {
        check_bundle(bundle, policy_.reader);
        admit(bundle);
        found.insert(record_digest(bundle));
        bundles_.push_back(bundle);
    }
    long long chars = 0;
    for (const auto& one : need(earlier, "observations").as_array()) {
        chars += static_cast<long long>(py_len(policy_.reader.query_encoder.text_prefix) + py_len(need(one, "query_text").as_string()));
        const auto& bundle = need(one, "bundle_sha256");
        if (const auto* call = one.find("encoding_call"); call && !call->is_null()) {
            const auto asked = policy_.reader.query_encoder.text_prefix + one.str("query_text");
            if (!(need(*call, "service") == policy_.reader.query_encoder.record) || call->integer("input_chars") != static_cast<long long>(py_len(asked)) || !(need(*call, "input_sha256") == Value(json::Array{sha256_hex(asked)})))
                throw CorpusError("a question of the earlier report was put to another encoder");
        }
        for (const auto& held : bundles_) {
            if (!bundle.is_string() || record_digest(held) != bundle.as_string()) continue;
            const auto& query = need(held, "query");
            const auto part = [](const Value& from, const char* key) { const auto* found = from.find(key); return found ? *found : Value(); };
            if (held.str("query_text") != one.str("query_text") || !(part(query, "encoding_call") == part(one, "encoding_call")) || !(part(query, "encoding_recovery") == part(one, "encoding_recovery")))
                throw CorpusError("what the store answered in the earlier report is not the answer to its question");
        }
        if ((one.str("outcome") == "success") != bundle.is_string() || (bundle.is_string() && !found.erase(bundle.as_string())))
            throw CorpusError("the earlier report does not account for each of its questions");
        observations_.push_back(one);
    }
    if (!found.empty() || static_cast<long long>(observations_.size()) > policy_.max_queries || chars > policy_.max_input_chars)
        throw CorpusError("the earlier report does not account for each of its questions");
}

// Room for what one more question found, and for a re-ranked answer its proof in the run's log.
void Recall::admit(const Value& bundle) const {
    std::set<std::string> pages;
    long long bytes = bytes_in(bundle);
    for (const auto& one : bundles_) bytes += bytes_in(one);
    const auto count = [&](const Value& from) { for (const auto& source : need(from, "sources").as_array()) pages.insert(record_digest(source)); };
    for (const auto& one : bundles_) count(one);
    count(bundle);
    if (bytes > policy_.max_snapshot_bytes) throw CorpusError("what the store answered is over max_snapshot_bytes");
    if (static_cast<long long>(pages.size()) > policy_.max_source_documents) throw CorpusError("the store answered with more pages than max_source_documents");
    const auto& query = need(bundle, "query");
    if (const auto* learned = query.find("reranking")) {
        if (!reranking_) throw CorpusError("a re-ranked answer needs the run's log");
        std::vector<RerankCandidate> candidates;
        const auto& request = need(*learned, "request");
        for (const auto& c : need(request, "candidates").as_array())
            candidates.push_back({c.integer("passage_id"), c.str("document_id"), c.str("passage_sha256"), c.str("text"), c.str("language"), need(c, "cosine").as_number()});
        reranking_->check(rerank_request(read_rerank_policy(need(request, "policy"), "reranking"), request.str("corpus_id"), request.str("config_sha256"),
                                         request.integer("generation"), request.str("query"), std::move(candidates)),
                          need(*learned, "scores"), query.has("reranking_run") ? need(query, "reranking_run") : Value(), "retained");
    }
}

void Recall::ask(const std::string& question, std::optional<RerankDecision> decision, QuestionLog* log) {
    check_question(question, policy_.reader);
    const bool again = decision && decision->original;
    if (!again && std::any_of(bundles_.begin(), bundles_.end(), [&](const auto& one) { return one.str("query_text") == question; })) return;
    const auto prefix = static_cast<long long>(py_len(policy_.reader.query_encoder.text_prefix));
    auto chars = prefix + static_cast<long long>(py_len(question));
    for (const auto& one : observations_) chars += prefix + static_cast<long long>(py_len(one.str("query_text")));
    if (static_cast<long long>(observations_.size()) >= policy_.max_queries) throw CorpusError("max_queries questions were put to the store already");
    if (chars > policy_.max_input_chars) throw CorpusError("the questions to the store are over max_input_chars");
    QuestionLog::Turn turn;
    if (log) turn = log->before(*reader_, question), decision = turn.reranking;
    std::unique_ptr<RerankInvoker> invoker;
    if (reader_->reranks() && turn.kept.is_null()) {
        if (!decision) throw CorpusError("re-ranking inside a run names the work it belongs to");
        invoker = reranking_->decide(std::move(*decision));
    }
    Value call;
    const auto note = [&](const char* outcome, const char* reason, const Value& bundle_sha, const Value& used) {
        auto one = object({{"query_text", question}, {"outcome", outcome}, {"encoding_call", call}, {"bundle_sha256", bundle_sha}, {"reason", reason}});
        if (!used.is_null()) one.set("encoding_recovery", used);
        observations_.push_back(std::move(one));
    };
    try {
        auto bundle = turn.kept;
        if (bundle.is_null()) bundle = reader_->read(question, invoker.get(), [&](const Value& made) { call = made; }, turn.reserved);
        else check_bundle(bundle, policy_.reader), log = nullptr;
        const auto& query = need(bundle, "query");
        const auto* used = query.find("encoding_recovery");
        call = need(query, "encoding_call");
        admit(bundle);
        if (log) std::exchange(log, nullptr)->after(bundle);
        note("success", "snapshot_admitted", record_digest(bundle), used ? *used : Value());
        bundles_.push_back(std::move(bundle));
    } catch (...) {
        if (log) log->after({});
        note("refused", "query_refused", {}, {});
        throw;
    }
}

Value Recall::report() const {
    auto out = object({{"schema", reranking_ ? "ghimera.research-retrieval/2" : "ghimera.research-retrieval/1"}, {"policy", policy_.record}, {"intent", intent_},
                       {"observations", observations_}, {"snapshots", bundles_}});
    if (reranking_) out.set("reranking_policy", reranking_->policy().record);
    return out;
}

Value Recall::originals() const {
    auto out = Value::array();
    std::set<std::string> seen;
    for (const auto& bundle : bundles_) {
        const auto& query = need(bundle, "query");
        const auto& call = need(query, "encoding_call");
        for (const auto& source : need(bundle, "sources").as_array()) {
            const auto id = record_digest(source);
            if (!seen.insert(id).second) continue;
            out.push(object({{"document", source},
                             {"origin", object({{"schema", "ghimera.graph-retained-origin/1"}, {"document_sha256", id}, {"corpus_id", need(query, "corpus_id")},
                                                {"config_sha256", need(query, "config_sha256")}, {"generation", need(query, "generation")},
                                                {"bundle_sha256", record_digest(bundle)}, {"query_sha256", need(query, "query_sha256")},
                                                {"encoding_call_sha256", record_digest(call)}, {"source_mode", "retained_snapshot"}, {"source_age", "unknown"}})},
                             {"query_text", need(bundle, "query_text")}, {"encoding_call", call}}));
        }
    }
    return out;
}

Value Recall::notices() const {
    auto out = Value::array();
    const auto kept = originals();
    for (const auto& one : kept.as_array()) {
        const auto& document = need(one, "document");
        out.push(object({{"document_sha256", need(need(one, "origin"), "document_sha256")}, {"source_sha256", need(document, "sha256")},
                         {"text_sha256", sha256_hex(need(need(document, "extracted"), "text").as_string())}, {"source_url", need(document, "url")},
                         {"source_mode", "retained_snapshot"}, {"source_age", "unknown"}}));
    }
    return out;
}

Leads find_leads(const ReaderPolicy& policy, Corpus& corpus, Encoder& query_encoder, const std::string& question, long long limit, long long max_bytes,
                 PassageReranker* reranker, RerankInvoker* invoker, const Value& reserved) {
    check_reader(policy, corpus);
    check_question(question, policy);
    auto ask = question_for(question, policy, reranker, invoker);
    ask.reserved = reserved;
    const auto query = corpus.search(ask, query_encoder);
    const auto cap = std::min(max_bytes, policy.max_response_bytes);
    Leads out;
    json::Array sources, selected, omissions;
    const auto omit = [&](const char* reason) {
        if (std::none_of(omissions.begin(), omissions.end(), [&](const auto& one) { return one.as_string() == reason; })) omissions.push_back(reason);
    };
    const auto record = [&](const json::Array& pages, const json::Array& passages) {
        return object({{"schema", "ghimera.corpus-leads/1"}, {"binding_revision", "corpus-search/1:" + record_digest(policy.record)}, {"query_text", question},
                       {"query", query}, {"sources", pages}, {"selected_passages", passages}, {"omissions", omissions}});
    };
    if (bytes_in(record({}, {})) > cap) throw CorpusError("even the list of passages found is over max_response_bytes");
    std::set<std::string> used;
    for (const auto& hit : need(query, "hits").as_array()) {
        const auto& passage = need(hit, "passage");
        const auto url = passage.str("source_url");
        if (static_cast<long long>(sources.size()) >= std::min(limit, policy.max_pages)) { omit("result_limit"); break; }
        if (need(hit, "cosine").as_number() < policy.minimum_cosine) { omit("minimum_cosine"); continue; }
        if (used.count(url)) { omit("same_source"); continue; }
        if (!lead_address(url)) { omit("non_http_source"); continue; }
        const auto page = corpus.document(passage.str("document_id"));
        if (static_cast<long long>(page.bytes.size()) > policy.max_original_bytes) { omit("original_bytes"); continue; }
        auto pages = sources, passages = selected;
        pages.push_back(page.record);
        passages.push_back(hit.integer("passage_id"));
        if (bytes_in(record(pages, passages)) > cap) { omit("response_bytes"); continue; }
        sources = std::move(pages);
        selected = std::move(passages);
        used.insert(url);
        out.hits.push_back({url, py_prefix(page.title, static_cast<size_t>(policy.max_title_chars)), py_prefix(passage.str("text"), static_cast<size_t>(policy.max_snippet_chars)),
                            object({{"schema", "ghimera.corpus-lead/1"}, {"corpus_id", policy.corpus_id}, {"generation", need(query, "generation")},
                                    {"document_id", page.id}, {"passage_id", hit.integer("passage_id")}, {"cosine", need(hit, "cosine")}}), {}});
    }
    out.record = record(sources, selected);
    if (bytes_in(out.record) > cap) throw CorpusError("the list of pages found is over max_response_bytes");
    return out;
}

namespace {

class StoreEngine : public SearchEngine {
public:
    StoreEngine(ReaderPolicy policy, std::shared_ptr<Library> library) : policy_(std::move(policy)), library_(std::move(library)) {
        check_reader(policy_, library_->corpus);
        if (library_->corpus.config().reranking) throw CorpusError("a store that re-ranks is searched by research runs only, which keep the log that needs");
    }
    std::string identity() const override { return "evidence-corpus/corpus-search/1:" + record_digest(policy_.record); }
    const ServicePolicy& service() const override { return policy_.query_encoder.http; }
    Value binding(const std::string& question) const override {
        const std::lock_guard lock(library_->mu);
        return library_->corpus.binding(question);
    }
    std::vector<SearchHit> ask(ServiceWire&, const SearchAsk& ask) const override {
        const std::lock_guard lock(library_->mu);
        try {
            auto found = find_leads(policy_, library_->corpus, *library_->query_encoder, ask.text, ask.results, ask.max_bytes, nullptr, nullptr, ask.log ? ask.log->reserved() : Value());
            if (ask.received) *ask.received = record_json(found.record);
            return std::move(found.hits);
        } catch (const std::exception& e) {
            throw ServiceError(std::string("the store: ") + e.what());
        }
    }

private:
    ReaderPolicy policy_;
    std::shared_ptr<Library> library_;
};

}  // namespace

std::shared_ptr<const SearchEngine> store_engine(const Value& raw, const std::string& where, std::shared_ptr<Library> library) {
    auto policy = read_leads_policy(raw, where);
    if (!library) refuse(where + ".schema", "searches a store of kept pages, so it needs --store FILE");
    try {
        return std::make_shared<StoreEngine>(std::move(policy), std::move(library));
    } catch (const CorpusError& e) { refuse(where, e.what()); }
}

}  // namespace ghn::corpus
