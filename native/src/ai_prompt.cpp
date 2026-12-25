#include "ai_prompt.hpp"

#include <set>

#include "ai_texts.hpp"
#include "record_json.hpp"
#include "util.hpp"

namespace ghn::ai {

namespace {

const char* const kPacketOrder[] = {
    "assessment", "answer", "answer_digest", "document", "scored_document", "second_look", "grading_basis", "max_questions", "max_queries",
    "max_query_chars", "semantic_recipe", "semantic_graph_contract", "semantic_proposal", "semantic_review_selection", "native_quote_templates",
    "native_quote_choices", "proposal_digest", "graph_context", "identity_request", "languages", "retained_sources", "readings"};

bool given(const PromptInput& prompt, const char* name) {
    const auto* found = prompt.get(name);
    return found && !found->is_null() && !(found->is_array() && found->size() == 0);
}

struct Semantics {
    std::string schema, profile, review, review_profile;
    explicit Semantics(const PromptInput& prompt) {
        const auto* recipe = prompt.get("semantic_recipe");
        if (!recipe) return;
        schema = recipe->str("schema");
        profile = recipe->str("prompt_profile");
        if (const auto* verification = recipe->find("verification")) {
            review = verification->str("schema");
            review_profile = verification->str("prompt_profile");
        }
    }
    std::string review_revision() const {
        std::string number = review.empty() ? "1" : review.substr(review.rfind('/') + 1);
        if (number == "4") {
            const std::pair<const char*, const char*> by_profile[] = {{"compact_native_quote_checks", "9"}, {"native_quote_checks", "8"},
                {"independent_dimension_checks", "7"}, {"proposal_date_checks", "6"}, {"assigned_role_checks", "5"}};
            for (const auto& [name, revision] : by_profile) if (review_profile == name) number = revision;
        }
        return "ghimera-semantic-verification/" + number;
    }
};

}  // namespace

std::string packet_text(const PromptInput& prompt) {
    auto packet = fields({{"task", prompt.task}, {"intent", prompt.intent}, {"evidence", prompt.evidence.json()},
                          {"questions", prompt.get("questions") ? *prompt.get("questions") : json::Value::array()}});
    std::set<std::string> known{"questions"};
    for (const auto* name : kPacketOrder) {
        known.insert(name);
        const std::string key = name;
        const bool droppable = key == "languages" || key == "retained_sources" || key == "readings";
        if (!prompt.get(name) || (droppable && !given(prompt, name))) continue;
        auto value = *prompt.get(name);
        if (value.is_object()) value.erase("model_call");
        if (key == "identity_request")
            if (auto* proposal = value.find("proposal")) proposal->erase("model_call");
        packet.set(name, std::move(value));
    }
    for (const auto& [name, _] : prompt.more.members())
        if (!known.contains(name)) throw std::logic_error("no such packet field: " + name);
    packet = without_nulls(packet);
    if (!ends_with(prompt.judgment, "/3")) return record_json(packet);
    std::string blocks;
    int number = 0;
    for (auto& window : packet.find("scored_document")->find("windows")->as_array()) {
        const auto text = window.str("text");
        window.erase("text");
        blocks += "scored_document.windows[" + std::to_string(number++) + "].text (" + std::to_string(py_len(text)) + " characters):\n" + text + "\n";
    }
    return blocks + "\nOriginal native packet metadata:\n" + json::dump(packet);
}

std::string system_text(const PromptInput& prompt, bool template_ids, const json::Value& schema) {
    const Semantics semantics(prompt);
    const auto& task = prompt.task;
    const bool visual = prompt.evidence.visual(), extracts = task == "semantic_extract", reviews = task == "semantic_review", plans = task == "plan";
    const auto* selection = prompt.get("semantic_review_selection");
    const bool covers = selection && selection->find("coverage")->as_bool();
    const auto* graph = plans ? prompt.get("graph_context") : nullptr;
    const auto graph_schema = graph ? graph->str("schema") : "";
    std::string out;
    const auto say = [&](bool when, const char* name) { if (when) out += ai_text(name); };
    const auto profile = [&](std::initializer_list<const char*> names) {
        for (const auto* name : names) if (extracts && semantics.profile == name) return true;
        return false;
    };
    const auto review = [&](std::initializer_list<const char*> names) {
        for (const auto* name : names) if (reviews && semantics.review_profile == name) return true;
        return false;
    };

    say(true, "base");
    if (prompt.get("scored_document"))
        say(true, ends_with(prompt.judgment, "/2") || ends_with(prompt.judgment, "/3") ? "scored_contribution" : "scored_excerpts");
    say(given(prompt, "retained_sources"), "retained_sources");
    if (reviews && selection) {
        say(true, "review_selection");
    } else {
        std::string own(ai_text("task." + task));
        if (visual) own = replace_all(replace_all(own, "retained native evidence", "retained evidence"), "supplied native evidence", "supplied evidence");
        out += own;
    }
    say(plans && given(prompt, "languages"), "language_plan");
    say(visual, "visual_citations");
    if (reviews && (ends_with(semantics.review, "/3") || ends_with(semantics.review, "/4")) &&
        !review({"independent_dimension_checks", "native_quote_checks", "compact_native_quote_checks"})) {
        const std::string grounded(ai_text("grounded_review"));
        out += selection ? replace_all(grounded, "assess every key/index", "assess exactly the selected key/index set") : grounded;
    }
    say(review({"native_quote_checks"}), "native_quote_review");
    if (review({"compact_native_quote_checks"}))
        out += covers ? std::string(ai_text("compact_quote_review"))
                      : replace_all(std::string(ai_text("independent_review")), "Return ghimera.semantic-review/5", "Return ghimera.semantic-review/6");
    say(review({"independent_dimension_checks"}), "independent_review");
    say(reviews && ends_with(semantics.review, "/2"), "factorized_review");
    say(review({"assigned_role_checks", "proposal_date_checks"}), "assigned_role_review");
    say(review({"proposal_date_checks"}), "proposal_date_review");
    say(profile({"explicit_mention_keys", "native_span_keys", "defined_ontology", "graph_bound_native_spans", "reviewed_graph_bound_native_spans"}), "mention_key");
    say(profile({"native_span_keys", "defined_ontology", "graph_bound_native_spans", "reviewed_graph_bound_native_spans"}), "native_span");
    say(profile({"defined_ontology", "graph_bound_native_spans", "reviewed_graph_bound_native_spans"}), "defined_ontology");
    say(extracts && given(prompt, "semantic_graph_contract"), "graph_contract");
    say(profile({"reviewed_graph_bound_native_spans"}), "reviewed_proposals");
    if (graph) {
        say(true, "planning_graph");
        say(graph->has("identity") && !graph->find("identity")->is_null(), "planning_identity");
        say(ends_with(graph_schema, "/2") || ends_with(graph_schema, "/3"), "planning_gaps");
        say(graph->has("resolved") && !graph->find("resolved")->is_null(), "planning_resolved");
        say(ends_with(graph_schema, "/4") || ends_with(graph_schema, "/5"), "planning_refusals");
    }
    say(selection && !covers, "item_selection");
    if (template_ids) {
        say(true, "template_ids");
        say(true, visual ? "template_ids_visual" : "template_ids_native");
    }
    return out + "\nOutput schema: " + json::dump(schema, {.space_after_separator = true});
}

std::string prompt_revision(const PromptInput& prompt, bool template_ids) {
    const auto& task = prompt.task;
    if (prompt.get("scored_document"))
        return "ghimera-scored-document-judgment/" + (prompt.judgment.empty() ? "1" : prompt.judgment.substr(prompt.judgment.rfind('/') + 1));
    if (task == "identity_propose") return "ghimera-identity-propose/1";
    if (task == "identity_review") return "ghimera-identity-review/1";
    const Semantics semantics(prompt);
    if (task == "semantic_extract") return "ghimera-semantic-extraction/" + semantics.schema.substr(semantics.schema.rfind('/') + 1);
    if (task == "semantic_review") return semantics.review_revision();
    if (const auto* graph = task == "plan" ? prompt.get("graph_context") : nullptr) {
        const auto schema = graph->str("schema");
        return "ghimera-graph-planning/" + schema.substr(schema.rfind('/') + 1) + (prompt.reuses_kept_pages ? "+retained-snapshots/1" : "");
    }
    if (prompt.evidence.visual()) return "ghimera-visual-evidence-prompts/1";
    if (task == "grade") return "chimera-collection-grade/2";
    if (given(prompt, "retained_sources")) return "ghimera-retained-research-prompts/1";
    return template_ids ? "chimera-research-prompts/2" : "chimera-research-prompts/1";
}

std::vector<ModelMessage> prompt_messages(const PromptInput& prompt, bool template_ids, const json::Value& schema) {
    return {{"system", system_text(prompt, template_ids, schema)}, {"user", packet_text(prompt)}};
}

}  // namespace ghn::ai
