#include "rerank_run.hpp"

#include <algorithm>

#include "util.hpp"

namespace ghn::corpus {
namespace {

using json::Value;

const Value* part(const Value& row, const char* key) {
    const auto* value = row.is_object() ? row.find(key) : nullptr;
    return value && !value->is_null() ? value : nullptr;
}

const Value& need(const Value& record, const char* key) {
    const auto* value = part(record, key);
    if (!value) throw CorpusError(std::string("the run's log lacks ") + key + " in a re-ranking's row");
    return *value;
}

std::string wire_of(const Value& reservation) { return port_input({reservation}); }
std::string work_of(const std::string& channel, const std::string& operation) { return channel + " " + operation; }

Value model_of(const RerankPolicy& policy) {
    return object({{"model_id", policy.model_id}, {"revision", policy.revision}, {"location", "self_hosted"}});
}

// The answer an ack row holds, checked against its own digest.
std::string answer_of(const Value& ack) {
    const auto body = from_base64(need(ack, "stored_output").str("body_base64"));
    if (ack.str("output_scope") != "port_output" || sha256_hex(body) != ack.str("output_sha256") || static_cast<long long>(body.size()) != ack.integer("output_bytes", -1))
        throw CorpusError("an answer in the run's log has changed");
    return body;
}

const Value* answered(const ai::StepRows& rows, long long sequence) {
    for (const auto* row : rows)
        if (const auto* ack = part(*row, "model_ack"); ack && ack->integer("intent_sequence", -1) == sequence) return row;
    return nullptr;
}

bool returned(const ai::StepRows& rows, long long sequence) {
    const auto* row = answered(rows, sequence);
    return row && row->find("model_ack")->str("outcome") == "returned";
}

}  // namespace

RerankRequest read_rerank_request(const Value& record) {
    std::vector<RerankCandidate> candidates;
    for (const auto& c : need(record, "candidates").as_array())
        candidates.push_back({c.integer("passage_id"), c.str("document_id"), c.str("passage_sha256"), c.str("text"), c.str("language"), need(c, "cosine").as_number()});
    auto request = rerank_request(read_rerank_policy(need(record, "policy"), "reranking"), record.str("corpus_id"), record.str("config_sha256"),
                                  record.integer("generation"), record.str("query"), std::move(candidates));
    if (request.sha256 != record_digest(record)) throw CorpusError("a re-ranking in the run's log has changed");
    return request;
}

ResearchReranking read_research_reranking(const Value& raw, const std::string& where) {
    Fields m(raw, where);
    ResearchReranking p;
    m.one_of("schema", {"ghimera.research-reranking/1"});
    p.max_pairs = m.count("max_pairs");
    p.max_input_chars = m.count("max_input_chars");
    m.one_of("uncertain_policy", {"hold"});
    m.one_of("replay_policy", {"explicit_original_ack"});
    m.finish();
    p.record = m.out();
    return p;
}

RunReranking::RunReranking(ResearchReranking policy, std::vector<ReaderBinding> readers, ModelLog& models, ai::StepLog& log)
    : policy_(std::move(policy)), readers_(std::move(readers)), models_(models), log_(log) { use(); }

void RunReranking::admitted(const std::string& channel, const std::string& corpus_id, const std::string& config_sha256, const Value& query_encoder, const Value& retrieval) const {
    if (channel != "discovery" && channel != "retained") throw CorpusError("re-ranking belongs to a search or to kept pages");
    if (std::none_of(readers_.begin(), readers_.end(), [&](const auto& r) {
            return r.corpus_id == corpus_id && r.config_sha256 == config_sha256 && r.query_encoder == query_encoder && r.retrieval == retrieval;
        })) throw CorpusError("this run is not set up to read that store in that way");
}

RunReranking::Use RunReranking::use() const {
    const std::lock_guard lock(mu_);
    Use total;
    const auto rows = log_.rows();
    std::set<std::pair<std::string, std::string>> done;
    for (size_t i = 0; i < rows.size(); ++i) {
        const auto* held = part(*rows[i], "rerank_reservation");
        if (!held) continue;
        const auto& corpus = need(*held, "corpus");
        const auto request = read_rerank_request(need(*held, "request"));
        const auto config = read_corpus_config(corpus);
        const auto& retrieval = need(*held, "retrieval");
        const auto& intent = need(*rows[i], "model_intent");
        const auto wire = wire_of(*held);
        admitted(held->str("channel"), request.record.str("corpus_id"), config.identity(), config.query_encoder.record, need(retrieval, "policy"));
        const auto& ranked = need(retrieval, "ranking").as_array();
        bool same = config.recovery && config.reranking && *config.reranking == request.policy && config.identity() == request.record.str("config_sha256") &&
                    ranked.size() == request.candidates.size() && rows[i]->integer("sequence", -1) == static_cast<long long>(i) &&
                    intent.str("phase") == "reranking" && intent.str("input_scope") == "port_input" && intent.str("input_sha256") == sha256_hex(wire) &&
                    intent.integer("input_bytes") == static_cast<long long>(wire.size()) && need(*rows[i], "model") == model_of(request.policy);
        for (size_t k = 0; same && k < ranked.size(); ++k) same = ranked[k].integer("passage_id") == request.candidates[k].passage;
        if (!same) throw CorpusError("a re-ranking in the run's log has changed");
        if (!done.emplace(held->str("channel"), held->str("operation_key")).second) throw CorpusError("one piece of work was re-ranked twice in the run's log");
        ++total.calls;
        total.pairs += static_cast<long long>(request.candidates.size());
        total.chars += request.input_chars;
        if (returned(rows, static_cast<long long>(i))) check_scores(json::parse(answer_of(*answered(rows, static_cast<long long>(i))->find("model_ack"))), request);
    }
    return total;
}

std::vector<long long> RunReranking::unanswered() const {
    const std::lock_guard lock(mu_);
    std::vector<long long> out;
    const auto rows = log_.rows();
    for (size_t i = 0; i < rows.size(); ++i)
        if (const auto* held = part(*rows[i], "rerank_reservation"); held && !returned(rows, static_cast<long long>(i)) && !active_.count(work_of(held->str("channel"), held->str("operation_key"))))
            out.push_back(static_cast<long long>(i));
    return out;
}

void RunReranking::check(const RerankRequest& request, const Value& scores, const Value& evidence, const std::string& channel) const {
    const std::lock_guard lock(mu_);
    use();
    const auto rows = log_.rows();
    const auto row = [&](const char* key) -> const Value& {
        const auto at = evidence.is_object() ? evidence.integer(key, -1) : -1;
        if (at < 0 || at >= static_cast<long long>(rows.size())) throw CorpusError("a re-ranked answer lacks its rows in the run's log");
        return *rows[static_cast<size_t>(at)];
    };
    const auto& held = need(row("intent_sequence"), "rerank_reservation");
    const auto& ack = need(row("ack_sequence"), "model_ack");
    const auto matches = [&](const Value& one) {
        return one.integer("intent_sequence", -1) == evidence.integer("intent_sequence") && one.str("output_sha256") == evidence.str("output_sha256") &&
               one.integer("output_bytes") == evidence.integer("output_bytes");
    };
    bool same = held.str("channel") == channel && need(held, "request") == request.record && record_digest(held) == evidence.str("reservation_sha256") &&
                ack.str("outcome") == "returned" && matches(ack) && answer_of(ack) == record_json(scores);
    if (same && part(evidence, "replay_sequence")) {
        const auto& replay = need(row("replay_sequence"), "model_replay");
        same = matches(replay) && replay.integer("ack_sequence") == evidence.integer("ack_sequence");
    }
    if (!same) throw CorpusError("a re-ranked answer is not the one in the run's log");
    check_scores(scores, request);
}

class RunReranking::Invoker : public RerankInvoker {
public:
    Invoker(RunReranking& run, RerankDecision decision) : run_(run), decision_(std::move(decision)) {}
    bool replaying() const override { return decision_.original.has_value(); }

    void admit(const CorpusConfig& corpus, const std::string& corpus_id, const std::string& query, const HybridPolicy& retrieval, std::optional<long long> generation) override {
        const std::lock_guard lock(run_.mu_);
        if (!corpus.reranking || !corpus.recovery) throw CorpusError("re-ranking inside a run needs a store with reranking and encoding_recovery");
        run_.admitted(decision_.channel, corpus_id, corpus.identity(), corpus.query_encoder.record, retrieval.record);
        run_.use();
        const auto rows = run_.log_.rows();
        long long mine = -1;
        for (size_t i = 0; i < rows.size(); ++i)
            if (const auto* held = part(*rows[i], "rerank_reservation"); held && held->str("channel") == decision_.channel && held->str("operation_key") == decision_.operation)
                mine = static_cast<long long>(i);
        if (!decision_.original) {
            if (mine >= 0) throw CorpusError("this work was re-ranked before (row " + std::to_string(mine) + " of the run's log): name that row to read its answer again");
            if (const auto lost = run_.unanswered(); !lost.empty())
                throw CorpusError("an earlier re-ranking (row " + std::to_string(lost.front()) + " of the run's log) has no known outcome, so this run re-ranks nothing more");
            return;
        }
        const auto* held = mine >= 0 ? part(*rows[static_cast<size_t>(mine)], "rerank_reservation") : nullptr;
        if (mine != *decision_.original || !held || !returned(rows, mine) || !(need(*held, "corpus") == corpus.record) ||
            need(*held, "request").str("corpus_id") != corpus_id || need(*held, "request").str("query") != query ||
            (generation && need(*held, "request").integer("generation") != *generation))
            throw CorpusError("only the answer to the same question over the same store can be read again");
    }

    Scored score(const RerankRequest& request, PassageReranker& reranker, const CorpusConfig& corpus, const Value& retrieval) override {
        std::unique_lock lock(run_.mu_);
        if (used_ || !(reranker.policy() == request.policy)) throw CorpusError("one decision to re-rank is used once, with the declared model");
        const auto policy = read_hybrid(need(retrieval, "policy"), "retrieval");
        admit(corpus, request.record.str("corpus_id"), request.query, policy, request.record.integer("generation"));
        used_ = true;
        const auto reservation = object({{"schema", "ghimera.rerank-reservation/1"}, {"channel", decision_.channel}, {"operation_key", decision_.operation},
                                         {"corpus", corpus.record}, {"retrieval", retrieval}, {"request", request.record}});
        const ModelCall call{"reranking", model_of(request.policy), wire_of(reservation), false, "", reservation};
        Value scores;
        ModelAnswer answer;
        if (decision_.original) {
            if (!(need(*run_.log_.rows()[static_cast<size_t>(*decision_.original)], "rerank_reservation") == reservation)) throw CorpusError("only the answer to the same request can be read again");
            answer = run_.models_.replay(*decision_.original, call);
            scores = json::parse(answer.body);
            check_scores(scores, request);
        } else {
            if (static_cast<long long>(request.candidates.size()) > run_.policy_.max_pairs) throw CorpusError("more passages in one re-ranking than research.reranking.max_pairs");
            if (request.input_chars > run_.policy_.max_input_chars) throw CorpusError("more text in one re-ranking than research.reranking.max_input_chars");
            const auto work = work_of(decision_.channel, decision_.operation);
            run_.active_.insert(work);
            lock.unlock();
            const auto done = [&] {
                lock.lock();
                run_.active_.erase(work);
            };
            try {
                answer = run_.models_.call(call, [&] {
                    scores = reranker.score(request);
                    check_scores(scores, request);
                    if (!(reranker.policy() == request.policy)) throw CorpusError("the reranker changed while it worked");
                    return ModelAnswer{record_json(scores), 0, ""};
                });
            } catch (...) {
                done();
                throw;
            }
            done();
        }
        auto evidence = object({{"schema", "ghimera.rerank-run/1"}, {"reservation_sha256", record_digest(reservation)}, {"intent_sequence", answer.intent},
                                {"ack_sequence", answer.ack}, {"output_sha256", sha256_hex(answer.body)}, {"output_bytes", answer.body.size()}});
        if (answer.replay >= 0) evidence.set("replay_sequence", answer.replay);
        run_.check(request, scores, evidence, decision_.channel);
        return {std::move(scores), std::move(evidence)};
    }

private:
    RunReranking& run_;
    RerankDecision decision_;
    bool used_ = false;
};

std::unique_ptr<RerankInvoker> RunReranking::decide(RerankDecision decision) {
    if (py_strip(decision.operation).empty()) throw CorpusError("a re-ranking inside a run names the work it belongs to");
    return std::make_unique<Invoker>(*this, std::move(decision));
}

}  // namespace ghn::corpus
