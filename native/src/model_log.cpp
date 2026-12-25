#include "model_log.hpp"

#include <algorithm>
#include <map>
#include <set>

#include "record_shapes.hpp"
#include "util.hpp"
#include "worker.hpp"

namespace ghn {

using json::Value;
using record::given;

namespace {

void must(bool holds, const char* why) {
    if (!holds) throw JournalError(why);
}

std::string row_digest(const Value& row) { return sha256_hex(record::canonical(row)); }

const Value* reconciliation_policy(const Value& config) {
    const auto* recovery = config.find("research_recovery");
    const auto* policy = recovery && recovery->is_object() ? recovery->find("model_reconciliation") : nullptr;
    return policy && policy->is_object() ? policy : nullptr;
}

void check_ack(const Value& ack) {
    const auto outcome = ack.str("outcome");
    const bool output = given(ack, "output_sha256");
    must(given(ack, "output_scope") == output && given(ack, "output_bytes") == output, "a model answer's scope, digest and size stand together");
    must(outcome != "returned" || output, "a returned model answer needs its digest");
    if (const auto* refused = ack.find("refused_call"))
        must(outcome == "refused" && ack.str("output_scope") == "wire_response" && given(*refused, "status") && given(*refused, "completion") &&
                 refused->str("outcome") == "refused" && record::same(ack.find("output_sha256"), refused->find("response_sha256")) &&
                 record::same(ack.find("output_bytes"), refused->find("response_bytes")),
             "a known refusal needs its complete answer's record");
    if (const auto* stored = ack.find("stored_output")) {
        const auto body = record::unpack_standard(stored->str("body_base64"));
        must(outcome == "returned" && static_cast<int64_t>(body.size()) == ack.integer("output_bytes") && sha256_hex(body) == ack.str("output_sha256") &&
                 (ack.str("output_scope") == "wire_response") == given(*stored, "wire"),
             "a kept model answer is not the one that was observed");
    }
}

bool uncertain(const Value* ack) {
    // That a call ended here does not mean that the server never got it, or never charged for it.
    return !ack || (ack->str("outcome") != "returned" && !given(*ack, "refused_call"));
}

struct Calls {
    std::map<long long, const Value*> intents;  // by place: the row
    std::map<long long, const Value*> acks;     // by the intent's place: the row
};

Calls calls_of(const Rows& rows) {
    Calls calls;
    for (const auto* row : rows) {
        const auto place = row->integer("sequence");
        if (const auto* intent = row->find("model_intent")) {
            calls.intents.emplace(place, row);
            must(intent->integer("judge_reservation") == static_cast<int64_t>(calls.intents.size()), "model calls are not numbered in order");
        }
        if (const auto* ack = row->find("model_ack")) {
            check_ack(*ack);
            const auto original = calls.intents.find(ack->integer("intent_sequence"));
            must(original != calls.intents.end() && !calls.acks.contains(original->first) && record::same(original->second->find("model"), row->find("model")) &&
                     record::same(original->second->find("url"), row->find("url")),
                 "a model answer does not match one call");
            const bool wire = original->second->find("model_intent")->str("input_scope") == "wire_request";
            must(ack->str("outcome") != "returned" || (ack->str("output_scope") == "wire_response") == wire, "a model answer has another scope than its call");
            calls.acks.emplace(original->first, row);
        }
        if (const auto* replay = row->find("model_replay")) {
            const auto original = calls.intents.find(replay->integer("intent_sequence"));
            const auto answered = calls.acks.find(replay->integer("intent_sequence"));
            must(original != calls.intents.end() && answered != calls.acks.end(), "a reused model answer has no original");
            const auto& ack = *answered->second->find("model_ack");
            must(answered->second->integer("sequence") == replay->integer("ack_sequence") && ack.str("outcome") == "returned" && given(ack, "stored_output") &&
                     record::same(row->find("model"), original->second->find("model")) && record::same(row->find("url"), original->second->find("url")) &&
                     *replay->find("output_scope") == *ack.find("output_scope") && *replay->find("output_sha256") == *ack.find("output_sha256") &&
                     *replay->find("output_bytes") == *ack.find("output_bytes"),
                 "a reused model answer is not its original");
        }
    }
    return calls;
}

Value authorization_of(const Value& row) {
    const auto& decision = *row.find("model_decision");
    const auto& observed = *decision.find("observed");
    auto out = Value::object();
    out.set("schema", "ghimera.model-attempt/1");
    out.set("run_id", observed.str("run_id"));
    out.set("decision_sha256", record::digest(decision));
    out.set("snapshot_sha256", observed.str("snapshot_sha256"));
    out.set("original_intent_sequence", observed.integer("original_intent_sequence"));
    out.set("attempt_intent_sequence", row.integer("sequence"));
    out.set("judge_reservation", row.find("model_intent")->integer("judge_reservation"));
    return record::read("ModelAttemptAuthorization", out);
}

struct Decisions {
    std::vector<Value> granted;
    std::set<long long> given_up, used;
};

Decisions decisions_of(const Rows& rows) {
    Decisions found;
    std::set<std::string> operations;
    std::vector<std::string> chain;  // the log's digest after each row, once a decision asks for it
    for (const auto* row : rows) {
        const auto place = row->integer("sequence");
        if (const auto* decision = row->find("model_decision")) {
            const auto& observed = *decision->find("observed");
            const auto original = observed.integer("original_intent_sequence");
            must(!py_strip(decision->str("caller")).empty() && !py_strip(decision->str("reason")).empty(), "a decision needs who made it and why");
            must(record::digest(observed) == decision->str("observed_sha256"), "a decision is not about what was observed");
            must(original < place, "a decision refers to a later call");
            const Rows before(rows.begin(), rows.begin() + place);
            const auto calls = calls_of(before);
            if (chain.empty()) chain.push_back(observed.str("header_sha256"));
            must(chain.front() == observed.str("header_sha256"), "decisions name different runs");
            while (static_cast<long long>(chain.size()) <= place) chain.push_back(entry_digest(chain.back(), *rows[chain.size() - 1]));
            const auto called = calls.intents.find(original);
            must(called != calls.intents.end(), "a decision is about no model call");
            const auto& first = *called->second;
            const auto answered = calls.acks.find(original);
            const auto* ack = answered == calls.acks.end() ? nullptr : answered->second;
            const auto phase = observed.find("intent")->str("phase");
            auto expected = *observed.find("intent");
            expected.set("judge_reservation", observed.integer("judge_calls") + 1);
            must(!operations.contains(decision->str("operation_id")) && !found.given_up.contains(original) && !given(first, "model_decision") &&
                     (phase == "plan" || phase == "assessment" || phase == "answer" || phase == "review") &&
                     observed.find("intent")->str("input_scope") == "port_input" && !given(first, "url") && *first.find("model_intent") == *observed.find("intent") &&
                     row_digest(first) == observed.str("intent_row_sha256") && uncertain(ack ? ack->find("model_ack") : nullptr) &&
                     observed.integer("ledger_rows") == place && observed.str("last_entry_sha256") == chain[static_cast<size_t>(place)] &&
                     observed.integer("judge_calls") == static_cast<int64_t>(calls.intents.size()) &&
                     (ack ? observed.str("acknowledgement_row_sha256") == row_digest(*ack) : !given(observed, "acknowledgement_row_sha256")) &&
                     *row->find("model_intent") == expected && *row->find("model") == *first.find("model") && !given(*row, "url"),
                 "a decision does not fit the call and the log it names");
            found.granted.push_back(authorization_of(*row));
            operations.insert(decision->str("operation_id"));
            found.given_up.insert(original);
        }
        if (const auto* attempt = row->find("model_attempt")) {
            const auto& receipt = *attempt->find("authorization");
            const auto target = receipt.integer("attempt_intent_sequence");
            must(std::find(found.granted.begin(), found.granted.end(), receipt) != found.granted.end() && target < place && found.used.insert(target).second,
                 "a new attempt has no unused permission");
            must(record::same(row->find("model"), rows[static_cast<size_t>(target)]->find("model")) &&
                     record::same(row->find("url"), rows[static_cast<size_t>(target)]->find("url")), "a new attempt names another model");
        }
        if (const auto* ack = row->find("model_ack")) {
            const auto target = ack->integer("intent_sequence");
            must(!found.given_up.contains(target), "a call that was given up got an answer");
            must(!given(*rows[static_cast<size_t>(target)], "model_decision") || found.used.contains(target), "a new attempt was answered before it was made");
        }
    }
    return found;
}

std::vector<long long> unknown_of(const Rows& rows, const Decisions& decided) {
    std::vector<long long> unknown;
    const auto calls = calls_of(rows);
    for (const auto& [place, _] : calls.intents) {
        const auto ack = calls.acks.find(place);
        if (uncertain(ack == calls.acks.end() ? nullptr : ack->second->find("model_ack")) && !decided.given_up.contains(place)) unknown.push_back(place);
    }
    return unknown;
}

Value intent_of(const ModelCall& call, long long reservation) {
    auto intent = Value::object();
    intent.set("schema", "ghimera.model-intent/1");
    intent.set("phase", call.phase);
    intent.set("input_scope", call.wire ? "wire_request" : "port_input");
    intent.set("input_sha256", sha256_hex(call.request));
    intent.set("input_bytes", static_cast<long long>(call.request.size()));
    intent.set("judge_reservation", reservation);
    return intent;
}

Value call_row(const char* event, const char* reason, const ModelCall& call) {
    auto row = ledger_row(event, reason);
    row.set("model", call.model);
    if (!call.url.empty()) row.set("url", call.url);
    return row;
}

long long intents(const Rows& rows) {
    return std::count_if(rows.begin(), rows.end(), [](const auto* row) { return row->has("model_intent"); });
}

bool asks_the_same(const Value& row, const ModelCall& call) {
    const auto& intent = *row.find("model_intent");
    return intent == intent_of(call, intent.integer("judge_reservation")) && *row.find("model") == call.model && row.str("url") == call.url;
}

std::string held_detail(const std::vector<long long>& held) {
    std::string places;
    for (const auto place : held) places += (places.empty() ? "" : ", ") + std::to_string(place);
    return "it is unknown whether the model calls at rows " + places + " of the run log were answered; a person decides (ghimera-native model-calls)";
}

}  // namespace

ModelHeld::ModelHeld(std::vector<long long> held) : AiError("model_unavailable", held_detail(held)), calls(std::move(held)) {}

void check_model_rows(const Value& config, const Rows& rows, const Value& header) {
    const auto calls = calls_of(rows);
    const auto* policy = config.find("model_work");
    if (!policy || !policy->is_object()) must(calls.intents.empty(), "the log holds model calls, and the recipe has no [model_work]");
    else {
        const auto* results = policy->find("results");
        for (const auto& [_, row] : calls.acks) {
            const auto& ack = *row->find("model_ack");
            const bool stored = given(ack, "stored_output");
            must(stored == (given(*policy, "results") && ack.str("outcome") == "returned"), "kept model answers do not fit [model_work.results]");
            must(!stored || ack.integer("output_bytes") <= results->integer("max_result_bytes"), "a kept model answer is over max_result_bytes");
        }
    }
    const auto decided = decisions_of(rows);
    if (decided.granted.empty()) return;
    const auto* limits = reconciliation_policy(config);
    must(limits && static_cast<int64_t>(decided.granted.size()) <= limits->integer("max_decisions_per_run"), "the recipe does not allow these decisions");
    for (const auto* row : rows)
        if (const auto* decision = row->find("model_decision")) {
            must(static_cast<int64_t>(record::text(*decision).size()) <= limits->integer("max_decision_bytes"), "a decision is over max_decision_bytes");
            const auto& observed = *decision->find("observed");
            must(observed.str("run_id") == header.str("run_id") && observed.str("header_sha256") == sha256_hex(record::canonical(header)), "a decision is about another run");
        }
}

std::vector<long long> unknown_calls(const Rows& rows) { return unknown_of(rows, decisions_of(rows)); }
std::vector<Value> granted_attempts(const Rows& rows) { return decisions_of(rows).granted; }

std::string port_input(const json::Array& records, const Value& values) {
    auto out = Value::object();
    out.set("records", records);
    out.set("values", values);
    return record::canonical(out);
}

ModelLog::ModelLog(ai::StepLog& log, const Value& config, long long since) : log_(log) {
    if (!given(config, "model_work")) throw std::invalid_argument("logging model calls needs [model_work] in the run's recipe");
    const auto policy = record::read("ModelWorkConfig", *config.find("model_work"));
    if (const auto* results = policy.find("results")) results_ = *results;
    const auto rows = log.rows();
    const auto decided = decisions_of(rows);
    std::set<long long> open;
    for (const auto& receipt : decided.granted)
        if (const auto place = receipt.integer("attempt_intent_sequence"); !decided.used.contains(place)) {
            granted_.push_back(receipt);
            open.insert(place);
        }
    for (const auto place : unknown_of(rows, decided))
        if (!open.contains(place)) held_.push_back(place);
    for (const auto& [place, row] : calls_of(rows).acks)
        if (place >= since && given(*row->find("model_ack"), "stored_output")) kept_.push_back(place);
}

ModelAnswer ModelLog::call(const ModelCall& call, const std::function<ModelAnswer()>& send_it) {
    if (call.model.str("location") == "external") throw AiError("model_unavailable", "a run with [model_work] uses self-hosted models only");
    long long kept = -1, attempt = -1;
    {
        std::lock_guard guard(mu_);
        const auto rows = log_.rows();
        const auto same = std::find_if(kept_.begin(), kept_.end(), [&](long long place) { return asks_the_same(*rows[static_cast<size_t>(place)], call); });
        if (same != kept_.end()) {
            kept = *same;
            kept_.erase(same);
        } else {
            if (!held_.empty()) throw ModelHeld(held_);
            const auto allowed = std::find_if(granted_.begin(), granted_.end(), [&](const Value& receipt) {
                return asks_the_same(*rows[static_cast<size_t>(receipt.integer("attempt_intent_sequence"))], call);
            });
            if (allowed != granted_.end()) {
                auto row = call_row("model_attempt", "model_attempt_consumed", call);
                auto use = Value::object();
                use.set("schema", "ghimera.model-attempt-consumption/1");
                use.set("authorization", *allowed);
                row.set("model_attempt", std::move(use));
                log_.append(std::move(row));
                attempt = allowed->integer("attempt_intent_sequence");
                granted_.erase(allowed);
            } else {
                auto row = call_row("model_intent", "model_invocation_reserved", call);
                row.set("model_intent", intent_of(call, intents(rows) + 1));
                if (!call.reranking.is_null()) row.set("rerank_reservation", call.reranking);
                attempt = log_.append(std::move(row));
            }
        }
    }
    return kept >= 0 ? replay(kept, call) : send(call, attempt, send_it);
}

ModelAnswer ModelLog::replay(long long intent, const ModelCall& call) {
    const auto rows = log_.rows();
    const auto answered = std::find_if(rows.begin(), rows.end(), [&](const auto* row) {
        const auto* ack = row->find("model_ack");
        return ack && ack->integer("intent_sequence") == intent && given(*ack, "stored_output");
    });
    must(answered != rows.end() && asks_the_same(*rows[static_cast<size_t>(intent)], call), "the log keeps no answer to this very call");
    const auto& ack = *(*answered)->find("model_ack");
    const auto& stored = *ack.find("stored_output");
    ModelAnswer answer{record::unpack_standard(stored.str("body_base64")), 0, "", intent, (*answered)->integer("sequence")};
    must(sha256_hex(answer.body) == ack.str("output_sha256"), "a kept model answer has changed");
    auto replay = Value::object();
    replay.set("schema", "ghimera.model-replay/1");
    replay.set("intent_sequence", intent);
    replay.set("ack_sequence", answer.ack);
    for (const char* key : {"output_scope", "output_sha256", "output_bytes"}) replay.set(key, *ack.find(key));
    auto row = call_row("model_replay", "retained_model_answer_read", call);
    row.set("model_replay", std::move(replay));
    answer.replay = log_.append(std::move(row));
    if (const auto* wire = stored.find("wire")) {
        answer.status = static_cast<int>(wire->integer("status"));
        answer.content_type = wire->str("content_type");
    }
    return answer;
}

Value ModelLog::record(const ModelCall& of, const std::function<Value()>& send_it) {
    return json::parse(call(of, [&] { return ModelAnswer{record::text(send_it()), 0, ""}; }).body);
}

ModelAnswer ModelLog::send(const ModelCall& call, long long intent, const std::function<ModelAnswer()>& send_it) {
    auto ack = Value::object();
    ack.set("schema", "ghimera.model-ack/1");
    ack.set("intent_sequence", intent);
    ack.set("outcome", "failed");
    ack.set("output_scope", {});
    ack.set("output_sha256", {});
    ack.set("output_bytes", {});
    const auto observed = [&](bool wire, Value digest, Value bytes) {
        ack.set("output_scope", wire ? "wire_response" : "port_output");
        ack.set("output_sha256", std::move(digest));
        ack.set("output_bytes", std::move(bytes));
    };
    const auto ended = [&](const std::string& outcome) {
        ack.set("outcome", outcome);
        auto row = call_row("model_ack", "model_port_ended", call);
        row.set("model_ack", ack);
        return log_.append(std::move(row));
    };
    ModelAnswer answer;
    try {
        answer = send_it();
        observed(call.wire, sha256_hex(answer.body), static_cast<long long>(answer.body.size()));
        if (!results_.is_null()) {
            if (static_cast<int64_t>(answer.body.size()) > results_.integer("max_result_bytes"))
                throw AiError("bound_exceeded", "the model's answer is over model_work.results.max_result_bytes");
            if (call.wire && (answer.status < 100 || answer.status > 599)) throw AiError("model_unavailable", "the model's answer has no HTTP status");
            auto stored = Value::object();
            stored.set("schema", "ghimera.model-stored-output/1");
            stored.set("body_base64", base64_encode(answer.body));
            if (call.wire) {
                auto wire = Value::object();
                wire.set("status", answer.status);
                wire.set("content_type", answer.content_type);
                stored.set("wire", std::move(wire));
            }
            ack.set("stored_output", std::move(stored));
        }
    } catch (const AiCallError& e) {
        const auto* service = e.evidence.is_object() ? e.evidence.find("service") : nullptr;
        const auto outcome = e.evidence.is_object() ? e.evidence.str("outcome") : "";
        if (service && outcome == "refused" && given(e.evidence, "status") && given(e.evidence, "completion") &&
            service->str("model_id") == call.model.str("model_id") && service->str("revision") == call.model.str("revision")) {
            ack.set("refused_call", e.evidence);
            observed(true, *e.evidence.find("response_sha256"), *e.evidence.find("response_bytes"));
        }
        ended(outcome == "cancelled" ? "cancelled" : "refused");
        throw;
    } catch (const AiError& e) {
        ended(e.code == "cancelled" ? "cancelled" : "refused");
        throw;
    } catch (...) {
        ended("failed");
        throw;
    }
    answer.intent = intent;
    answer.ack = ended("returned");
    return answer;
}

Value observe_unknown_call(const JournalReport& report, long long intent, std::string snapshot_sha256) {
    const auto rows = report.rows();
    const auto unknown = unknown_calls(rows);
    must(std::find(unknown.begin(), unknown.end(), intent) != unknown.end(), "there is no model call with an unknown outcome at that row");
    const auto& original = *rows[static_cast<size_t>(intent)];
    must(!given(original, "model_decision"), "that call is itself a person's second attempt; there is no third");
    Value answered;
    for (const auto* row : rows)
        if (const auto* ack = row->find("model_ack"); ack && ack->integer("intent_sequence") == intent) answered = row_digest(*row);
    auto out = Value::object();
    out.set("schema", "ghimera.model-unknown-observation/1");
    out.set("run_id", report.header.str("run_id"));
    out.set("snapshot_sha256", snapshot_sha256.empty() ? report.last_entry_sha256 : std::move(snapshot_sha256));
    out.set("header_sha256", report.header_sha256);
    out.set("last_entry_sha256", report.last_entry_sha256);
    out.set("ledger_rows", static_cast<long long>(rows.size()));
    out.set("original_intent_sequence", intent);
    out.set("intent", *original.find("model_intent"));
    out.set("intent_row_sha256", row_digest(original));
    out.set("acknowledgement_row_sha256", std::move(answered));
    out.set("outcome", "unknown");
    out.set("judge_calls", intents(rows));
    return record::read("ModelUnknownObservation", out);
}

Decided decide_unknown_call(RunJournal& journal, const Value& observation, const std::string& operation_id, const std::string& caller,
                            const std::string& reason) {
    auto decision = Value::object();
    const auto observed = record::read("ModelUnknownObservation", observation);
    decision.set("schema", "ghimera.model-reconciliation/1");
    decision.set("action", "abandon_and_authorize_new_attempt");
    decision.set("operation_id", operation_id);
    decision.set("caller", caller);
    decision.set("reason", reason);
    decision.set("observed", observed);
    decision.set("observed_sha256", record::digest(observed));
    decision = record::read("ModelReconciliationDecision", decision);
    // Checked against a copy of the rows first: a decision that does not fit must not close the log.
    const auto rows = journal.rows();
    const auto original = observed.integer("original_intent_sequence");
    must(observed.integer("ledger_rows") == static_cast<int64_t>(rows.size()), "the log has moved on since it was observed; look again");
    must(original < static_cast<int64_t>(rows.size()) && given(*rows[static_cast<size_t>(original)], "model"), "there is no model call at that row");
    auto row = ledger_row("model_intent", "model_reconciliation_reserved");
    row.set("sequence", static_cast<long long>(rows.size()));
    row.set("model", *rows[static_cast<size_t>(original)]->find("model"));
    auto intent = *observed.find("intent");
    intent.set("judge_reservation", observed.integer("judge_calls") + 1);
    row.set("model_intent", std::move(intent));
    row.set("model_decision", decision);
    row = record::read("LedgerRow", row);
    auto after = rows;
    after.push_back(&row);
    check_row(row);
    check_model_rows(journal.config(), after, journal.header());
    journal.append(row);
    return {decision, authorization_of(row)};
}

}  // namespace ghn
