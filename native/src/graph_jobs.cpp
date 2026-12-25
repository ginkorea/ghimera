#include "graph_jobs.hpp"

#include <algorithm>
#include <map>

#include "ai_client.hpp"
#include "spec.hpp"
#include "util.hpp"

namespace ghn::graph {

Recipe::Recipe(const Value& raw) {
    const auto need = [](bool holds, const char* rule) { if (!holds) throw SpecError(rule); };
    const auto section = [&](const char* name, const char* type) { return has(raw, name) ? record(type, at(raw, name), name) : Value(); };
    graph = section("graph", "Graph");
    semantics = section("semantics", "Semantics");
    identity_automation = section("identity_automation", "IdentityAutomation");
    if (has(raw, "models")) models = ai::read_model_bindings(at(raw, "models"));
    model_work = section("model_work", "ModelWork");
    scoring = at(raw, "scoring");
    const Value& research = at(raw, "research");
    if (has(research, "graph_context")) planning = record("GraphPlanning", at(research, "graph_context"), "research.graph_context");
    max_model_input_chars = num(research, "max_model_input_chars");
    retained_evidence = has(research, "retained_evidence");

    std::map<std::string, const Value*> rules;
    for (const auto& r : list(graph, "relations")) rules[str(r, "name")] = &r;
    std::vector<std::string> roles;
    for (const auto& r : list(graph, "roles")) roles.push_back(str(r, "name"));
    const auto entities = strings(semantics, "entity_roles");
    const bool on = has(graph, "enabled") && at(graph, "enabled").as_bool();
    if (!identity_automation.is_null()) {
        const auto wanted = strings(identity_automation, "roles");
        need(on && has(graph, "identity_resolution") && !semantics.is_null() && models && has(raw, "journal") && has(model_work, "results") &&
                 subset(wanted, strings(at(graph, "identity_resolution"), "roles")) && subset(wanted, entities),
             "identity automation requires bounded source semantics, graph resolution and retained native model work");
        const Value &proposer = service(str(identity_automation, "proposer_role")), &reviewer = service("reviewer");
        const auto same = [&](const char* a, const char* b) { return at(proposer, a) == at(reviewer, a) && at(proposer, b) == at(reviewer, b); };
        need(!at(identity_automation, "require_distinct_models").as_bool() || (!same("model_id", "revision") && !same("endpoint", "served_model")),
             "identity review requires its explicitly distinct configured model");
    }
    need(model_work.is_null() || has(raw, "journal"), "model work needs a durable journal");
    if (!planning.is_null()) {
        const auto seen = strings(planning, "entity_roles"), followed = strings(planning, "relation_rules");
        need(on && !semantics.is_null() && subset(seen, entities) && subset(followed, strings(semantics, "relation_rules")), "graph planning requires its configured extraction ontology");
        for (const auto& name : followed)
            if (const auto r = rules.find(name); r != rules.end())
                need(subset(strings(*r->second, "source_roles"), seen) && subset(strings(*r->second, "target_roles"), seen), "graph planning relations require all endpoint roles");
        if (str(planning, "schema") == "ghimera.graph-planning/5")
            need(!identity_automation.is_null() && at(planning, "resolved_as_of") == at(identity_automation, "as_of") &&
                     subset(strings(at(graph, "identity_resolution"), "roles"), seen),
                 "resolved planning requires the exact identity automation temporal policy");
    }
    if (semantics.is_null()) return;
    const bool researching = !research.is_null();
    const char version = planning.is_null() ? '0' : str(planning, "schema").back();
    if (has(semantics, "window_selection")) {
        need(str(scoring, "reference_source") == "intent", "intent-ranked semantics requires native intent scoring");
        need(!researching || num(planning, "max_gaps") > 0, "ranked semantic research requires explicit planning omission gaps");
    }
    need(!has(semantics, "failure") || !researching || version >= '4', "failure continuation requires explicit graph-planning/4 gaps");
    need(on && at(graph, "capture_semantics").as_bool() && models, "semantic extraction requires enabled semantic graph and bound models");
    need(subset(entities, roles), "semantic extraction requires explicit entity roles");
    for (const char* own : {"intent", "source", "document", "question", "query"}) need(!contains(entities, own), "semantic extraction requires explicit entity roles");
    const auto claims = [&](const std::string& name) { return rules.count(name) && at(*rules[name], "semantic").as_bool(); };
    const auto& mention = str(semantics, "mention_rule");
    need(claims(mention) && contains(strings(*rules[mention], "source_roles"), "document") && subset(entities, strings(*rules[mention], "target_roles")),
         "semantic mention rule must bind documents to configured entities");
    for (const auto& name : strings(semantics, "relation_rules"))
        need(claims(name) && subset(strings(*rules[name], "source_roles"), entities) && subset(strings(*rules[name], "target_roles"), entities), "semantic relations require the configured entity ontology");
    const Value& extractor = service(str(semantics, "model_role"));
    const auto fits = [&](const Value& s) { return num(semantics, "window_chars") <= std::min(num(at(s, "context"), "max_chars"), num(at(s, "context"), "window_chars")); };
    need(fits(extractor), "semantic window exceeds the bound model's native context");
    if (const Value& check = at(semantics, "verification"); !check.is_null()) {
        const Value& reviewer = service(str(check, "model_role"));
        const auto& profile = str(check, "prompt_profile");
        need(profile.empty() || profile == "assigned_role_checks" || str(reviewer, "response_format") == "json_schema", "proposal date checks require provider json_schema responses");
        need(str(reviewer, "model_id") != str(extractor, "model_id"), "semantic verification requires a distinct declared model");
        need(fits(reviewer), "semantic window exceeds the verifier's native context");
        need(version != '1', "verified semantic planning requires graph-planning/2 or /3 gap reporting");
    }
}

const ai::ModelService& Recipe::model(const std::string& role) const {
    if (!models) throw Refused("adapter_contract", "the recipe binds no model to " + role);
    return models->role(role);
}

RunLog::RunLog(const Array& rows) {
    for (size_t i = 0; i < rows.size(); ++i)
        if (num(rows[i], "sequence") != static_cast<long long>(i)) throw SpecError("a run's log must be contiguous");
    own_ = std::make_shared<ai::MemoryLog>(nullptr, rows);
    log_ = own_.get();
}
RunLog::RunLog(ai::StepLog& log, ModelLog* models) : log_(&log), models_(models) {}

const Array& RunLog::rows() const {
    const auto all = log_->rows();
    for (size_t i = rows_.size(); i < all.size(); ++i) rows_.push_back(record("Row", *all[i], "row " + std::to_string(i)));
    return rows_;
}

const Value& RunLog::add(const std::string& event, Value fields) {
    fields.set("sequence", 0);  // the log gives it its place
    fields.set("event", event);
    const auto place = static_cast<size_t>(log_->append(record("Row", fields, event)));
    return rows()[place];
}

ModelLog& RunLog::models(const Recipe& recipe) {
    if (!models_) own_models_ = std::make_shared<ModelLog>(*log_, object({{"model_work", recipe.model_work}})), models_ = own_models_.get();
    return *models_;
}

void check_size(const Recipe& recipe, const ai::ModelService& service, const ModelJob& job) {
    ai::model_request(service, ai::prompt_messages(job.prompt, service.template_ids, job.schema), job.schema, job.prompt.task, recipe.max_model_input_chars);
}

Value ask(AiModel& model, const ai::ModelService& service, const ModelJob& job) {
    const Value reply = ai::AiRole(service, model).invoke(job.prompt, job.reply, &job.schema);
    if (!(at(at(reply, "model_call"), "service") == service.record)) throw CallRefused("adapter_contract", "another model answered than the recipe names", {});
    return reply;
}

Value logged_call(const Recipe& recipe, RunLog& log, const std::string& phase, const Value& service, const Value& url, const Array& records, const Value& values,
                  const std::function<Value()>& call) {
    if (recipe.model_work.is_null()) return call();
    return log.models(recipe).record({.phase = phase, .model = model_identity(service), .request = port_input(records, values), .url = url.is_string() ? url.as_string() : ""}, call);
}

Value model_identity(const Value& service) { return object({{"model_id", at(service, "model_id")}, {"revision", at(service, "revision")}, {"location", "self_hosted"}}); }

}  // namespace ghn::graph
