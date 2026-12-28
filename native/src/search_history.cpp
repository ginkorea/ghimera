#include "search_history.hpp"
#include "compat/index.hpp"

#include <algorithm>
#include <random>

#include "record_json.hpp"
#include "record_shapes.hpp"
#include "rx.hpp"
#include "util.hpp"

namespace ghn {

using json::Value;
using record::given;
using ai::fields;

std::pair<std::string, std::string> named(const SearchProvider& provider) {
    const auto cut = provider.identity.find('/');
    if (cut == std::string::npos) return {provider.identity, "1"};
    return {provider.identity.substr(0, cut), provider.identity.substr(cut + 1)};
}

namespace {

void must(bool holds, const char* why) {
    if (!holds) throw JournalError(why);
}

bool searches(const Value& row) { return row.str("event") == "fetch" && starts_with(row.str("route"), "search:"); }

long long searches_before(const Rows& rows) {
    return std::count_if(rows.begin(), rows.end(), [](const auto* row) {
        const auto* query = row->find("query_reservation");
        return (query && query->str("channel") == "discovery") || (searches(*row) && !given(*row, "query_ack"));
    });
}

Value request_of(const Value& reservation) { return record::parse("SearchRequest", record::unpack(reservation.str("request_json"))); }

// A research recipe bounds each question it may send.
void check_allowance(const Value& config, const Value& request) {
    const auto* research = config.find("research");
    if (!research || !research->is_object()) return;
    const auto* http = config.find("http");
    must(static_cast<int64_t>(py_len(request.find("query")->str("text"))) <= research->integer("max_query_chars") &&
             request.integer("limit") <= research->integer("results_per_query") &&
             (!http || !http->is_object() || request.integer("max_bytes") <= http->integer("max_response_bytes")) &&
             request.find("timeout_seconds")->as_number() <= config.find("request_timeout_seconds")->as_number(),
         "a search is over the recipe's allowance");
}

Value ack_of(long long reservation, const char* outcome, const std::string& result) {
    return fields({{"schema", "ghimera.query-ack/1"}, {"reservation_sequence", reservation}, {"outcome", outcome},
                   {"result_json", result.empty() ? Value() : Value(record::pack(result))}, {"result_sha256", result.empty() ? Value() : Value(sha256_hex(result))}});
}

bool of_store(const Value* row) {
    const auto* query = row->find("query_reservation");
    return query && query->str("channel") == "retained";
}

std::string operation_id() {
    std::random_device entropy;
    std::string id;
    char part[9];
    for (int i = 0; i < 4; ++i) {
        std::snprintf(part, sizeof part, "%08x", entropy());
        id += part;
    }
    return id;
}

// The kept answer in this row.
Value observation_of(const Rows& rows, const Value& row) {
    const auto& ack = *row.find("query_ack");
    const auto& reservation = *rows[static_cast<size_t>(ack.integer("reservation_sequence"))]->find("query_reservation");
    auto one = Value::object();
    one.set("schema", "chimera.search-observation/1");
    one.set("sequence", row.integer("sequence"));
    one.set("provider", reservation.str("provider"));
    one.set("provider_revision", reservation.str("provider_revision"));
    one.set("query", *request_of(reservation).find("query"));
    one.set("response", record::parse("SearchResponse", record::unpack(ack.str("result_json"))));
    return record::read("SearchObservation", one);
}

std::vector<SearchHit> hits_of(const Value& response, const std::string& provider) {
    std::vector<SearchHit> hits;
    for (const auto& hit : response.find("hits")->as_array()) {
        const auto* index = hit.find("index_evidence");
        hits.push_back({hit.str("url"), hit.str("title"), hit.str("snippet"), index ? *index : Value(), provider});
    }
    return hits;
}

}  // namespace

std::vector<long long> check_query_rows(const Value& config, const Rows& rows) {
    std::map<long long, const Value*> pending;
    std::set<std::string> operations;
    const auto* recovery = config.find("research_recovery");
    const bool allowed = recovery && recovery->is_object() && recovery->str("query_control") == "serial_acknowledged";
    const auto* research = config.find("research");
    const auto* reuse = research && research->is_object() ? research->find("retained_evidence") : nullptr;
    long long retained = 0, chars = 0;
    for (const auto* row : rows) {
        const auto place = row->integer("sequence");
        if (const auto* query = row->find("query_reservation")) {
            must(allowed, "the log holds reserved searches, and the recipe has no query_control");
            must(operations.insert(query->str("operation_id")).second && pending.empty(), "searches were reserved twice or at the same time");
            auto bare = ledger_row("query_intent", "query_reserved");
            bare.set("sequence", place);
            bare.set("query_reservation", *query);
            must(*row == bare, "a search's reservation holds more than itself");
            const auto stage = query->find("cursor")->str("stage");
            const bool discovery = query->str("channel") == "discovery";
            must(sha256_hex(record::unpack(query->str("request_json"))) == query->str("request_sha256") && !query->str("request_json").empty() &&
                     given(*query, "search_reservation") == discovery && given(*query, "fetch_reservation") == discovery && given(*query, "retained_reservation") != discovery &&
                     (stage == "initial_retained" || stage == "planned_retained") != discovery &&
                     (stage == "cited_by") == given(*query->find("cursor"), "parent_sequence"),
                 "a search's reservation does not hold together");
            if (discovery) {
                const Rows before(rows.begin(), rows.begin() + place);
                check_allowance(config, request_of(*query));
                must(query->integer("search_reservation") == searches_before(before) + 1 && query->integer("fetch_reservation") == count_fetches(config, before) + 1,
                     "searches are not counted in order");
            } else {
                must(reuse && reuse->is_object() && given(*query, "corpus"), "the log holds a question to a store that the recipe does not name");
                const auto &reader = *reuse->find("reader"), &corpus = *query->find("corpus");
                const auto length = static_cast<long long>(py_len(record::unpack(query->str("request_json"))));
                must(query->integer("retained_reservation") == ++retained && retained <= reuse->integer("max_queries") && (chars += query->integer("input_chars")) <= reuse->integer("max_input_chars") &&
                         query->integer("input_chars") == length + static_cast<long long>(py_len(reader.find("query_encoder")->str("text_prefix"))) && length <= reader.integer("max_query_chars") &&
                         query->str("provider") == "retained-corpus" && query->str("provider_revision") == reader.str("corpus_config_sha256") && corpus.str("corpus_id") == reader.str("corpus_id") &&
                         corpus::read_corpus_config(*corpus.find("configuration")).identity() == reader.str("corpus_config_sha256"),
                     "a question to the store of kept pages is not counted in order, over its limits or put to another store");
            }
            pending.emplace(place, query);
        }
        if (const auto* ack = row->find("query_ack")) {
            const auto original = pending.find(ack->integer("reservation_sequence"));
            must(original != pending.end(), "a search answer does not match one reserved search");
            const auto& query = *original->second;
            const bool returned = ack->str("outcome") == "returned";
            must(returned == given(*ack, "result_json") && returned == given(*ack, "result_sha256"), "a search answer is not kept whole");
            const auto result = returned ? record::unpack(ack->str("result_json")) : "";
            must(!returned || sha256_hex(result) == ack->str("result_sha256"), "a kept search answer was changed");
            // The store answered the question that was written down, in the state that it had then.
            const auto fits = [&](const Value& said, const std::string& question) {
                const auto &corpus = *query.find("corpus"), &asked = *said.find("query");
                must(said.str("query_text") == question && asked.str("corpus_id") == corpus.str("corpus_id") && asked.integer("generation") == corpus.integer("generation") &&
                         asked.str("config_sha256") == corpus::read_corpus_config(*corpus.find("configuration")).identity(),
                     "a kept answer of the store is not the one to its question");
            };
            if (query.str("channel") == "retained") {
                auto bare = ledger_row("query_ack", "retained_query_ended");
                bare.set("sequence", place);
                bare.set("query_ack", *ack);
                must(*row == bare, "an answer of the store holds more than itself");
                if (returned) fits(json::parse(result), record::unpack(query.str("request_json")));
            } else {
                const auto request = request_of(query);
                must(row->str("event") == "fetch" && row->str("route") == "search:" + query.str("provider") + "@" + query.str("provider_revision") &&
                         row->str("query") == request.find("query")->str("text"),
                     "a search answer's row names another engine or question");
                if (returned) {
                    const auto response = record::parse("SearchResponse", result);
                    const auto raw = record::unpack(response.str("raw"));
                    must(row->str("search_response_sha256") == sha256_hex(record::canonical(response)) && row->integer("bytes_read") == static_cast<int64_t>(raw.size()) &&
                             static_cast<int64_t>(raw.size()) <= request.integer("max_bytes") && static_cast<int64_t>(response.find("hits")->size()) <= request.integer("limit") &&
                             !given(*row, "refusal") && record::same(row->find("transport"), response.find("transport")) && row->str("reason") == "grounded_search:" + sha256_hex(raw),
                         "a search answer's row does not fit the kept answer");
                    if (given(query, "corpus")) fits(json::parse(raw), request.find("query")->str("text"));
                } else {
                    must(given(*row, "refusal") && !given(*row, "search_response_sha256") && row->str("reason") == row->str("refusal"), "a search without an answer needs its refusal");
                }
            }
            pending.erase(original);
        }
    }
    std::vector<long long> open;
    for (const auto& [place, _] : pending) open.push_back(place);
    return open;
}

SearchHistory::SearchHistory(ai::StepLog& log, const Value& config, std::vector<Value> earlier) : log_(log), config_(config), observed_(std::move(earlier)) {
    const auto* recovery = config.find("research_recovery");
    keeps_ = recovery && recovery->is_object() && recovery->str("query_control") == "serial_acknowledged";
    if (const auto open = check_query_rows(config, log.rows()); !open.empty()) open_ = open.front();
    at(1, 0);
}

namespace {

Value cursor_at(int round, int index, bool cites) {
    auto cursor = Value::object();
    cursor.set("stage", cites ? "cited_by" : "discovery");
    cursor.set("round_number", round);
    cursor.set("query_index", index);
    return cursor;
}

}  // namespace

void SearchHistory::at(int round, int index, std::vector<std::string> questions, long long citing_row) {
    std::lock_guard guard(mu_);
    cursor_ = cursor_at(round, index, citing_row >= 0);
    if (citing_row >= 0) cursor_.set("parent_sequence", citing_row);
    questions_ = std::move(questions);
}

std::unique_ptr<SearchHistory::Turn> SearchHistory::turn(int round, int index, const Value& query, std::function<long long(const SearchProvider&)> cite) {
    auto cursor = cursor_at(round, index, static_cast<bool>(cite));
    return std::unique_ptr<Turn>(new Turn(*this, std::move(cursor), query, std::move(cite)));
}

std::optional<std::vector<SearchHit>> SearchHistory::Turn::before(const SearchProvider& provider, int place, const SearchAsk& ask) {
    auto cursor = cursor_;
    cursor.set("provider_index", place);
    long long citing = -1;
    if (cite_) {
        citing = cite_(provider);
        cursor.set("parent_sequence", citing);
        const std::lock_guard guard(mu_);
        cited_[provider.identity] = citing;
    }
    Value kept;
    auto hits = of_.before(provider, cursor, query_, ask, &kept);
    if (hits) {
        const std::lock_guard guard(mu_);
        answers_.push_back({std::move(kept), citing});
    }
    return hits;
}

void SearchHistory::Turn::after(const SearchProvider& provider, const SearchAsk& ask, const SearchAnswer& answer) {
    auto made = of_.after(provider, query_, ask, answer);
    if (made.is_null()) return;
    if (!of_.keeps_) {
        const std::lock_guard guard(of_.mu_);
        of_.observed_.push_back(made);
    }
    const std::lock_guard guard(mu_);
    const auto cited = cited_.find(provider.identity);
    answers_.push_back({std::move(made), cited == cited_.end() ? -1 : cited->second});
}

Value SearchHistory::query_of(const SearchAsk& ask) const {
    auto query = Value::object();
    query.set("text", ask.text);
    query.set("question_ids", ai::strings(questions_));
    static const Regex language(R"(\A[a-z]{2,3}(?:-[A-Za-z0-9]{2,8})*\Z)");
    if (language.search(ask.language)) query.set("language", ask.language);
    return query;
}

std::optional<std::vector<SearchHit>> SearchHistory::before(const SearchProvider& provider, int place, const SearchAsk& ask) {
    Value cursor, query;
    {
        std::lock_guard guard(mu_);
        cursor = cursor_;
        query = query_of(ask);
    }
    cursor.set("provider_index", place);
    return before(provider, cursor, query, ask, nullptr);
}

void SearchHistory::after(const SearchProvider& provider, const SearchAsk& ask, const SearchAnswer& answer) {
    Value query;
    {
        std::lock_guard guard(mu_);
        query = query_of(ask);
    }
    after(provider, query, ask, answer);
}

std::optional<std::vector<SearchHit>> SearchHistory::before(const SearchProvider& provider, const Value& place, const Value& query, const SearchAsk& ask, Value* kept) {
    std::lock_guard guard(mu_);
    if (!keeps_) return std::nullopt;
    const auto [name, revision] = named(provider);
    const auto cursor = record::read("QueryCursor", place);
    auto request = Value::object();
    request.set("query", query);
    request.set("limit", ask.results);
    request.set("max_bytes", ask.max_bytes);
    request.set("timeout_seconds", ask.timeout_seconds);
    request = record::read("SearchRequest", request);
    check_allowance(config_, request);

    const auto rows = log_.rows();
    const auto same = [&](const Value& held) {
        if (held.str("provider") != name || held.str("provider_revision") != revision || !(*held.find("cursor") == cursor)) return false;
        const auto asked = request_of(held);  // the time that was left is not part of the question
        return *asked.find("query") == *request.find("query") && *asked.find("limit") == *request.find("limit");
    };
    for (const auto* row : rows) {
        const auto* ack = row->find("query_ack");
        if (!ack || !given(*ack, "result_json") || read_.contains(row->integer("sequence"))) continue;
        const auto& reservation = *rows[static_cast<size_t>(ack->integer("reservation_sequence"))]->find("query_reservation");
        if (reservation.str("channel") != "discovery" || !same(reservation)) continue;
        read_.insert(row->integer("sequence"));
        if (kept) *kept = observation_of(rows, *row);
        return hits_of(record::parse("SearchResponse", record::unpack(ack->str("result_json"))), provider.identity);
    }
    const auto corpus = provider.engine ? provider.engine->binding(ask.text) : Value();
    if (open_ >= 0)
        if (const auto held = reserved(); same(held) && record::same(held.find("corpus"), corpus.is_null() ? nullptr : &corpus)) return std::nullopt;  // asked once more under its first number
    const auto bytes = record::text(request);
    reserve(fields({{"cursor", cursor}, {"channel", "discovery"}, {"provider", name}, {"provider_revision", revision}, {"request_json", record::pack(bytes)}, {"corpus", corpus}}));
    if (spend) ++spend->search_calls, ++spend->fetches;
    return std::nullopt;
}

Value SearchHistory::reserved() const {
    std::lock_guard guard(mu_);
    return open_ < 0 ? Value() : *log_.rows()[static_cast<size_t>(open_)]->find("query_reservation");
}

void SearchHistory::reserve(Value reservation) {
    if (const auto held = reserved(); !held.is_null()) {
        // Another question comes first now: the open one is closed, so that it is not taken for unanswered later.
        const bool discovery = held.str("channel") == "discovery";
        auto row = discovery ? ledger_row("fetch", "search_unavailable") : ledger_row("query_ack", "retained_query_ended");
        if (discovery) {
            row.set("route", "search:" + held.str("provider") + "@" + held.str("provider_revision"));
            row.set("query", request_of(held).find("query")->str("text"));
            row.set("refusal", "search_unavailable");
        }
        row.set("query_ack", ack_of(open_, "cancelled", ""));
        log_.append(std::move(row));
        open_ = -1;
    }
    const auto rows = log_.rows();
    reservation.set("schema", "ghimera.query-reservation/1");
    reservation.set("operation_id", operation_id());
    reservation.set("request_sha256", sha256_hex(record::unpack(reservation.str("request_json"))));
    if (reservation.str("channel") == "discovery") {
        reservation.set("search_reservation", searches_before(rows) + 1);
        reservation.set("fetch_reservation", count_fetches(config_, rows) + 1);
    } else reservation.set("retained_reservation", 1 + std::count_if(rows.begin(), rows.end(), of_store));
    reservation = record::read("QueryReservation", reservation);
    if (reserving) reserving(reservation);
    auto row = ledger_row("query_intent", "query_reserved");
    row.set("query_reservation", std::move(reservation));
    open_ = log_.append(std::move(row));
}

class SearchHistory::StoreTurn : public corpus::QuestionLog {
public:
    StoreTurn(SearchHistory& of, Value cursor) : of_(of), cursor_(record::read("QueryCursor", cursor)) {}
    Turn before(const corpus::RetainedReader& reader, const std::string& question) override {
        std::lock_guard guard(of_.mu_);
        const auto rows = of_.log_.rows();
        const auto& policy = reader.policy();
        const auto request = record::pack(question);
        const auto same = [&](const Value& held) { return held.str("channel") == "retained" && *held.find("cursor") == cursor_ && held.str("request_json") == request; };
        for (const auto* row : rows) {
            const auto* ack = row->find("query_ack");
            if (!ack || !given(*ack, "result_json") || of_.read_.contains(row->integer("sequence")) || !same(*rows[static_cast<size_t>(ack->integer("reservation_sequence"))]->find("query_reservation"))) continue;
            of_.read_.insert(row->integer("sequence"));
            return {json::parse(record::unpack(ack->str("result_json"))), {}, {}};
        }
        const auto corpus = record::read("QueryCorpusBinding", reader.binding(question));
        if (const auto held = of_.reserved(); held.is_null() || !same(held) || !(*held.find("corpus") == corpus)) {
            const auto prefix = static_cast<long long>(py_len(policy.query_encoder.text_prefix));
            auto made = fields({{"cursor", cursor_}, {"channel", "retained"}, {"provider", "retained-corpus"}, {"provider_revision", policy.config_sha256}, {"request_json", request},
                                {"input_chars", prefix + static_cast<long long>(py_len(question))}, {"corpus", corpus}});
            if (reader.reranks()) made.set("rerank_operation_key", "retained:" + std::to_string(rows.size()));
            of_.reserve(std::move(made));
        }
        Turn turn{{}, of_.reserved(), {}};
        if (!reader.reranks()) return turn;
        turn.reranking = corpus::RerankDecision{"retained", turn.reserved.str("rerank_operation_key"), {}};
        for (const auto* row : rows)  // scored before the run was cut off: read again
            if (const auto* held = row->find("rerank_reservation"); held && held->str("channel") == "retained" && held->str("operation_key") == turn.reranking->operation) turn.reranking->original = row->integer("sequence");
        return turn;
    }
    void after(const Value& bundle) override {
        std::lock_guard guard(of_.mu_);
        auto row = ledger_row("query_ack", "retained_query_ended");
        row.set("query_ack", ack_of(of_.open_, bundle.is_null() ? "refused" : "returned", bundle.is_null() ? "" : corpus::record_json(bundle)));
        of_.read_.insert(of_.log_.append(std::move(row)));
        of_.open_ = -1;
    }

private:
    SearchHistory& of_;
    Value cursor_;
};

std::unique_ptr<corpus::QuestionLog> SearchHistory::store_turn(bool planned, int round, int index) {
    if (!keeps_) return nullptr;
    return std::make_unique<StoreTurn>(*this, fields({{"stage", planned ? "planned_retained" : "initial_retained"}, {"round_number", round}, {"query_index", index}}));
}

Value SearchHistory::after(const SearchProvider& provider, const Value& query, const SearchAsk& ask, const SearchAnswer& answer) {
    std::lock_guard guard(mu_);
    if (!answer.sent && !keeps_) return {};
    const auto [name, revision] = named(provider);
    auto row = ledger_row("fetch", "search_unavailable");
    row.set("route", "search:" + name + "@" + revision);
    row.set("query", ask.text);
    row.set("latency_seconds", answer.seconds);
    row.set("bytes_read", static_cast<long long>(answer.body.size()));
    Value response;
    std::string result;
    if (answer.refused.empty()) {
        auto hits = Value::array();
        for (const auto& hit : answer.hits) {
            if (static_cast<int>(hits.size()) == ask.results) break;
            auto one = Value::object();
            one.set("url", hit.url);
            one.set("title", hit.title);
            one.set("snippet", hit.snippet);
            // What the store says about its entry stands in the kept answer itself.
            if (hit.index.is_object() && hit.index.str("schema") == compat::index::observation) one.set("index_evidence", hit.index);
            hits.push(std::move(one));
        }
        response = Value::object();
        response.set("raw", record::pack(answer.body));
        response.set("hits", std::move(hits));
        response = record::read("SearchResponse", response);
        result = record::text(response);
        row.set("search_response_sha256", sha256_hex(record::canonical(response)));
        row.set("reason", "grounded_search:" + sha256_hex(answer.body));
    } else {
        row.set("refusal", "search_unavailable");
        row.set("detail", py_prefix(collapse(utf8_sanitize(answer.refused)), 400));
    }
    if (keeps_) {
        row.set("query_ack", ack_of(open_, !result.empty() ? "returned" : answer.cancelled ? "cancelled" : "refused", result));
    }
    if (spend) {
        if (!keeps_) ++spend->search_calls, ++spend->fetches;
        spend->bytes_read += static_cast<long long>(answer.body.size());
    }
    const auto place = log_.append(std::move(row));
    read_.insert(place);
    open_ = -1;
    if (response.is_null()) return {};
    auto made = Value::object();
    made.set("schema", "chimera.search-observation/1");
    made.set("sequence", place);
    made.set("provider", name);
    made.set("provider_revision", revision);
    made.set("query", query);
    made.set("response", std::move(response));
    return record::read("SearchObservation", made);
}

std::vector<Value> SearchHistory::observations() const {
    std::lock_guard guard(mu_);
    if (!keeps_) {
        auto out = observed_;
        std::sort(out.begin(), out.end(), [](const auto& a, const auto& b) { return a.integer("sequence") < b.integer("sequence"); });
        return out;
    }
    std::vector<Value> out;
    const auto rows = log_.rows();
    for (const auto* row : rows) {
        const auto* ack = row->find("query_ack");
        if (!ack || !given(*ack, "result_json")) continue;
        if (rows[static_cast<size_t>(ack->integer("reservation_sequence"))]->find("query_reservation")->str("channel") == "discovery") out.push_back(observation_of(rows, *row));
    }
    return out;
}

std::map<std::string, long long> SearchHistory::calls() const {
    std::map<std::string, long long> out;
    const auto rows = log_.rows();
    for (const auto* row : rows) {
        if (searches(*row)) ++out[row->str("route").substr(7)];
        // Reserved, and no answer yet: it may have reached the engine.
        if (const auto* query = row->find("query_reservation"); query && row->integer("sequence") == open_ && !of_store(row))
            ++out[query->str("provider") + "@" + query->str("provider_revision")];
    }
    return out;
}

}  // namespace ghn
