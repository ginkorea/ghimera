#include "ai_texts.hpp"

#include <map>
#include <stdexcept>

namespace ghn::ai {

namespace {

#include "ai_texts.inc"

json::Value& part(json::Value& parent, const std::string& name) {
    auto* found = parent.find(name);
    if (!found || !found->is_object()) throw std::logic_error("the review schema has no " + name);
    return *found;
}

}  // namespace

const std::vector<AiData>& ai_texts() {
    static const std::vector<AiData> all(std::begin(kAiTexts), std::end(kAiTexts));
    return all;
}

const std::vector<AiData>& reply_schemas() {
    static const std::vector<AiData> all(std::begin(kReplyShapes), std::end(kReplyShapes));
    return all;
}

const std::vector<std::pair<std::string, std::string>>& ai_text_sources() {
    static const std::vector<std::pair<std::string, std::string>> all = [] {
        std::vector<std::pair<std::string, std::string>> out;
        for (const auto& [name, digest] : kAiSources) out.emplace_back(name, digest);
        return out;
    }();
    return all;
}

std::string_view ai_text(const std::string& name) {
    for (const auto& one : ai_texts())
        if (one.name == name) return one.text;
    throw std::out_of_range("no instruction text " + name);
}

const json::Value& reply_schema(std::string_view name) {
    static const std::map<std::string, json::Value> all = [] {
        std::map<std::string, json::Value> out;
        for (const auto& one : reply_schemas()) out.emplace(one.name, json::parse(std::string(one.text)));
        return out;
    }();
    const auto found = all.find(std::string(name));
    if (found == all.end()) throw std::out_of_range("no reply schema " + std::string(name));
    return found->second;
}

json::Value review_part_schema(json::Value schema, const json::Value& selection, long long max_findings,
                               const json::Value* proposal, const std::vector<std::string>& quote_ids) {
    auto& properties = part(schema, "properties");
    auto& definitions = part(schema, "$defs");
    const bool coverage = selection.find("coverage")->as_bool(), checks_only = definitions.has("IndependentMentionAssessment");
    const std::string mention = checks_only ? "IndependentMentionAssessment" : "FactorizedMentionAssessment";
    const std::string relation = checks_only ? "IndependentRelationAssessment" : "GroundedRelationAssessment";
    const auto& keys = *selection.find("mention_keys");
    const auto& indices = *selection.find("relation_indices");
    for (const auto& [name, chosen] : {std::pair{"mentions", &keys}, std::pair{"relations", &indices}}) {
        auto& field = part(properties, name);
        field.set("minItems", chosen->size());
        field.set("maxItems", chosen->size());
    }
    part(properties, "coverage_findings").set("maxItems", coverage ? max_findings : 0);
    if (!coverage) part(properties, "coverage").set("enum", json::Array{"uncertain"});
    if (keys.size()) part(part(part(definitions, mention), "properties"), "key").set("enum", keys);
    if (indices.size()) part(part(part(definitions, relation), "properties"), "index").set("enum", indices);
    if (proposal && indices.size()) {
        json::Array variants;
        for (const auto& index : indices.as_array()) {
            const auto& original = proposal->find("relations")->as_array().at(static_cast<size_t>(index.as_int()));
            const bool asserted = !original.str("valid_from").empty() || !original.str("valid_to").empty();
            auto one = part(definitions, relation), checks = part(definitions, "GroundedRelationChecks"), dates = part(definitions, "DateAssertionCheck");
            auto& number = part(part(one, "properties"), "index");
            number.erase("enum");
            number.set("const", index);
            part(part(dates, "properties"), "asserted").set("const", asserted);
            auto assessment = json::Value::object();
            asserted ? assessment.set("$ref", "#/$defs/SemanticCheck") : assessment.set("type", "null");
            part(dates, "properties").set("assessment", assessment);
            part(checks, "properties").set("validity", dates);
            part(one, "properties").set("checks", checks);
            variants.push_back(one);
        }
        auto either = json::Value::object();
        if (variants.size() > 1) either.set("anyOf", variants);
        part(properties, "relations").set("items", variants.size() == 1 ? variants[0] : either);
    }
    if (!quote_ids.empty()) {
        json::Array ids(quote_ids.begin(), quote_ids.end());
        part(part(part(definitions, "NativeQuoteReference"), "properties"), "quote_id").set("enum", ids);
    }
    return schema;
}

}  // namespace ghn::ai
