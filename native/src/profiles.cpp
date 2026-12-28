#include "profiles.hpp"
#include "watch_format.hpp"
#include "delegation.hpp"
#include "extraction_review.hpp"

#include <filesystem>
#include <iostream>
#include <set>
#include "profile_reader.hpp"
#include "registry.hpp"
#include "recipe_policy.hpp"
#include "record_json.hpp"
#include "running_api.hpp"
#include "rx.hpp"
#include "strict.hpp"
#include "url.hpp"

namespace ghn::profiles {
namespace {
using ai::fields;
using strict::Model;
using strict::refuse;

void name(const std::string& id, const std::string& path) {
    static const Regex valid(R"(\A[A-Za-z0-9][A-Za-z0-9_.-]{0,95}\z)");
    if (!valid.search(id)) refuse(path, "expected a short API identifier");
}

const Value& table(const Value* value, std::string_view path) {
    if (!value || !value->is_object()) refuse(std::string(path), "expected a table");
    return *value;
}

Value settings(Model& model, const std::string& key) {
    auto raw = model.get(key);
    return raw ? table(raw, model.where() + "." + key) : Value::object();
}

// A research page is read by RunnerPages. Its host mapping has a single
// selector per field. Reject unsupported access requirements before admission.
Value research_plan(Model& model, const Spec& spec, json::Array& inputs) {
    auto seeds = Value::array(), profiles = Value::array(), hosts = Value::array();
    std::set<std::string> seen;
    for (size_t i = 0; i < spec.sites.size(); ++i) {
        const auto& site = spec.sites[i];
        const auto where = model.where() + "." + site.site_id;
        auto& raw = inputs.at(i);
        raw.erase("site_id");
        ai::validate_reader(site, raw, where);
        bool shared = site.discovery_depth || raw.has("robots") || site.conversation.has_value() || !site.follow.empty() || !site.stop.empty() ||
                      !site.paginate.empty() || site.max_links_per_page || !site.document_config_sha256.empty() || raw.has("media");
        for (const auto& seed : site.seeds) {
            shared |= seed.kind != "item";
            seeds.push(seed.url);
        }
        auto mapping = fields({{"profile_id", site.site_id}});
        const std::map<std::string, std::string> selectors{
            {"title", "title"}, {"author", "byline"}, {"published", "date"}, {"body", "body"}};
        if (auto extraction = raw.find("extraction"))
            for (const auto& [key, values] : extraction->members()) {
                if (key == "timezone" || key == "language" || key == "drop") {
                    shared = true;
                    continue;
                }
                if (!selectors.contains(key) || values.size() == 0)
                    refuse(where + ".extraction." + key, "expected body, title, author, published, timezone, language or drop");
                shared |= values.size() > 1;
                mapping.set(selectors.at(key), values.as_array().front());
            }
        if (mapping.str("body").empty()) mapping.set("body", "body");
        if (auto comments = raw.find("comments")) mapping.set("comments", *comments);
        if (shared) mapping.set("native_reader", fields({{"source", spec.record_source}, {"site", raw}}));
        for (const auto& host : site.hosts) {
            if (host.starts_with('.') || !seen.insert(host).second)
                refuse(where, "each research host must be exact and belong to one site");
            mapping.set("host", host);
            profiles.push(mapping);
            hosts.push(host);
        }
    }
    const auto intent = model.str("intent", "", true);
    if (py_strip(intent).empty()) refuse(model.where(), "research requires an objective");
    model.strs("languages");
    return fields({{"request", fields({{"intent", intent}, {"languages", *model.out().find("languages")}, {"seeds", seeds}})},
                   {"profiles", profiles}, {"hosts", hosts}});
}

Plan plan(const std::string& id, const Value& raw, const Value& definitions) {
    Model model(raw, "profiles." + id);
    name(id, model.where());
    Plan out;
    out.enabled = model.boolean("enabled", true);
    out.mode = model.literal("mode", "", {"standing", "mission", "research"}, true);
    auto recipe = settings(model, "options");
    for (auto key : {"sites", "route", "tor", "user_agent", "watch_id", "title", "schedule", "record_source"})
        if (recipe.has(key)) refuse(model.where() + ".options." + key, "belongs in the profile or the site");
    const bool inherit_format = !recipe.has("schema");
    if (inherit_format) recipe.set("schema", "ghimera.watch/2");
    recipe.set("watch_id", model.str("watch_id", id));
    recipe.set("title", model.str("title", id));
    recipe.set("record_source", model.str("record_source", "", true));
    recipe.set("schedule", out.mode == "standing" ? model.str("schedule", "", true) : "0 0 * * *");
    const auto overrides = settings(model, "overrides");
    if (out.mode == "research" && (overrides.size() || recipe.size() != 5))
        refuse(model.where(), "research uses service settings and its own limits");
    auto sites = Value::array();
    out.sites = Value::object();
    for (const auto& key : model.strs("sites")) {
        const auto path = model.where() + ".sites." + key;
        auto site = table(definitions.find(key), path);
        if (site.has("site_id")) refuse(path, "site_id is the site table name");
        if (inherit_format && site.has("collector")) recipe.set("schema", watch_format::schema);
        out.sites.set(key, ai::content_digest_of(site));
        site.set("site_id", key);
        if (const auto* patch = overrides.find(key)) {
            // Check the unmodified ceilings too. A smaller patch must not mask an invalid definition.
            Model original(site, path);
            original.integer("max_pages_per_run", 3, 1, 200);
            original.integer("max_items_per_run", 60, 1, 5000);
            Model limits(*patch, model.where() + ".overrides." + key);
            for (auto [field, fallback] : {std::pair{"max_pages_per_run", 3}, {"max_items_per_run", 60}})
                if (limits.get(field)) site.set(field, limits.integer(field, 0, 1, site.has(field) ? site.integer(field) : fallback));
            limits.finish();
        }
        sites.push(site);
    }
    for (const auto& [key, _] : overrides.members())
        if (!out.sites.has(key)) refuse(model.where() + ".overrides." + key, "site is not selected");
    recipe.set("sites", std::move(sites));
    if (recipe.str("schema") == watch_format::schema) {
        auto expanded = watch_format::expand(recipe);
        out.spec = spec_from_value(expanded);
        watch_format::check_collectors(recipe, out.spec);
        recipe = std::move(expanded);
    } else {
        out.spec = spec_from_value(recipe);
    }
    out.limits = Value::object();
    if (out.mode != "standing") {
        Model limits(table(model.get("limits"), model.where() + ".limits"), model.where() + ".limits");
        if (out.mode == "mission") {
            limits.integer("max_requests", 0, 1, 10000);
            const auto seconds = limits.integer("max_seconds", 0, 1, 86400);
            if (limits.get("source_ready_delay_ms"))
                limits.integer("source_ready_delay_ms", 0, 0, max_source_ready_delay_ms(seconds));
        } else {
            if (recipe.has("duplicates"))
                refuse(model.where(), "use the research evidence policy or a separate collection profile for duplicates");
            out.research = research_plan(model, out.spec, recipe.find("sites")->as_array());
            if (model.get("delegation")) {
                const auto id = model.str("delegation", "", true);
                name(id, model.where() + ".delegation");
                out.research.set("delegation", id);
            }
            for (auto key : {"max_pages_per_round", "max_queries_per_round", "max_questions"})
                limits.integer(key, 0, 1, 10000);
        }
        limits.finish();
        out.limits = limits.out();
    }
    model.finish();
    out.revision = ai::content_digest_of(fields({{"id", id}, {"plan", out.summary()}, {"research", out.research}}));
    return out;
}

Value rule(const std::string& target, const Value& raw, const Catalog& catalog) {
    Model m(raw, "triggers." + target);
    const auto watch = m.str("watch", "", true), site = m.str("site", "", true);
    if (!catalog.plans.contains(watch) || catalog.plans.at(watch).mode != "standing" || !catalog.plans.at(watch).sites.has(site))
        refuse(m.where(), "source must be a standing profile containing the named site");
    if (!catalog.plans.contains(target) || catalog.plans.at(target).mode == "standing")
        refuse(m.where(), "target must be a bounded or research profile");
    for (const auto& route : catalog.plans.at(target).spec.sites) {
        if (route.hosts.empty() || route.grounding) refuse(m.where(), "trigger targets need a fixed site scope");
        for (const auto& seed : route.seeds)
            if (seed.elsewhere) refuse(m.where(), "automatic collection cannot admit new hosts");
    }
    if (m.boolean("enabled", false) && (!catalog.plans.at(target).enabled || !catalog.plans.at(watch).enabled))
        refuse(m.where(), "disable this trigger before disabling a source or target");
    m.literal("change", "changed", {"new", "changed", "withdrawn"});
    m.integer("max_active", 1, 1, 1000);
    m.integer("max_launches", 0, 1, 1000000);
    m.integer("cooldown_seconds", 0, 0, 31536000);
    m.integer("expires_at", 0, 1, 253402300799LL);
    const auto approval = m.str("approval", "");
    if (!approval.empty() && !Regex(R"(\A[0-9a-f]{64}\z)").search(approval))
        refuse(m.where(), "approval must be the reviewed SHA-256 fingerprint");
    m.finish();
    return m.out();
}
}  // namespace

Value Plan::summary() const {
    auto view = fields({{"mode", mode}, {"revision", revision}, {"spec_sha256", spec.digest}, {"watch_id", spec.watch_id},
                   {"record_source", spec.record_source}, {"sites", sites}, {"limits", limits}});
    if (!enabled) view.set("enabled", false);
    if (mode == "standing") {
        view.set("schedule", spec.schedule);
        view.set("schedule_timezone", spec.schedule_timezone);
    }
    auto routes = Value::object();
    for (const auto& site : spec.sites) {
        auto readers = Value::array(), abilities = Value::array();
        for (const auto& seed : site.seeds) readers.push(seed.kind);
        for (const auto* ability : plan_abilities(site).ordered)
            if (mode == "standing" || ability->id != Ability::revisit) abilities.push(ability->name);
        auto route = fields({{"readers", readers}, {"abilities", abilities}});
        if (mode != "research") {
            for (const auto& seed : site.seeds)
                if (seed.kind == "artifact") {
                    route.set("artifact", seed.artifact);
                    const bool reference = seed.artifact.has("size");
                    route.set("original_store", reference ? "GHIMERA_ARTIFACT_STORE" : "raw_store");
                    route.set("delivery", reference ? "verified_reference" : "full_original");
                    route.set("projection", "selected_locations");
                }
            route.set("max_pages_per_run", site.max_pages_per_run);
            route.set("max_items_per_run", site.max_items_per_run);
        }
        routes.set(site.site_id, route);
    }
    view.set("routes", routes);
    return view;
}

Value Catalog::preview() const {
    auto profiles = Value::object();
    for (const auto& [id, plan] : plans) profiles.set(id, plan.summary());
    auto view = fields({{"schema", "ghimera.profile-preview/1"}, {"profiles", profiles}, {"triggers", rules}});
    if (delegations.size()) view.set("delegations", delegations);
    return view;
}

Catalog compile(const Value& document) {
    Model top(document, "catalog");
    top.literal("schema", "", {"ghimera.profiles/1"}, true);
    const auto& definitions = table(top.get("sites"), "sites");
    const auto& profiles = table(top.get("profiles"), "profiles");
    const bool retire = top.boolean("retire_all", false);
    if (retire != (profiles.size() == 0))
        refuse("profiles", "an empty catalog requires retire_all=true, otherwise select at least one profile");
    Catalog catalog;
    catalog.document = document;
    catalog.revision = ai::content_digest_of(document);
    auto resolved = definitions;
    const auto templates = settings(top, "templates");
    for (const auto& [id, pattern] : templates.members()) {
        name(id, "templates");
        const auto& fields = table(&pattern, "templates." + id);
        for (const auto& [field, value] : fields.members())
            if (field != "extraction" || !value.is_object())
                refuse("templates." + id, "only extraction settings may be inherited");
    }
    std::set<std::string> applied, disabled;
    for (auto& [id, site] : resolved.members()) {
        if (!site.is_object()) refuse("sites." + id, "expected a table");
        if (const auto* enabled = site.find("enabled")) {
            if (!enabled->is_bool()) refuse("sites." + id + ".enabled", "expected true or false");
            if (!enabled->as_bool()) disabled.insert(id);
            site.erase("enabled");
        }
        if (!site.has("template")) continue;
        const auto key = site.str("template");
        const auto* pattern = templates.find(key);
        if (!pattern || !pattern->has("extraction")) refuse("sites." + id + ".template", "select a named extraction template");
        auto extraction = *pattern->find("extraction");
        const std::string overrides = site.has("pages") ? "pages" : "extraction";
        if (site.has(overrides))
            for (const auto& [field, value] : table(site.find(overrides), "sites." + id + "." + overrides).members())
                extraction.set(field, value);
        site.set(overrides, std::move(extraction));
        site.erase("template");
        applied.insert(key);
    }
    for (const auto& [id, _] : templates.members())
        if (!applied.contains(id)) refuse("templates." + id, "select this template in a site");
    const auto defaults = settings(top, "defaults");
    for (const auto& [key, value] : defaults.members()) {
        if (key != "max_pages_per_run" && key != "max_items_per_run")
            refuse("defaults." + key, "only page and item ceilings may be shared");
        if (!value.is_int() || value.as_int() < 1 || value.as_int() > (key == "max_pages_per_run" ? 200 : 5000))
            refuse("defaults." + key, "invalid limit");
        for (auto& [id, site] : resolved.members()) {
            if (!site.is_object()) refuse("sites." + id, "expected a table");
            if (!site.has(key)) site.set(key, value);
            else if (site.integer(key) > value.as_int()) refuse("sites." + id + "." + key, "exceeds the shared ceiling");
        }
    }
    for (const auto& [id, raw] : profiles.members()) {
        auto compiled = plan(id, raw, resolved);
        for (const auto& site : disabled)
            if (compiled.sites.has(site)) {
                compiled.enabled = false;
                compiled.revision = ai::content_digest_of(fields({{"disabled_by", site}, {"revision", compiled.revision}}));
            }
        catalog.plans.emplace(id, std::move(compiled));
    }
    for (const auto& [id, _] : definitions.members()) {
        bool used = false;
        for (const auto& [key, plan] : catalog.plans) used |= plan.sites.has(id);
        if (!used) refuse("sites." + id, "select the site in a profile to validate it");
    }
    if (auto triggers = top.get("triggers"))
        for (const auto& [id, raw] : table(triggers, "triggers").members()) catalog.rules.set(id, rule(id, raw, catalog));
    if (auto bindings = top.get("delegations"))
        for (const auto& [id, raw] : table(bindings, "delegations").members()) {
            name(id, "delegations");
            catalog.delegations.set(id, delegation::validate(catalog, id, raw));
        }
    for (const auto& [id, plan] : catalog.plans) {
        if (!plan.research.has("delegation")) continue;
        const auto* binding = catalog.delegations.find(plan.research.str("delegation"));
        if (!binding || binding->str("caller") != id)
            refuse("profiles." + id + ".delegation", "select a binding for this caller");
        if (catalog.rules.has(id))
            refuse("triggers." + id, "a triggered profile cannot launch a second mission");
    }
    top.finish();
    return catalog;
}

// Site identity, navigation and access cannot be changed underneath saved cursors.
// Selector and budget edits are safe after invalidating the old HTTP validators.
bool compatible(const Spec& before, const Spec& after) {
    if (before.owner() != after.owner()) return false;
    if (standing_revision_allowed(before, after)) return true;
    auto stripped = [](const Spec& spec) {
        auto routes = *spec.canonical_value.find("sites");
        for (auto& site : routes.as_array())
            for (auto key : {"extraction", "max_items_per_run", "max_pages_per_run"}) site.erase(key);
        return routes;
    };
    return before.same_page_identities(after) && before.stream_shards == after.stream_shards &&
           stripped(before) == stripped(after);
}

Value changes(const Catalog& before, const Catalog& after) {
    auto result = Value::object();
    for (const auto& [id, old] : before.plans)
        if (!after.plans.contains(id)) result.set(id, "retire");
    for (const auto& [id, plan] : after.plans) {
        const auto prior = before.plans.find(id);
        if (prior == before.plans.end()) result.set(id, "add");
        else if (prior->second.revision != plan.revision) {
            const auto& old = prior->second;
            result.set(id, !plan.enabled ? "disable" : !old.enabled ? "enable" :
                old.mode != plan.mode || old.spec.owner() != plan.spec.owner() ? "fresh_identity_required" :
                plan.mode == "standing" && !compatible(old.spec, plan.spec) ? "backfill_required" : "revise");
        }
    }
    return result;
}

Catalog installed(const std::string& directory) {
    if (directory.empty()) return {};
    const auto path = directory + "/profiles/catalog.";
    const bool toml = std::filesystem::exists(path + "toml"), json = std::filesystem::exists(path + "json");
    if (toml && json) throw SpecError("install only one profiles/catalog.toml or profiles/catalog.json");
    if (!toml && !json) return {};
    return compile(read(path + (toml ? "toml" : "json")));
}

Value migrate(const Value& written) {
    const auto spec = spec_from_value(written);
    const auto watch = watch_format::expand(written);
    auto definitions = Value::object(), names = Value::array(), options = watch;
    for (auto site : watch.find("sites")->as_array()) {
        const auto id = site.str("site_id");
        names.push(id);
        site.erase("site_id");
        for (auto key : {"route", "tor", "user_agent"})
            if (auto value = watch.find(key); value && !site.has(key) && (std::string(key) != "tor" || site.str("route") == "tor"))
                site.set(key, *value);
        definitions.set(id, site);
    }
    for (const auto* key : {"sites", "route", "tor", "user_agent"}) options.erase(key);
    auto profile = fields({{"mode", "standing"}, {"sites", names}});
    for (auto key : {"watch_id", "title", "record_source", "schedule"}) {
        profile.set(key, *watch.find(key));
        options.erase(key);
    }
    profile.set("options", options);
    auto out = fields({{"schema", "ghimera.profiles/1"}, {"sites", definitions}, {"profiles", fields({{"watch", profile}})}});
    if (compile(out).plans.at("watch").spec.digest != spec.digest) refuse("migration", "would change the recipe");
    return out;
}

Value read(const std::string& path) {
    const auto input = read_file(path);
    const auto first = input.find_first_not_of(" \t\r\n");
    return first != std::string::npos && input[first] == '{'
        ? json::parse(input) : toml_to_json(input);
}

Value starter(const std::string& id, const std::string& url, const std::string& kind, const std::string& source) {
    if (!is_authored_http_url(url)) refuse("profiles init", "enter a credential-free HTTP or HTTPS seed");
    if (kind != "item" && kind != "list" && kind != "feed" && kind != "sitemap")
        refuse("profiles init", "for custom mappings start from a reader example or migrate an existing watch");
    const auto host = url_host(url);
    auto site = fields({{"hosts", json::Array{host}}, {"seeds", json::Array{fields({{"url", url}, {"kind", kind}})}}});
    if (kind != "item") site.set("follow", json::Array{R"(^https?://)"});
    auto watch = fields({{"mode", "standing"}, {"sites", json::Array{id}}, {"record_source", source}, {"schedule", "0 * * * *"}});
    auto draft = fields({{"schema", "ghimera.profiles/1"}, {"sites", fields({{id, site}})}, {"profiles", fields({{"monitor", watch}})}});
    compile(draft);
    return draft;
}

Value command(const std::vector<std::string>& args) {
    if (!args.empty() && args[0] == "convert-watch") {
        if (args.size() != 4 || args[2] != "--out") refuse("profiles convert-watch", "use ORIGINAL.toml --out COPY.toml");
        return watch_format::convert(args[1], args[3]);
    }
    if (!args.empty() && args[0] == "repair") {
        if ((args.size()!=4 && args.size()!=6) || (args.size()==6 && args[4]!="--selector"))
            refuse("profiles repair","use FILE SITE SAMPLES.json [--selector CSS]");
        if (!std::filesystem::is_regular_file(args[3]) || std::filesystem::file_size(args[3])>8*1024*1024)
            refuse("profiles repair","use a local sample file of up to 8 MiB");
        return review_extraction(read(args[1]),args[2],json::parse(read_file(args[3])),args.size()==6?args[5]:"");
    }
    if (!args.empty() && args[0] == "init") {
        if (args.size() > 5) refuse("profiles init", "use [NAME URL [KIND [RECORD_SOURCE]]]");
        auto ask = [&](size_t index, const char* prompt, std::string fallback = {}) {
            if (args.size() > index) return args[index];
            if (args.size() > 1 && !fallback.empty()) return fallback;
            std::cerr << prompt << " > ";
            std::string value;
            if (!std::getline(std::cin, value) && fallback.empty()) refuse("profiles init", "missing input");
            return value.empty() ? fallback : py_strip(value);
        };
        const auto id = ask(1, "Site name"), url = ask(2, "Seed URL");
        const auto kind = ask(3, "Reader [item], list, feed or sitemap", "item");
        const auto source = ask(4, "Record source [web_news]", "web_news");
        return starter(id, url, kind, source);
    }
    if (args.size() == 2) {
        if (args[0] == "migrate") return migrate(read(args[1]));
        if (args[0] == "preview" || args[0] == "check") return compile(read(args[1])).preview();
    }
    if (args.size() >= 3 && args.size() <= 4 && args[0] == "api") {
        if (!args[2].starts_with("/v1/") && !args[2].starts_with("/runs")) refuse("profiles api", "expected /v1/... or /runs");
        const auto query = args[2].find('?');
        const auto path = args[2].substr(0, query);
        if (args.size() == 4 && path == "/runs") refuse("profiles api", "start a named research profile with an idempotency key");
        const auto reply = RunningApi(args[1], args[1].starts_with("http://") ? "GHIMERA_API_TOKEN" : "")
            .ask(args.size() == 4 ? "POST" : "GET", path, args.size() == 4 ? json::parse(args[3]) : Value{},
                 query == std::string::npos ? "" : args[2].substr(query + 1));
        if (reply.status < 200 || reply.status >= 300) refuse("profiles api", json::dump(reply.body));
        return reply.body;
    }
    refuse("profiles", "use init [NAME URL [KIND [RECORD_SOURCE]]] or check|preview|migrate FILE or convert-watch FILE --out COPY or repair FILE SITE SAMPLES.json or api SOCKET|URL PATH [JSON]");
}
}  // namespace ghn::profiles
