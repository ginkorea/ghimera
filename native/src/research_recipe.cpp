#include "research_recipe.hpp"

#include <filesystem>
#include <map>
#include <set>

#include "browser_records.hpp"
#include "local_inputs.hpp"
#include "record_json.hpp"
#include "record_shapes.hpp"
#include "refusals.hpp"
#include "search_history.hpp"
#include "runner_pages.hpp"
#include "source_rules.hpp"
#include "url.hpp"

namespace ghn::research {

using record::given;
using strict::refuse;

namespace {

void need(bool holds, const std::string& where, const std::string& why) {
    if (!holds) refuse(where, why);
}

// The shape's own words name the record; a person looks for the place in the file.
template <class Read>
Value placed(const std::string& shape, Read&& read) {
    try {
        return read();
    } catch (const record::RecordError& e) {
        std::string said = e.what();
        if (starts_with(said, shape + ".")) said = said.substr(shape.size() + 1);
        const auto cut = said.find(' ');
        refuse(said.substr(0, cut), cut == std::string::npos ? "is wrong" : said.substr(cut + 1));
    }
}

void check_research(const Value& r) {
    need(!(r.str("source_policy") == "configured_only" && r.find("allowed_hosts")->size() == 0), "research.allowed_hosts", "is needed with source_policy = \"configured_only\"");
    need(r.integer("search_concurrency") <= r.integer("max_queries_per_round"), "research.search_concurrency", "is at most max_queries_per_round");
    const auto allowed = ai::texts_of(*r.find("allowed_hosts")), denied = ai::texts_of(*r.find("denied_hosts"));
    need(static_cast<long long>(allowed.size()) <= r.integer("max_source_hosts"), "research.allowed_hosts", "holds more hosts than max_source_hosts");
    for (const auto* list : {&allowed, &denied})
        for (const auto& host : *list) {
            need(list == &denied || std::find(denied.begin(), denied.end(), host) == denied.end(), "research.denied_hosts", host + " is allowed too");
            ai::Scope one{{host}, {"text/html"}};
            try { one.check(); } catch (const std::invalid_argument& e) { refuse("research", e.what()); }
        }
}

void check_sections(const Recipe& recipe) {
    const auto& r = recipe.record;
    const auto has = [&](const char* name) { return record::given(r, name); };
    const auto* work = recipe.section("model_work");
    const bool keeps = work && record::given(*work, "results");
    if (has("document_judgment")) need(has("journal") && keeps, "document_judgment", "needs [journal] and [model_work.results]");
    need(!work || has("journal"), "model_work", "needs [journal]");
    if (keeps)
        need(4 * ((work->find("results")->integer("max_result_bytes") + 2) / 3) < r.find("journal")->integer("max_record_bytes"), "model_work.results.max_result_bytes",
             "does not fit journal.max_record_bytes once it is encoded");
    if (const auto* scoring = recipe.section("scoring")) need(!record::given(*scoring, "run_encoding_recovery") || has("journal"), "scoring.run_encoding_recovery", "needs [journal]");
    need(!has("source_work") || has("journal"), "source_work", "needs [journal]");
    need(!has("continuation") || has("journal"), "continuation", "needs [journal]");
    if (const auto* recovery = recipe.section("research_recovery")) {
        need(has("journal") && keeps, "research_recovery", "needs [journal] and [model_work.results]");
        // Each form of the table goes on from its own places; a run's records name the form.
        static const std::map<std::string, std::set<std::string>> forms{{"1", {}}, {"2", {"source_completion"}}, {"3", {"model_reconciliation"}}, {"4", {"query_control"}}, {"5", {"source_acquisition"}},
                                                                        {"6", {"query_control", "source_acquisition"}}, {"7", {"source_acquisition", "source_processing"}}};
        const auto schema = recovery->str("schema"), form = schema.substr(schema.rfind('/') + 1);
        for (const char* name : {"source_completion", "model_reconciliation", "query_control", "source_acquisition", "source_processing"}) {
            const bool wanted = forms.at(form).count(name) > 0, there = record::given(*recovery, name);
            need(there == wanted || (there && form == "3" && std::string(name) == "source_completion"), std::string("research_recovery.") + name, (wanted ? "is needed with " : "does not go with ") + schema);
        }
        const bool completion = record::given(*recovery, "source_completion"), acquisition = record::given(*recovery, "source_acquisition"), processing = record::given(*recovery, "source_processing");
        if (completion || acquisition || processing) {
            const auto* sources = recipe.section("source_work");
            need(!has("execution") && sources && record::given(*sources, "frontier"), "research_recovery", "goes on inside a source only one page at a time: with [source_work.frontier] and without [execution]");
            for (const char* name : {"source_completion", "source_acquisition", "source_processing"})
                need(!record::given(*recovery, name) || recovery->find(name)->integer("max_capsule_bytes") < sources->integer("max_store_bytes"),
                     std::string("research_recovery.") + name + ".max_capsule_bytes", "is below source_work.max_store_bytes");
        }
        need(!processing || recipe.scoring.log_vectors, "research_recovery.source_processing", "needs [scoring.run_encoding_recovery]");
        if (record::given(*recovery, "query_control")) {
            const auto* discovery = recipe.section("discovery");
            need(recipe.research().integer("search_concurrency") == 1, "research.search_concurrency", "is 1 with research_recovery.query_control");
            need(!discovery || (discovery->integer("provider_concurrency") == 1 && discovery->str("mode") != "fanout" && !discovery->find("cold_start_fanout")->as_bool()),
                 "discovery", "asks one engine at a time with research_recovery.query_control");
        }
    }
    need(!recipe.reranking || (has("journal") && keeps), "research.reranking", "needs [journal] and [model_work.results]");
    need(!has("search") != !has("discovery"), "", "the recipe holds either [search] or [discovery]");
    need(r.integer("per_host_concurrency") <= r.integer("global_concurrency"), "per_host_concurrency", "is at most global_concurrency");
    const auto agent = r.str("user_agent");
    need(agent.find_first_of("\r\n") == std::string::npos, "user_agent", "is one line");
    need(agent.find(r.find("http")->find("robots")->str("product_token")) != std::string::npos, "http.robots.product_token", "is part of user_agent");
    if (recipe.research().find("require_distinct_reviewer")->as_bool()) recipe.models.require_distinct_reviewer();
    // The graph's trace of a run needs roles and relations of its own.
    if (const auto* graph = recipe.section("graph"); graph && graph->find("enabled")->as_bool()) {
        std::set<std::string> roles;
        for (const auto& role : graph->find("roles")->as_array()) roles.insert(role.str("name"));
        need(roles.count("question") && roles.count("query"), "graph.roles", "holds question and query for a research run");
        for (const auto& [name, source, target] : {std::tuple("question_for", "question", "intent"), std::tuple("query_for", "query", "question"), std::tuple("discovered", "source", "query")}) {
            const auto& relations = graph->find("relations")->as_array();
            const auto found = std::find_if(relations.begin(), relations.end(), [&, wanted = std::string(name)](const auto& one) { return one.str("name") == wanted; });
            const auto lists = [&](const char* key, const std::string& role) { const auto all = ai::texts_of(*found->find(key)); return std::find(all.begin(), all.end(), role) != all.end(); };
            need(found != relations.end() && !found->find("semantic")->as_bool() && lists("source_roles", source) && lists("target_roles", target), "graph.relations",
                 std::string(name) + " leads from " + source + " to " + target + " and is not semantic");
        }
    }
}

// How pages are come by and read, beyond an ordinary request.
void check_sources(const Recipe& recipe) {
    const auto& r = recipe.record;
    const auto* sessions = r.find("source_sessions");
    const auto* transport = recipe.section("transport");
    if (transport) ai::read_transport(*transport);
    if (sessions && sessions->is_array()) ai::read_sessions(*sessions);
    if (const auto* cadence = recipe.section("cadence")) ai::read_cadence(*cadence);
    const auto *documents = recipe.section("document_extraction"), *visuals = recipe.section("visuals"), *feeds = recipe.section("source_feeds"), *tab = recipe.section("human_browser"), *own = recipe.section("local_inputs");
    const auto* sealed = recipe.section("browser");
    if (sealed) browser::sealed_policy(*sealed);
    if (tab) browser::human_policy(*tab);
    if (tab && transport)
        for (const auto& one : tab->find("origins")->as_array())
            need(ai::transport_route(*transport, url_host(one.str("origin"))) == tab->str("declared_route"), "human_browser.declared_route", "is not the route that [transport] gives " + one.str("origin"));
    // A type of page needs what reads it.
    std::set<std::string> read{"text/html", "application/xhtml+xml", "text/csv", "application/json"};
    if (documents) {
        read.insert({"application/pdf", std::string(browser::kDocx)});
        if (given(*documents, "media")) for (const auto& type : ai::texts_of(*documents->find("media")->find("pdf_download_types"))) read.insert(type);
    }
    if (feeds) for (const auto& type : ai::texts_of(*feeds->find("content_types"))) read.insert(type);
    for (const auto& type : ai::texts_of(*recipe.research().find("content_types")))
        need(read.count(type), "research.content_types", type + " needs " + (type == "application/pdf" || type == browser::kDocx ? "[document_extraction]" : "a section that reads it, like [source_feeds]"));
    need(!recipe.section("pdf_transcription") || documents, "pdf_transcription", "needs [document_extraction]");
    need(!own || (documents && own->integer("max_input_bytes") <= documents->integer("max_input_bytes")), "local_inputs", "needs [document_extraction], with a max_input_bytes at least as large");
    if (!visuals) return;
    need(r.find("http")->integer("max_response_bytes") <= visuals->integer("max_image_bytes"), "http.max_response_bytes", "is at most visuals.max_image_bytes");
    if (!sealed) return;
    const auto kinds = ai::texts_of(*sealed->find("resource_types")), types = ai::texts_of(*sealed->find("resource_content_types"));
    need(std::none_of(kinds.begin(), kinds.end(), [](const auto& one) { return one == "image" || one == "media"; }) && std::none_of(types.begin(), types.end(), [](const auto& one) { return starts_with(one, "image/"); }),
         "browser.resource_types", "leaves images and media out when [visuals] chooses the pictures");
}

}  // namespace

const Value* Recipe::section(const char* name) const {
    const auto* found = record.find(name);
    return found && !found->is_null() ? found : nullptr;
}

const Value* Recipe::recovery(const char* name) const {
    const auto* table = section("research_recovery");
    const auto* found = table ? table->find(name) : nullptr;
    return found && !found->is_null() ? found : nullptr;
}

std::pair<std::string, std::string> Recipe::search_identity() const {
    if (const auto* discovery = section("discovery")) return {"discovery", "discovery/1:" + sha256_hex(record::canonical(*discovery))};
    const auto& search = *raw.find("search");
    if (search.str("schema") == "ghimera.corpus-search/1") return {"evidence-corpus", "corpus-search/1:" + ai::record_digest(corpus::read_leads_policy(search, "search").record)};
    return named(search_plan(search).providers.front());
}

Recipe Recipe::read(const Value& raw) {
    refuse_removed_settings(raw);
    if (raw.has("challenges")) refuse("challenges", "this program does not get past a site's human check. Recipes with [challenges] require the Python collector and the selected local gateway. A Python worker alone cannot run that integration.");
    for (const char* name : {"http", "research", "models", "scoring", "extraction"}) need(raw.has(name), name, "is required for a research run");
    auto whole = placed("GhimeraConfig", [&] { return record::read("GhimeraConfig", raw); });
    const auto told = ai::without_nulls(whole);
    strict::Model top(told, "");
    auto collect = ai::read_collect(top);
    if (record::given(whole, "references")) collect.references = ai::read_references(*whole.find("references"));
    collect.research = *whole.find("research");
    collect.record = whole;
    // Read from the file, which may say more than the record keeps, such as credential_env.
    Recipe recipe{raw, whole, std::move(collect), ai::read_model_bindings(*raw.find("models")), ai::read_scoring(*raw.find("scoring")), graph::Recipe(whole), {}, {}, {}};
    if (raw.has("journal")) recipe.journal = journal_policy(*raw.find("journal"));
    const auto& research = recipe.research();
    if (record::given(research, "retained_evidence")) recipe.reuse = corpus::read_reuse_policy(*raw.find("research")->find("retained_evidence"), "research.retained_evidence");
    if (record::given(research, "reranking")) recipe.reranking = corpus::read_research_reranking(*raw.find("research")->find("reranking"), "research.reranking");
    check_research(research);
    ai::check_together(recipe.collect, recipe.models.judge, recipe.scoring);
    check_sections(recipe);
    check_sources(recipe);
    if (const auto* profiles = whole.find("extraction")->find("profiles"))
        for (const auto& profile : profiles->as_array())
            if (profile.has("comments") || profile.has("native_reader")) {
                ai::page_settings(raw);  // check all selector mappings before the first request
                break;
            }
    return recipe;
}

Recipe Recipe::of_record(const Value& record) {
    auto raw = ai::without_nulls(record);
    // The one table that has to say null: names that hold at any date.
    if (record::given(record, "identity_automation")) raw.set("identity_automation", *record.find("identity_automation"));
    return read(raw);
}

Recipe Recipe::load(const std::string& path, long long max_bytes) {
    std::error_code gone;
    const auto size = std::filesystem::file_size(path, gone);
    if (gone) throw std::runtime_error("cannot read " + path);
    if (max_bytes && static_cast<long long>(size) > max_bytes) refuse(path, "is over max_input_bytes");
    return read(toml_to_json(read_file(path)));
}

Value read_request(const Recipe& recipe, const Value& raw) {
    auto request = placed("ResearchRequest", [&] { return record::read("ResearchRequest", raw); });
    const auto intent = request.str("intent");
    need(!py_strip(intent).empty(), "intent", "is empty");
    if (recipe.scoring.by_intent) {
        const auto& encoder = recipe.scoring.encoder;
        const auto most = std::min(encoder.max_text_chars, encoder.max_input_chars);
        need(static_cast<long long>(py_len(intent) + py_len(encoder.text_prefix)) <= most, "intent", "is longer than the encoder takes (" + std::to_string(most) + " characters with its prefix); a question is never cut");
    }
    if (request.has("local_documents")) {
        const auto* policy = recipe.section("local_inputs");
        need(policy, "local_documents", "needs [local_inputs] in the recipe, which says which folders may be read");
        const LocalInputs inputs(*policy);
        for (const auto& one : read_local_documents(*request.find("local_documents"), "local_documents")) need(inputs.permits(one.path), "local_documents", "names a file outside local_inputs.allowed_roots: " + one.path);
    }
    return request;
}

}  // namespace ghn::research
