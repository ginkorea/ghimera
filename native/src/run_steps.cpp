#include "run_steps.hpp"

#include <map>
#include <stdexcept>

#include "run_journal.hpp"
#include "util.hpp"

namespace ghn::ai {

namespace {

// The ledger's fields in order; those with ? are written only when they are set.
const char* const kFields =
    "sequence event url route status bytes_read latency_seconds refusal reason detail? transport model query search_response_sha256? model_call "
    "model_intent? model_ack? query_reservation? query_ack? model_replay? rerank_reservation? model_decision? model_attempt? extraction "
    "extraction_attempt? document_parse source_feed? dedup transcription_call? content_drift rendered encoding_call run_encoding_intent? "
    "run_encoding_ack? run_encoding_sequence? run_encoding_replay? similarity scoring_source? source_acquisition? scoring_reading? judgment_context? "
    "document_judgment? semantic_selection? intent_reference? reference reference_query source_session source_refresh? challenge? challenge_use? "
    "local_input? semantic_window? semantic_refusal? semantic_review? semantic_review_selection? planning_graph? identity_request? identity_proposal? "
    "identity_review? identity_observation? identity_history? human_browser? human_assistance? browser_action? retained_source? retained_failure?";

}  // namespace

json::Value step(const std::string& event, const std::string& reason, std::initializer_list<json::Member> said) {
    auto row = json::Value::object();
    row.set("event", event);
    row.set("reason", reason);
    for (const auto& [name, value] : said) row.set(name, value);
    return row;
}

json::Value whole_step(const json::Value& row, long long sequence) {
    static const auto names = split(kFields, ' ');
    auto out = json::Value::object();
    size_t used = 0;
    for (const auto& name : names) {
        const bool optional = name.back() == '?';
        const auto key = optional ? name.substr(0, name.size() - 1) : name;
        const auto* said = key == "sequence" ? nullptr : row.find(key);
        used += said != nullptr;
        if (key == "sequence") out.set(key, sequence);
        else if (said && !(optional && said->is_null())) out.set(key, key == "detail" ? json::Value(py_prefix(collapse(said->as_string()), 400)) : *said);
        else if (!optional) out.set(key, key == "bytes_read" ? json::Value(0) : key == "latency_seconds" ? json::Value(0.0) : json::Value());
    }
    if (used != row.size() - row.has("sequence")) throw std::logic_error("a step names a field the log does not have");
    return out;
}

MemoryLog::MemoryLog(std::function<void(const json::Value&)> keep, const json::Array& earlier) : keep_(std::move(keep)) {
    for (const auto& row : earlier) {
        if (row.integer("sequence", -1) != static_cast<long long>(rows_.size())) throw std::invalid_argument("the log of the earlier run has a gap");
        rows_.push_back(row);
    }
}

long long MemoryLog::append(json::Value row) {
    std::lock_guard lock(mu_);
    const auto place = static_cast<long long>(rows_.size());
    auto whole = whole_step(row, place);
    if (keep_) keep_(whole);
    rows_.push_back(std::move(whole));
    return place;
}

StepRows MemoryLog::rows() const {
    std::lock_guard lock(mu_);
    StepRows out;
    out.reserve(rows_.size());
    for (const auto& row : rows_) out.push_back(&row);
    return out;
}

void RunSpend::restore(const StepRows& rows, const json::Value& config) {
    // A model call is counted by the row written before it was sent; without such rows, by its outcome.
    static const std::map<std::string, std::atomic<long long> RunSpend::*> phases{
        {"semantic_extract", &RunSpend::semantic_calls}, {"semantic_review", &RunSpend::semantic_review_calls},
        {"identity_propose", &RunSpend::identity_proposal_calls}, {"identity_review", &RunSpend::identity_review_calls}};
    static const std::map<std::string, std::string> outcomes{
        {"verdict", "verdict"}, {"grade", "grade"}, {"plan", "plan"}, {"assessment", "assessment"}, {"answer", "answer"}, {"review", "review"},
        {"semantic", "semantic_extract"}, {"semantic_review", "semantic_review"}, {"identity_propose", "identity_propose"}, {"identity_review", "identity_review"}};
    bool written_ahead = false, vectors_ahead = false;
    for (const auto* row : rows) {
        written_ahead |= row->has("model_intent");
        vectors_ahead |= row->has("run_encoding_intent");
    }
    const auto called = [&](const std::string& phase) {
        ++judge_calls;
        if (const auto found = phases.find(phase); found != phases.end()) ++(this->*found->second);
    };
    fetches += count_fetches(config, rows);
    for (const auto* row : rows) {
        const auto event = row->str("event");
        bytes_read += row->integer("bytes_read");
        const auto* query = row->find("query_reservation");
        if ((query && query->str("channel") == "discovery") || (event == "fetch" && !row->has("query_ack") && starts_with(row->str("route"), "search:"))) ++search_calls;
        if (event == "local_input") {
            ++local_inputs;
            local_input_bytes += row->integer("bytes_read");
        }
        if (!written_ahead && (event == "visual_model" || event == "transcription_model")) ++judge_calls;
        if (const auto* intent = row->find("model_intent")) called(intent->str("phase"));
        else if (const auto found = outcomes.find(event); !written_ahead && found != outcomes.end()) called(found->second);
        if (const auto* rerank = row->find("rerank_reservation")) {
            const auto& request = *rerank->find("request");
            ++rerank_calls;
            for (const auto& candidate : request.find("candidates")->as_array()) {
                ++rerank_pairs;
                rerank_chars += static_cast<long long>(py_len(request.str("query")) + py_len(candidate.str("text")));
            }
        }
        if (const auto* intent = row->find("run_encoding_intent")) {
            ++encoding_calls;
            encoding_chars = intent->integer("reserved_chars");
        } else if (const auto* call = row->find("encoding_call"); !vectors_ahead && call && call->is_object()) {
            ++encoding_calls;
            encoding_chars += call->integer("input_chars");
        }
    }
}

json::Value RunSpend::json() const {
    auto out = json::Value::object();
    out.set("fetches", fetches.load());
    out.set("bytes_read", bytes_read.load());
    out.set("judge_calls", judge_calls.load());
    const std::pair<const char*, const std::atomic<long long>*> rest[] = {
        {"encoding_calls", &encoding_calls}, {"encoding_chars", &encoding_chars}, {"search_calls", &search_calls}, {"rerank_calls", &rerank_calls},
        {"rerank_pairs", &rerank_pairs}, {"rerank_chars", &rerank_chars}, {"semantic_calls", &semantic_calls}, {"semantic_review_calls", &semantic_review_calls},
        {"identity_proposal_calls", &identity_proposal_calls}, {"identity_review_calls", &identity_review_calls}, {"local_inputs", &local_inputs},
        {"local_input_bytes", &local_input_bytes}};
    for (const auto& [name, count] : rest) if (count->load()) out.set(name, count->load());
    return out;
}

}  // namespace ghn::ai
