#include "run_vectors.hpp"

#include <algorithm>
#include <map>

#include "chars.hpp"
#include "record_json.hpp"
#include "run_journal.hpp"
#include "source_feeds.hpp"
#include "util.hpp"

namespace ghn::ai {

namespace {

// Where the reservation stood in the log's count is not part of which call it is.
json::Value call_of(json::Value intent) {
    intent.erase("reserved_call");
    intent.erase("reserved_chars");
    return intent;
}

void must(bool holds, const char* why) {
    if (!holds) throw JournalError(why);
}

bool given(const json::Value& row, const char* key) {
    const auto* value = row.find(key);
    return value && !value->is_null();
}
bool same(const json::Value* a, const json::Value* b) {
    static const json::Value none;
    return (a ? *a : none) == (b ? *b : none);
}

void check_telemetry(const json::Value& call) {
    must(call.str("telemetry") != "unavailable" || (call.str("outcome") != "success" && !given(call, "usage") && !given(call, "status") && call.integer("response_bytes") == 0),
         "an encoding call that was not observed claims an answer");
    if (const auto* usage = call.find("usage"); usage && usage->is_object())
        must(usage->integer("total_tokens") == usage->integer("prompt_tokens"), "an encoding call's token counts do not add up");
}

// That `call` is an exchange of the request that this row reserved.
void check_exchange(const json::Value& call, const json::Value& intent) {
    check_telemetry(call);
    const auto service = read_embedding_service(*intent.find("service"), "service");
    const auto texts = texts_of(*intent.find("texts"));
    const auto expected = encoding_record(service, texts, encoding_request(service, texts));
    for (const auto* key : {"service", "request_sha256", "input_sha256", "input_chars"})
        must(*call.find(key) == *expected.find(key), "an encoding answer belongs to another request");
}

void check_answer(const json::Value& call) {
    const auto& service = *call.find("service");
    must(call.integer("status") == 200 && call.integer("response_bytes") <= service.integer("max_response_bytes") && (!service.find("require_usage")->as_bool() || given(call, "usage")),
         "an encoding answer lacks what the service must report");
}

// The page's own words behind a scoring row, tied to the parser's row that read them.
const json::Value& reading_at(const StepRows& rows, long long place) {
    must(place >= 0 && place < static_cast<long long>(rows.size()), "scoring refers to a row that is not there");
    const auto& row = *rows[static_cast<size_t>(place)];
    const auto* reading = row.find("scoring_reading");
    must(reading && reading->is_object() && reading->integer("parser_sequence") < place, "scoring refers to a row without the page's text");
    const auto& parser = *rows[static_cast<size_t>(reading->integer("parser_sequence"))];
    const json::Value* proof = nullptr;
    for (const char* key : {"document_parse", "extraction", "source_feed"})
        if (!proof && given(parser, key)) proof = parser.find(key);
    must(proof && parser.str("event") == "extraction" && !given(parser, "refusal"), "a scored text has no parser's record");
    const auto text_sha256 = proof == parser.find("source_feed") ? sha256_hex(feed_text(*proof)) : proof->str("text_sha256");
    must(sha256_hex(reading->str("native_text")) == reading->str("text_sha256") && row.str("url") == reading->str("source_url") &&
             parser.str("url") == reading->str("source_url") && proof->str("source_url") == reading->str("source_url") &&
             proof->str("source_sha256") == reading->str("source_sha256") && text_sha256 == reading->str("text_sha256") &&
             record_digest(*proof) == reading->str("parser_sha256"),
         "a scored text is not the one its parser read");
    return *reading;
}

// Every text of a page's scoring, in order: its windows, then its links.
std::vector<std::string> scoring_inputs(const ScoringRules& rules, const StepRows& rows, const json::Value& scope) {
    const auto& source = *scope.find("source");
    const auto at = source.integer("reading_sequence");
    const auto& reading = reading_at(rows, at);
    must(source.str("reading_sha256") == record_digest(*rows[static_cast<size_t>(at)]) && source.str("source_url") == reading.str("source_url") &&
             source.str("source_sha256") == reading.str("source_sha256") && source.str("text_sha256") == reading.str("text_sha256"),
         "an encoding call names another reading");
    const auto text = reading.str("native_text");
    const auto windows = scored_windows(text, scope.str("goal_text"), rules);
    const auto& named = scope.find("windows")->as_array();
    must(named.size() == windows.size() && static_cast<long long>(scope.find("link_inputs")->size()) <= rules.max_links, "an encoding call's windows or links are not those of the recipe");
    std::vector<std::string> out;
    const Chars letters(text);
    for (size_t i = 0; i < windows.size(); ++i) {
        const auto& pair = named[i].as_array();
        must(pair[0].as_int() == windows[i].first && pair[1].as_int() == windows[i].second, "an encoding call's windows are not those of the recipe");
        out.push_back(letters.slice(static_cast<size_t>(windows[i].first), static_cast<size_t>(windows[i].second)));
    }
    for (const auto& link : scope.find("link_inputs")->as_array()) {
        const auto& input = link.as_string();
        const auto line = input.find('\n');
        must(line != std::string::npos && line > 0 && static_cast<long long>(py_len(input.substr(line + 1))) <= rules.max_anchor_chars, "an encoding call's link has no address or too long a text");
        out.push_back(input);
    }
    return out;
}

}  // namespace

EncodingRows::EncodingRows(std::optional<ScoringRules> rules, const json::Value* header) : rules_(std::move(rules)), header_(header) {
    if (rules_) scoring_sha256_ = record_digest(rules_->record);
}

void EncodingRows::check_call(const json::Value& row, const StepRows& rows) const {
    const auto& intent = *row.find("run_encoding_intent");
    must(rules_ && rules_->log_vectors, "the log holds a run's encoding calls, and the recipe has no [scoring.run_encoding_recovery]");
    must(calls_.size() == kept_.size(), "an encoding call was made while an earlier one had no vectors");
    const bool question = intent.str("purpose") == "intent";
    const auto& scope = *intent.find("scope");
    const auto& service = question ? rules_->intent_encoder() : rules_->encoder;
    const auto texts = texts_of(*intent.find("texts"));
    must(std::none_of(texts.begin(), texts.end(), [](const auto& text) { return py_strip(text).empty(); }), "a text to encode is blank");
    const auto page = scoring_inputs(*rules_, rows, scope);
    const auto batches = encoding_batches(service, question ? std::vector<std::string>{scope.str("goal_text")} : page);
    const auto request = encoding_request(service, texts);
    must(*intent.find("service") == service.record && std::find(batches.begin(), batches.end(), std::pair{static_cast<size_t>(intent.integer("batch_start")), texts}) != batches.end(),
         "an encoding call is not one of the recipe's for that page");
    must(sha256_hex(request) == intent.str("request_sha256") && static_cast<long long>(request.size()) <= service.http.max_request_bytes, "an encoding call does not name its exact request");
    must(intent.integer("reserved_call") == spent_.calls + 1 && intent.integer("reserved_chars") == spent_.chars + encoding_chars(service, texts), "encoding calls are not counted in order");
    must(intent.str("scoring_sha256") == scoring_sha256_ && (!question || rules_->by_intent), "an encoding call was made under another scoring policy");
    const auto* first = calls_.empty() ? nullptr : calls_.begin()->second->find("run_encoding_intent");
    must(!first || (*first->find("run_id") == *intent.find("run_id") && *first->find("header_sha256") == *intent.find("header_sha256")), "encoding calls name different runs");
    must(!header_ || (intent.str("run_id") == header_->str("run_id") && intent.str("header_sha256") == content_digest_of(*header_) && scope.str("goal_text") == header_->find("goal")->str("text")),
         "an encoding call belongs to another run");
    must(*row.find("model") == service.identity() && (question ? !given(row, "url") : same(row.find("url"), scope.find("canonical_url"))), "an encoding call's row names another model or page");
}

void EncodingRows::take(const StepRows& rows) {
    for (; taken_ < rows.size(); ++taken_) {
        const auto& row = *rows[taken_];
        const auto place = row.integer("sequence");
        if (const auto* intent = row.find("run_encoding_intent")) {
            check_call(row, rows);
            spent_ = {intent->integer("reserved_call"), intent->integer("reserved_chars")};
            calls_.emplace(place, &row);
        }
        if (const auto* call = row.find("encoding_call"); call && call->is_object()) {
            check_telemetry(*call);
            if (!given(row, "run_encoding_sequence")) {
                must(!rules_ || !rules_->log_vectors, "an encoding call was not written down before it was made");
                ++spent_.calls;
                spent_.chars += call->integer("input_chars");
            } else {
                const auto original = calls_.find(row.integer("run_encoding_sequence"));
                must(original != calls_.end() && ended_.insert(original->first).second, "an encoding result does not match one call");
                check_exchange(*call, *original->second->find("run_encoding_intent"));
                must(same(row.find("model"), original->second->find("model")) && same(row.find("url"), original->second->find("url")), "an encoding result names another model or page");
                must(call->str("outcome") != "success" || given(row, "run_encoding_ack"), "an answered encoding call kept no vectors");
            }
        }
        if (const auto* ack = row.find("run_encoding_ack")) {
            const auto original = calls_.find(ack->integer("original_intent_sequence"));
            must(original != calls_.end() && !kept_.contains(original->first), "kept vectors do not match one call");
            const auto& intent = *original->second->find("run_encoding_intent");
            const auto& result = *ack->find("result");
            check_exchange(*result.find("call"), intent);
            check_answer(*result.find("call"));
            try { EncodingBatch::from(result).check(read_embedding_service(*intent.find("service"), "service")); }
            catch (const std::invalid_argument& e) { throw JournalError(e.what()); }
            must(ack->str("intent_sha256") == record_digest(intent) && ack->str("result_sha256") == record_digest(result) &&
                     static_cast<long long>(sorted_json(result).size()) <= rules_->record.find("run_encoding_recovery")->integer("max_result_bytes"),
                 "kept vectors were changed or are over max_result_bytes");
            kept_.emplace(original->first, &row);
        }
        if (const auto* replay = row.find("run_encoding_replay")) {
            const auto original = kept_.find(replay->integer("original_intent_sequence"));
            must(original != kept_.end(), "vectors were reused that the log does not hold");
            must(replay->integer("original_ack_sequence") == original->second->integer("sequence") &&
                     replay->str("intent_sha256") == record_digest(*calls_.at(original->first)->find("run_encoding_intent")) &&
                     replay->str("ack_sha256") == record_digest(*original->second->find("run_encoding_ack")) &&
                     same(row.find("model"), original->second->find("model")) && same(row.find("url"), original->second->find("url")),
                 "reused vectors are not the kept ones");
        }
    }
}

EncodingSpend check_encoding_rows(const json::Value& config, const StepRows& rows, const json::Value* header) {
    std::optional<ScoringRules> rules;
    if (given(config, "scoring")) rules = read_scoring(*config.find("scoring"));
    EncodingRows check(std::move(rules), header);
    check.take(rows);
    return check.spent();
}

std::vector<long long> unknown_encodings(const StepRows& rows) {
    std::set<long long> open;
    for (const auto* row : rows) {
        if (row->has("run_encoding_intent")) open.insert(row->integer("sequence"));
        if (const auto* ack = row->find("run_encoding_ack")) open.erase(ack->integer("original_intent_sequence"));
    }
    return {open.begin(), open.end()};
}

RunVectors::RunVectors(const ScoringRules& rules, std::string run_id, std::string header_sha256, StepLog& log, RunSpend& spend,
                       std::function<void(const std::vector<long long>&)> room)
    : scoring_(rules.record), run_id_(std::move(run_id)), header_sha256_(std::move(header_sha256)), log_(log), spend_(spend), room_(std::move(room)), rows_(rules) {
    if (!rules.log_vectors) throw std::invalid_argument("vectors are kept with scoring.run_encoding_recovery");
    max_result_bytes_ = scoring_.find("run_encoding_recovery")->integer("max_result_bytes");
}

std::vector<std::vector<double>> RunVectors::encode(const json::Value& scope, const std::string& purpose, BatchEncoder& encoder, const std::vector<std::string>& texts) {
    std::lock_guard lock(mu_);
    std::vector<std::vector<double>> out;
    for (const auto& [start, some] : encoding_batches(encoder.service(), texts))
        for (auto& vector : batch(scope, purpose, encoder, start, some)) out.push_back(std::move(vector));
    return out;
}

std::vector<std::vector<double>> RunVectors::batch(const json::Value& scope, const std::string& purpose, BatchEncoder& encoder, size_t start, const std::vector<std::string>& texts) {
    const auto& service = encoder.service();
    const auto rows = log_.rows();
    if (const auto unknown = unknown_encodings(rows); !unknown.empty())
        throw AiError("model_unavailable", "an earlier encoding call has no known outcome (row " + std::to_string(unknown.front()) + " of the log), so nothing is sent");
    const json::Value url = purpose == "intent" ? json::Value() : *scope.find("canonical_url");
    auto intent = fields({{"schema", "ghimera.run-encoding-intent/1"}, {"run_id", run_id_}, {"header_sha256", header_sha256_}, {"scoring_sha256", record_digest(scoring_)},
                          {"purpose", purpose}, {"scope", scope}, {"service", service.record}, {"texts", strings(texts)}, {"batch_start", start},
                          {"request_sha256", sha256_hex(encoding_request(service, texts))}});
    for (const auto* row : rows) {
        const auto* ack = row->find("run_encoding_ack");
        const auto asked = ack ? ack->integer("original_intent_sequence", -1) : -1;
        if (!ack || read_.count(asked) || !(call_of(*rows.at(static_cast<size_t>(asked))->find("run_encoding_intent")) == intent)) continue;
        const auto& result = *ack->find("result");
        if (record_digest(result) != ack->str("result_sha256") || record_digest(*rows[static_cast<size_t>(asked)]->find("run_encoding_intent")) != ack->str("intent_sha256"))
            throw AiError("adapter_contract", "the kept vectors at row " + std::to_string(row->integer("sequence")) + " are not the ones that were written");
        const auto kept = EncodingBatch::from(result);
        kept.check(service);
        read_.insert(asked);
        log_.append(step("run_encoding_replay", "original_vector_ack_no_contact_no_new_charge",
                         {{"model", service.identity()}, {"url", url},
                          {"run_encoding_replay", fields({{"schema", "ghimera.run-encoding-replay/1"}, {"original_intent_sequence", asked}, {"original_ack_sequence", *row->find("sequence")},
                                                          {"intent_sha256", *ack->find("intent_sha256")}, {"ack_sha256", record_digest(*ack)}})}}));
        return kept.vectors;
    }
    const auto chars = encoding_chars(service, texts);
    rows_.take(rows);
    intent.set("reserved_call", rows_.spent().calls + 1);
    intent.set("reserved_chars", rows_.spent().chars + chars);
    const auto reserved = whole_step(step("run_encoding_intent", "original_run_encoding_reservation_before_contact",
                                          {{"model", service.identity()}, {"url", url}, {"run_encoding_intent", intent}}), static_cast<long long>(rows.size()));
    rows_.check_call(reserved, rows);
    if (room_) {
        // The largest answer the recipe keeps must fit the log before anything is sent. The call stands in it twice.
        const auto line = [](const json::Value& row) {
            return static_cast<long long>(sorted_json(fields({{"previous_sha256", std::string(64, '0')}, {"row", row}, {"schema", "chimera.run-journal-entry/1"}})).size()) + 1;
        };
        const auto call = encoding_record(service, texts, "");
        const auto widest = whole_step(step("encoding", "success", {{"model", service.identity()}, {"url", url}, {"encoding_call", call}, {"run_encoding_sequence", reserved.integer("sequence")},
            {"run_encoding_ack", fields({{"schema", "ghimera.run-encoding-ack/1"}, {"original_intent_sequence", reserved.integer("sequence")}, {"intent_sha256", record_digest(intent)},
                                         {"result", {}}, {"result_sha256", record_digest(intent)}})}}), reserved.integer("sequence") + 1);
        room_({line(reserved), line(widest) + 2 * max_result_bytes_});
    }
    ++spend_.encoding_calls;
    spend_.encoding_chars += chars;
    const auto place = log_.append(reserved);
    read_.insert(place);
    const auto answered = [&](const json::Value& call) {
        return step("encoding", call.str("outcome"), {{"model", service.identity()}, {"url", url}, {"encoding_call", call}, {"run_encoding_sequence", place}});
    };
    const auto refused = [&](json::Value call) {
        auto row = answered(call);
        row.set("refusal", "adapter_contract");
        log_.append(std::move(row));
    };
    EncodingBatch made;
    try {
        made = encoder.encode_batch(texts);
        made.check(service);
        const auto expected = encoding_record(service, texts, "");
        if (!(*made.call.find("service") == service.record) || !(*made.call.find("input_sha256") == *expected.find("input_sha256")) || made.call.integer("input_chars") != chars)
            throw std::invalid_argument("the encoder answered for other texts");
        if (static_cast<long long>(sorted_json(made.json()).size()) > max_result_bytes_)
            throw std::invalid_argument("the vectors are larger than scoring.run_encoding_recovery.max_result_bytes");
    } catch (const AiCallError& e) {
        refused(e.evidence);
        throw;
    } catch (const std::exception& e) {
        auto call = made.call.is_object() ? made.call : encoding_record(service, texts, encoding_request(service, texts));
        call.set("outcome", "refused");
        if (!made.call.is_object()) call.set("telemetry", "unavailable");
        refused(std::move(call));
        throw AiError("adapter_contract", e.what());
    }
    const auto result = made.json();
    auto row = answered(made.call);
    row.set("run_encoding_ack", fields({{"schema", "ghimera.run-encoding-ack/1"}, {"original_intent_sequence", place}, {"intent_sha256", record_digest(intent)},
                                        {"result", result}, {"result_sha256", record_digest(result)}}));
    log_.append(std::move(row));
    return made.vectors;
}

}  // namespace ghn::ai
