#include "reply_rules.hpp"

#include <algorithm>
#include <functional>
#include <set>
#include <stdexcept>
#include <vector>

#include "ai_texts.hpp"
#include "evidence.hpp"
#include "record_json.hpp"
#include "reply_shape.hpp"

namespace ghn::ai {

namespace {

void need(bool holds, const char* why) {
    if (!holds) throw std::invalid_argument(why);
}

bool falsy(const json::Value& v) {
    return v.is_null() || ((v.is_array() || v.is_object()) && v.size() == 0) || (v.is_string() && v.as_string().empty());
}

// Fields whose default is written out all the same.
bool always_written(const std::string& key) { return key == "citations" || key == "date"; }

json::Value settle(const json::Value& v, const json::Value& schema, const json::Value& top) {
    if (const auto* ref = schema.find("$ref")) return settle(v, *top.find("$defs")->find(ref->as_string().substr(8)), top);
    for (const auto* key : {"anyOf", "oneOf"})
        if (const auto* options = schema.find(key)) {
            for (const auto& one : options->as_array()) {
                auto alone = one;
                if (const auto* defs = top.find("$defs")) alone.set("$defs", *defs);
                if (shape_fault(v, alone).empty()) return settle(v, one, top);
            }
        }
    if (v.is_array()) {
        auto out = json::Value::array();
        for (const auto& item : v.as_array()) out.push(schema.has("items") ? settle(item, *schema.find("items"), top) : item);
        return out;
    }
    if (v.is_int() && schema.str("type") == "number") return static_cast<double>(v.as_int());
    if (!v.is_object()) return v;
    auto out = json::Value::object();
    const auto* named = schema.find("properties");
    if (!named) return v;
    for (const auto& [key, rule] : named->members()) {
        const auto* given = v.find(key);
        const auto* usual = rule.find("default");
        if (usual && always_written(key)) out.set(key, given ? settle(*given, rule, top) : *usual);
        else if (usual && (!given || falsy(*given) || *given == *usual)) continue;
        else if (given) out.set(key, settle(*given, rule, top));
    }
    return out;
}

const json::Array& list(const json::Value& v, const char* key) {
    static const json::Array none;
    const auto* found = v.find(key);
    return found && found->is_array() ? found->as_array() : none;
}

template <class Key>
bool distinct(const json::Array& items, Key&& key) {
    std::set<std::string> seen;
    return std::all_of(items.begin(), items.end(), [&](const auto& item) { return seen.insert(json::dump(key(item))).second; });
}

void not_blank(const json::Value& v, const char* key, const char* why) { need(!py_strip(v.str(key)).empty(), why); }

void dates_run_forward(const json::Value& v) {
    const auto from = v.str("valid_from"), to = v.str("valid_to");
    need(from.empty() || to.empty() || from <= to, "asserted dates run backwards");
}

void citation_rules(const json::Value& citation) {
    need(citation.integer("end") > citation.integer("start"), "a citation needs a span that is not empty");
    need(visual_citation(citation) == citation.has("visual_anchor"), "an image citation needs its place in the image, and only it");
}

std::string combined(const std::vector<std::string>& verdicts) {
    for (const auto* one : {"unsupported", "ambiguous"})
        if (std::find(verdicts.begin(), verdicts.end(), one) != verdicts.end()) return one;
    return "supported";
}

void review_rules(const json::Value& reply) {
    need(distinct(list(reply, "mentions"), [](const auto& item) { return *item.find("key"); }) &&
             distinct(list(reply, "relations"), [](const auto& item) { return *item.find("index"); }),
         "each proposed item is assessed once");
    const auto assess = [](const json::Value& item) {
        const auto* checks = item.find("checks");
        if (!checks) return;
        std::vector<std::string> verdicts;
        for (const auto& [_, check] : checks->members()) {
            const auto* one = &check;
            if (const auto* asserted = check.find("asserted")) {
                one = check.find("assessment");
                need(asserted->as_bool() == !one->is_null(), "asserted dates are assessed, and only they");
                if (one->is_null()) continue;
            }
            not_blank(*one, "reason", "a check gives its reason");
            verdicts.push_back(one->str("verdict"));
        }
        need(!item.has("verdict") || item.str("verdict") == combined(verdicts), "a verdict matches its checks");
    };
    for (const auto* key : {"mentions", "relations"})
        for (const auto& item : list(reply, key)) assess(item);
    const auto& findings = list(reply, "coverage_findings");
    for (const auto& finding : findings) {
        if (finding.str("kind") == "mention") not_blank(finding, "surface", "a witness is not blank");
        for (const auto* key : {"source", "target", "evidence"})
            if (const auto* witness = finding.find(key); witness && witness->has("surface")) not_blank(*witness, "surface", "a witness is not blank");
    }
    if (reply.str("schema") != "ghimera.semantic-review/3") return;
    need((reply.str("coverage") == "incomplete") == !findings.empty(), "incomplete coverage names what is missing, and only it");
    need(distinct(findings, [](const auto& item) { return json::Value(sorted_json(item)); }), "what is missing is named once");
}

void proposal_rules(const json::Value& reply) {
    const auto& mentions = list(reply, "mentions");
    need(distinct(mentions, [](const auto& item) { return *item.find("key"); }), "mention keys are distinct");
    std::set<std::string> keys;
    for (const auto& mention : mentions) {
        not_blank(mention, "surface", "a mention is not blank");
        keys.insert(mention.str("key"));
    }
    for (const auto& relation : list(reply, "relations")) {
        need(keys.contains(relation.str("source")) && keys.contains(relation.str("target")), "a relation joins mentions of the same reply");
        need(distinct(list(relation, "citation_ids"), [](const auto& id) { return id; }), "a relation's citations are distinct");
        dates_run_forward(relation);
    }
}

}  // namespace

json::Value settle_reply(const std::string& type, const json::Value& reply, const json::Value& call) {
    if (type == "DocumentReading") {
        auto reading = PageReading::from(reply);
        for (const auto* text : {&reading.reason, &reading.kind, &reading.publisher, &reading.language})
            need(!py_strip(*text).empty(), "a reading's reason, kind, publisher and language are not blank");
        reading.call = call;
        return reading.json();
    }
    const auto& shape = reply_schema(type == "ResearchPlan" ? "ResearchPlan+graph" : type);
    auto out = settle(reply, shape, shape);
    if (type == "ResearchPlan") {
        for (const auto& query : list(out, "queries"))
            need(distinct(list(query, "graph_refs"), [](const auto& ref) { return ref; }), "a query names each graph entry once");
    } else if (type == "Assessment") {
        for (const auto& item : list(out, "coverage")) {
            need(item.str("status") == "unresolved" || !list(item, "citations").empty(), "an answered or contradicted question cites its evidence");
            for (const auto& citation : list(item, "citations")) citation_rules(citation);
        }
    } else if (type == "AnswerDraft") {
        for (const auto& claim : list(out, "claims"))
            for (const auto& citation : list(claim, "citations")) citation_rules(citation);
    } else if (type == "SemanticProposal") {
        proposal_rules(out);
    } else if (type == "IdentityProposal") {
        for (const auto& one : list(out, "hypotheses")) dates_run_forward(one);
    } else if (type.find("SemanticReview") != std::string::npos) {
        review_rules(out);
    }
    // model_call stands where the Python core's record has it: first in the research records, after
    // coverage_reason in the reviews that grew out of the first one, last in the others.
    auto& members = out.members();
    size_t at = members.size();
    if (type == "ResearchPlan" || type == "Assessment" || type == "AnswerDraft" || type == "AnswerReview" || type == "Grade") at = 0;
    if (type == "FactorizedSemanticReview" || type == "GroundedSemanticReview")
        at = static_cast<size_t>(std::find_if(members.begin(), members.end(), [](const auto& m) { return m.first == "coverage_reason"; }) - members.begin()) + 1;
    members.insert(members.begin() + static_cast<long>(at), {"model_call", call});
    return out;
}

}  // namespace ghn::ai
