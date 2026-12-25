#include "ai_role.hpp"

#include <algorithm>

#include "ai_texts.hpp"
#include "record_json.hpp"
#include "reply_rules.hpp"
#include "rx.hpp"
#include "util.hpp"

namespace ghn::ai {

namespace {

std::vector<json::Value> citations_of(const json::Value& record, const char* list) {
    std::vector<json::Value> out;
    for (const auto& item : record.find(list)->as_array())
        if (const auto* cited = item.find("citations")) out.insert(out.end(), cited->as_array().begin(), cited->as_array().end());
    return out;
}

AiCallError refused(json::Value call, const std::string& code, const std::string& detail, const std::string& contract) {
    call.set("outcome", "refused");
    if (!contract.empty()) call.set("output_contract_failure", fields({{"schema", "ghimera.model-output-contract/1"}, {"reason", contract}}));
    return {code, detail, std::move(call)};
}

}  // namespace

json::Value Grade::json() const { return fields({{"model_call", call}, {"satisfied", satisfied}, {"confidence", confidence}, {"reason", reason}}); }

void bind_call(json::Value& call, const PromptInput& prompt, bool template_ids) {
    call.set("prompt_revision", prompt_revision(prompt, template_ids));
    json::Array spans, visual, omitted;
    long long left_out = 0;
    for (const auto& one : prompt.evidence.documents.as_array()) left_out += one.integer("omitted_chars");
    for (const auto& one : prompt.evidence.omitted_documents.as_array()) omitted.push_back(*one.find("document_id"));
    if (const auto* excerpt = prompt.get("document")) left_out += excerpt->integer("omitted_chars");
    if (const auto* passages = prompt.get("scored_document")) {
        left_out += passages->integer("omitted_chars");
        for (const auto& window : passages->find("windows")->as_array())
            spans.push_back(json::Array{*passages->find("source_sha256"), *window.find("start"), *window.find("end")});
        call.set("context_sha256", record_digest(*passages));
    } else {
        for (const auto& window : prompt.evidence.windows)
            spans.push_back(json::Array{*window.citation.find("document_id"), *window.citation.find("start"), *window.citation.find("end")});
        call.set("context_sha256", record_digest(prompt.evidence.json()));
    }
    for (const auto& window : prompt.evidence.windows)
        if (visual_citation(window.citation)) visual.push_back(window.id);
    call.set("selected_spans", spans);
    call.set("omitted_document_ids", omitted);
    call.set("omitted_chars", left_out);
    if (visual.empty()) return;
    auto& members = call.members();
    const auto after = std::find_if(members.begin(), members.end(), [](const auto& m) { return m.first == "selected_spans"; });
    members.insert(after + 1, {"selected_visual_citation_ids", visual});
}

json::Value AiRole::invoke(const PromptInput& prompt, const std::string& type, const json::Value* schema) {
    const bool numbers = service_.template_ids && (type == "Assessment" || type == "AnswerDraft");
    const bool graph = type == "ResearchPlan" && prompt.get("graph_context");
    const auto& wanted = schema ? *schema : reply_schema(type + (numbers ? "+ids" : graph ? "+graph" : ""));
    ModelReply reply;
    try {
        reply = model_.ask(prompt_messages(prompt, service_.template_ids, wanted), wanted, prompt.task);
    } catch (AiCallError& e) {
        bind_call(e.evidence, prompt, service_.template_ids);
        throw;
    }
    bind_call(reply.evidence, prompt, service_.template_ids);
    try {
        return settle_reply(type, numbers ? with_quotes(reply.value, prompt.evidence) : reply.value, reply.evidence);
    } catch (const std::invalid_argument& e) {
        throw refused(reply.evidence, "model_unavailable", std::string("the model's reply contradicts itself: ") + e.what(), "invalid_final_payload");
    } catch (const AiError& e) {
        throw refused(reply.evidence, e.code, e.what(), "");
    }
}

json::Value AiRole::plan(const Subject& subject, const Planning& planning) {
    PromptInput prompt{"plan", subject.intent, context(subject.intent, subject.pages)};
    prompt.reuses_kept_pages = planning.reuses_kept_pages;
    prompt.more = fields({{"questions", subject.questions}, {"assessment", planning.assessment}, {"max_questions", planning.max_questions},
                          {"max_queries", planning.max_queries}, {"max_query_chars", planning.max_query_chars},
                          {"languages", strings(planning.languages)}, {"retained_sources", subject.retained_sources}, {"readings", planning.readings}});
    if (!planning.graph.is_null()) prompt.more.set("graph_context", planning.graph);
    auto plan = invoke(prompt, "ResearchPlan");
    for (const auto& query : plan.find("queries")->as_array())
        if (const auto* refs = query.find("graph_refs"))
            for (const auto& ref : refs->as_array())
                if (!planning.graph_ids.contains(ref.as_string()))
                    throw refused(*plan.find("model_call"), "adapter_contract", "a planned search names something that is not in the graph it was given", "unbound_graph_reference");
    return plan;
}

json::Value AiRole::assess(const Subject& subject) {
    PromptInput prompt{"assessment", subject.intent, context(subject.intent, subject.pages)};
    prompt.more = fields({{"questions", subject.questions}, {"retained_sources", subject.retained_sources}});
    return invoke(prompt, "Assessment");
}

json::Value AiRole::answer(const Subject& subject, const json::Value& assessment) {
    PromptInput prompt{"answer", subject.intent, context(subject.intent, subject.pages, citations_of(assessment, "coverage"))};
    prompt.more = fields({{"questions", subject.questions}, {"assessment", assessment}, {"retained_sources", subject.retained_sources}});
    return invoke(prompt, "AnswerDraft");
}

json::Value AiRole::review(const Subject& subject, const json::Value& answer) {
    PromptInput prompt{"review", subject.intent, context(subject.intent, subject.pages, citations_of(answer, "claims"))};
    prompt.more = fields({{"questions", subject.questions}, {"answer", answer}, {"answer_digest", content_digest_of(answer)},
                          {"retained_sources", subject.retained_sources}});
    return invoke(prompt, "AnswerReview");
}

PageReading AiRole::judge(const std::string& intent, const KeptPage& page, bool second_look, const json::Value& questions) {
    const Chars text(page.text);
    const auto size = static_cast<long long>(text.size());
    long long start = 0, width = service_.context.window_chars;
    static const Regex word(R"([\p{L}\p{N}_]+)");
    for (const auto& hit : word.finditer(intent))
        if (const auto found = Regex(hit.group(0), true).search(page.text)) {
            start = static_cast<long long>(text.character(found->start));
            break;
        }
    if (second_look) {  // the same place with more around it, not the same excerpt again
        width = service_.context.max_chars;
        start = std::max(0LL, start - (width - service_.context.window_chars) / 2);
    }
    const auto end = std::min(size, start + width);
    PromptInput prompt{"verdict", intent, {}};
    prompt.more = fields({{"questions", questions},
                          {"document", fields({{"title", page.title}, {"language", page.language},
                                               {"text", text.slice(static_cast<size_t>(start), static_cast<size_t>(end))}, {"start", start}, {"end", end},
                                               {"total_chars", size}, {"omitted_chars", size - (end - start)}})},
                          {"second_look", second_look}});
    return PageReading::from(invoke(prompt, "DocumentReading"));
}

PageReading AiRole::judge_passages(const std::string& intent, const json::Value& passages, const std::string& judgment, bool second_look,
                                   const json::Value& questions) {
    PromptInput prompt{"verdict", intent, {}};
    prompt.judgment = judgment;
    prompt.more = fields({{"questions", questions}, {"scored_document", passages}, {"second_look", second_look}});
    return PageReading::from(invoke(prompt, "DocumentReading"));
}

Grade AiRole::grade(const std::string& intent, const std::vector<const KeptPage*>& pages) {
    PromptInput prompt{"grade", intent, context(intent, pages)};
    prompt.more = fields({{"grading_basis", "retained_evidence"}});
    const auto reply = invoke(prompt, "Grade");
    return {reply.find("satisfied")->as_bool(), reply.find("confidence")->as_number(), reply.str("reason"), *reply.find("model_call")};
}

}  // namespace ghn::ai
