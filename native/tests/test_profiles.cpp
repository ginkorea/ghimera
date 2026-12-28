#include "api.hpp"
#include "delegated_evidence.hpp"
#include "delegated_jobs.hpp"
#include "runner.hpp"
#include "delegation.hpp"
#include "profiles.hpp"
#include "coverage.hpp"
#include "registry.hpp"
#include <set>
#include "triggers.hpp"
#include "record_json.hpp"
#include "testing.hpp"
#include "video_channel.hpp"
#include "recipe_policy.hpp"
#include "watch_format.hpp"

using namespace ghn;
using ai::fields;

namespace {
auto example() { return profiles::read(std::string(GHN_FIXTURES) + "/../../../examples/profiles.toml"); }
}

TEST(profile_cursor_ownership_requires_the_exact_watch_and_record_namespace) {
    const auto catalog = profiles::compile(example());
    const auto& watch = catalog.plans.at("monitor").spec;
    auto changed = watch;
    auto receipt = fields({{"record_source", watch.record_source}, {"watch_id", watch.watch_id}});
    CHECK(watch.owner().matches(receipt));
    changed.record_source += "_copy";
    CHECK(!changed.owner().matches(receipt));
    CHECK(!profiles::compatible(watch, changed));
    changed = watch;
    changed.watch_id += "-copy";
    CHECK(!changed.owner().matches(receipt));
    CHECK(!profiles::compatible(watch, changed));
    receipt.erase("record_source");
    CHECK(!watch.owner().matches(receipt));
}

TEST(profile_catalog_composes_and_versions_sites_across_three_modes) {
    auto raw = example();
    auto c = profiles::compile(raw);
    const auto& watch = c.plans.at("monitor");
    const auto& mission = c.plans.at("collect");
    const auto& study = c.plans.at("investigate");
    CHECK_EQ(mission.spec.sites.size(), 2U);
    CHECK_EQ(watch.spec.sites.front().max_items_per_run, 8);
    CHECK_EQ(mission.spec.sites.front().max_items_per_run, 4);
    CHECK_EQ(study.sites.str("port"), mission.sites.str("port"));
    CHECK(study.research.find("profiles")->as_array().front().has("comments"));
    CHECK(!c.rules.find("collect")->find("enabled")->as_bool());
    raw.find("sites")->find("port")->find("extraction")->set("body", json::Array{"main"});
    auto changed = profiles::compile(raw);
    for (const auto& [id, prior] : c.plans) CHECK(prior.revision != changed.plans.at(id).revision);
}

TEST(source_availability_is_pinned_to_one_bounded_profile) {
    auto raw = example();
    const auto before = profiles::compile(raw);
    auto* limits = raw.find("profiles")->find("collect")->find("limits");
    limits->set("source_ready_delay_ms", 95);
    const auto after = profiles::compile(raw);
    CHECK_EQ(after.plans.at("collect").limits.integer("source_ready_delay_ms"), 95);
    for (const auto& [name, plan] : before.plans)
        CHECK_EQ(plan.revision == after.plans.at(name).revision, name != "collect");
    limits->set("source_ready_delay_ms", 60000);
    CHECK_THROWS(profiles::compile(raw));
    limits->set("source_ready_delay_ms", -1);
    CHECK_THROWS(profiles::compile(raw));
}

TEST(profile_catalog_rejects_wider_access_limits_and_recursion) {
    for (auto patch : {fields({{"max_items_per_run", 9}}), fields({{"hosts", json::Array{"other.test"}}})}) {
        auto raw = example();
        raw.find("profiles")->find("collect")->find("overrides")->set("port", patch);
        CHECK_THROWS(profiles::compile(raw));
    }
    auto raw = example();
    raw.find("triggers")->find("collect")->set("watch", "investigate");
    CHECK_THROWS(profiles::compile(raw));
    raw = example();
    raw.find("sites")->find("port")->set("render_html", true);
    CHECK_THROWS(profiles::compile(raw));
}

TEST(profile_catalog_migration_preserves_existing_watch_digest) {
    auto raw = profiles::read(std::string(GHN_FIXTURES) + "/fivech_v2.toml");
    auto migrated = profiles::compile(profiles::migrate(raw));
    CHECK_EQ(migrated.plans.at("watch").spec.digest, spec_from_value(raw).digest);
    CHECK_EQ(migrated.rules.size(), 0U);
    auto classic = toml_to_json(R"(schema = "ghimera.watch/1"
watch_id = "legacy"
title = "Existing watch"
schedule = "0 * * * *"
record_source = "web_news"
[[sites]]
site_id = "news"
hosts = ["example.test"]
seeds = [{kind = "item", url = "https://example.test/"}]
)");
    CHECK_EQ(profiles::compile(profiles::migrate(classic)).plans.at("watch").spec.digest, spec_from_value(classic).digest);
}

std::string temp_dir();

namespace {
struct TriggerFixture {
    profiles::Catalog catalog = profiles::compile(example());
    std::string dir = temp_dir();
    State db{dir, true};
    json::Value source, rules, watch;
    int launches = 0;
    std::map<std::string, std::string> jobs;
    TriggerFixture(std::string target = "collect", bool approved = true) {
        catalog.rules.erase(target == "collect" ? "investigate" : "collect");
        auto raw = catalog.rules.find(target);
        raw->set("enabled", true);
        raw->set("expires_at", 10000);
        raw->set("max_launches", 2);
        rules = profiles::bind(catalog, "policy", fields({{"investigate", "recipe"}}));
        if (approved) rules.find(target)->set("approval", rules.find(target)->str("required_approval"));
        const auto& plan = catalog.plans.at("monitor");
        watch = fields({{"id", "owner"}, {"profile", "monitor"}, {"mode", "standing"}, {"revision", "pinned"},
                        {"profile_revision", plan.revision}, {"spec_sha256", plan.spec.digest}});
        db.control_set("collections", "owner", json::dump(watch));
        source = profiles::arm(rules, watch, "one");
    }

    void stage(int version, double now, const std::string& site = "port", bool commit = true) {
        auto item = fields({{"item_id", "evidence"}, {"version", version}, {"watch", fields({
            {"change", "changed"}, {"run_id", "owner-one"}, {"site_id", site}, {"spec_sha256", watch.str("spec_sha256")}})}});
        db.transaction([&] { profiles::observe(db, source, item, now); }, commit);
    }

    void run(double now, bool crash = false) {
        profiles::dispatch(db, rules, now, [&](const auto&, const auto& id) {
            return jobs.contains(id) ? jobs.at(id) : "";
        }, [&](const auto& event) {
            ++launches;
            jobs[event.str("job_id")] = "running";
            if (crash) throw std::runtime_error("interrupted after manifest publication");
        });
    }

    json::Value event(int version) {
        for (const auto& [id, bytes] : db.control_list("trigger-events", "", 20)) {
            auto value = json::parse(bytes);
            if (value.integer("version") == version) return value;
        }
        throw std::runtime_error("event missing");
    }
};
}

TEST(profile_trigger_transactions_deduplicate_and_adopt_a_research_manifest) {
    TriggerFixture f("investigate");
    f.stage(2, 1, "port", false);
    CHECK(f.db.control_list("trigger-events", "", 1).empty());
    f.stage(2, 1);
    CHECK_THROWS(f.run(2, true));
    CHECK_EQ(f.event(2).str("state"), "pending");
    f.run(12000);
    f.stage(2, 12000);
    f.run(12001);
    CHECK_EQ(f.event(2).str("state"), "launched");
    CHECK_EQ(f.event(2).integer("duplicates_refused"), 1);
    CHECK_EQ(f.launches, 1);
}

TEST(profile_trigger_refusals_and_slot_accounting) {
    TriggerFixture f;
    f.stage(2, 1);
    f.run(1);
    f.stage(3, 2);
    f.run(2);
    CHECK_EQ(f.event(3).str("refusal"), "concurrency_limit");
    f.jobs.begin()->second = "completed";
    f.stage(4, 3);
    f.run(3);
    CHECK_EQ(f.event(4).str("refusal"), "cooldown");
    f.stage(5, 902);
    f.run(902);
    f.stage(6, 2000);
    f.run(2000);
    CHECK_EQ(f.event(6).str("refusal"), "launch_limit");
    f.stage(7, 2001, "other");
    f.run(2001);
    CHECK_EQ(f.event(7).str("refusal"), "out_of_scope");
    f.stage(8, 9000);
    f.run(10000);
    CHECK_EQ(f.event(8).str("refusal"), "expired");
    CHECK_EQ(f.launches, 2);
}

TEST(profile_trigger_release_needs_a_matching_forget_receipt) {
    TriggerFixture f;
    f.stage(2, 1);
    f.run(1);
    const auto event = f.event(2);
    const auto job = event.str("job_id");
    const auto kind = "idempotency:action:" + job;
    f.jobs.clear();
    auto refused = [&](int version) {
        f.stage(version, 1000 + version);
        f.run(1000 + version);
        CHECK_EQ(f.event(version).str("refusal"), "concurrency_limit");
        CHECK_EQ(f.launches, 1);
    };
    refused(3);  // Missing collection, no proof it was finished.
    const auto action = fields({{"idempotency_key", "retire"}, {"action", "forget"}});
    auto receipt = fields({{"state", "forgotten"}, {"id", job}, {"mode", "mission"}, {"profile", "collect"},
                           {"profile_revision", event.str("profile_revision")}, {"authorization", event.str("authorization")},
                           {"trigger", fields({{"event_id", event.str("id")}, {"authorization", event.str("authorization")}})}});
    auto save = [&](const std::string& digest) {
        f.db.control_set(kind, "retire", json::dump(fields({{"response", receipt}, {"request_sha256", digest}})));
    };
    save("mismatch");
    refused(4);
    const auto digest = sha256_hex(canonical_bytes(action));
    receipt.find("trigger")->set("event_id", "unrelated");
    save(digest);
    refused(5);
    receipt.find("trigger")->set("event_id", event.str("id"));
    save(digest);
    for (int n = 0; n < 34; ++n) f.db.control_set(kind, "earlier-" + std::to_string(n), "{}");
    f.stage(6, 1006);
    f.run(1006);
    CHECK_EQ(f.event(6).str("state"), "launched");
    CHECK_EQ(f.launches, 2);
    f.stage(7, 2000);
    f.run(2000);
    CHECK_EQ(f.event(7).str("refusal"), "launch_limit");
}

TEST(profile_trigger_approvals_cannot_be_inherited_or_applied_retroactively) {
    TriggerFixture f("collect", false);
    f.stage(2, 1);
    auto* rule = f.rules.find("collect");
    rule->set("approval", rule->str("required_approval"));
    f.run(2);
    CHECK_EQ(f.event(2).str("refusal"), "unapproved");
    f.source = profiles::arm(f.rules, f.watch, "one");
    f.stage(3, 3);
    f.rules = profiles::bind(f.catalog, "new policy", json::Value::object());
    f.run(4);
    CHECK_EQ(f.event(3).str("refusal"), "approval_changed");
    f.watch.set("mode", "mission");
    CHECK(profiles::arm(f.rules, f.watch, "one").is_null());
    f.watch.set("mode", "standing");
    f.watch.set("spec_sha256", "changed");
    CHECK(profiles::arm(f.rules, f.watch, "one").is_null());
    CHECK_EQ(f.launches, 0);
}

TEST(profile_catalog_examples_cover_every_registered_reader_and_ability) {
    auto raw = profiles::read(std::string(GHN_FIXTURES) + "/../../../examples/readers.toml");
    auto catalog = profiles::compile(raw);
    std::set<std::string> readers, abilities;
    for (const auto& [id, plan] : catalog.plans)
        for (const auto& site : plan.spec.sites) {
            for (const auto& seed : site.seeds) readers.insert(seed.kind);
            for (const auto* ability : plan_abilities(site).ordered) abilities.insert(ability->name);
        }
    for (const auto& kind : seed_kinds()) CHECK(readers.contains(kind));
    for (const auto& ability : ability_registry()) CHECK(abilities.contains(ability.name));
    raw.find("sites")->find("news")->set("enabled", false);
    auto disabled = profiles::compile(raw);
    for (auto id : {"monitor", "collect", "study"}) {
        CHECK(!disabled.plans.at(id).enabled);
        CHECK_EQ(profiles::changes(catalog, disabled).str(id), "disable");
    }
    CHECK(disabled.plans.at("stream").enabled);
    auto rules = example();
    rules.find("profiles")->find("investigate")->set("enabled", false);
    rules.find("triggers")->find("investigate")->set("enabled", true);
    CHECK_THROWS(profiles::compile(rules));
}

TEST(coverage_bounds_redaction_and_checkpoint_merge) {
    const std::string url = "https://reader:secret@site.test/article?token=private";
    Coverage first, next;
    first.lead(url, "https://site.test/first", sha256_hex("first"));
    first.refuse(url, "item_limit");
    first.refuse(url, "error: secret");
    next.lead(url, "https://site.test/second", sha256_hex("second"));
    next.mark(url, "acquired");
    next.extracted(url, sha256_hex("body"), "private", 1);
    auto receipt = fields({{"coverage", next.report()}});
    const auto previous = fields({{"coverage", first.report(true)}});
    merge_coverage(receipt, previous);
    merge_coverage(receipt, previous);
    const auto& report = *receipt.find("coverage");
    CHECK_EQ(report.find("candidates")->size(), 1U);
    const auto& row = report.find("candidates")->as_array().front();
    CHECK_EQ(row.find("parents")->size(), 2U);
    CHECK_EQ(row.find("reasons")->size(), 2U);
    CHECK_EQ(row.find("reasons")->as_array().front().str("category"), "budget");
    CHECK_EQ(row.str("outcome"), "extracted");
    for (auto token : {"private", "secret", "reader", "site.test"})
        CHECK(json::dump(report).find(token) == std::string::npos);
    for (int i = 0; i < 1000; ++i) first.mark(url + std::to_string(i), "discovered");
    const auto capped = first.report(true);
    CHECK(capped.find("truncated")->as_bool());
    CHECK_EQ(capped.find("candidates")->size(), 256U);
}

TEST(profile_catalog_maps_a_channel_only_within_approved_origins) {
    const auto raw = profiles::read(std::string(GHN_FIXTURES) + "/../../../examples/readers.toml");
    for (const auto& [key, value] : std::map<std::string, std::string>{
             {"namespace", "missing uri"}, {"video_field", "station"}, {"channel_field", "f:station"},
             {"video_path", "//outside.test/{video}"}, {"channel_path", "/no-placeholder"},
             {"canonical_origin", "https://outside.test"}, {"enrichment", "unsupported"}}) {
        auto input = raw;
        input.find("sites")->find("screen")->find("seeds")->as_array().at(0).find("video_channel")->set(key, value);
        CHECK_THROWS(profiles::compile(input));
    }
    auto repeated = raw;
    auto* seeds = repeated.find("sites")->find("screen")->find("seeds");
    const auto copy = seeds->as_array().front();
    seeds->push(copy);
    CHECK_THROWS(profiles::compile(repeated));
    const auto catalog = profiles::compile(raw);
    const auto& recipe = *catalog.plans.at("screen").spec.sites.front().seeds.front().video_channel;
    const std::string feed = R"(<feed xmlns="http://www.w3.org/2005/Atom" xmlns:f="urn:example:films">)";
    CHECK_THROWS(channel_feed_records(feed + "<entry><f:clip>v</f:clip></entry></feed>", recipe));
    CHECK_THROWS(channel_feed_records(feed + "<f:station>x</f:station></feed>", recipe));
    const auto parsed = channel_feed_records(feed + R"(<f:station>c</f:station>
        <entry><f:clip>bad/id</f:clip></entry>
        <entry><f:station>x</f:station><f:clip>v</f:clip></entry>
        <entry><f:clip>v</f:clip></entry><entry><f:clip>v</f:clip></entry></feed>)", recipe);
    CHECK_EQ(parsed.rows.size(), 1U);
    CHECK_EQ(parsed.malformed_ids, 1);
    CHECK_EQ(parsed.other_channels, 1);
    CHECK_EQ(parsed.repeated_ids, 1);
}

TEST(reader_matrix_watch_three_preserves_reader_settings_and_policies) {
    auto catalog = profiles::read(std::string(GHN_FIXTURES) + "/../../../examples/readers.toml");
    const auto expected = profiles::compile(catalog);
    const auto directory = temp_dir();
    // Apply the example's extraction template and ceilings exactly once.
    auto definitions = *catalog.find("sites");
    definitions.find("news")->erase("template");
    definitions.find("news")->set("extraction", *catalog.find("templates")->find("story")->find("extraction"));
    catalog.erase("templates");
    for (auto& [_, site] : definitions.members())
        for (const auto& [field, value] : catalog.find("defaults")->members())
            if (!site.has(field)) site.set(field, value);
    catalog.erase("defaults");

    std::set<std::string> converted;
    for (const auto& [id, plan] : expected.plans) {
        if (plan.mode != "standing") continue;
        auto watch = fields({{"schema", "ghimera.watch/2"},
                             {"watch_id", plan.spec.watch_id},
                             {"record_source", plan.spec.record_source},
                             {"title", plan.spec.title},
                             {"schedule", plan.spec.schedule}});
        auto sites = json::Value::array();
        for (const auto& site : plan.spec.sites) {
            CHECK(converted.insert(site.site_id).second);
            auto definition = *definitions.find(site.site_id);
            definition.set("site_id", site.site_id);
            sites.push(std::move(definition));
        }
        watch.set("sites", sites);
        const auto path = directory + "/" + id + ".toml";
        const auto copy = directory + "/" + id + ".v3.toml";
        write_file_atomic(path, watch_toml(watch));
        const auto verified = watch_format::convert(path, copy);
        CHECK_EQ(verified.str("digest"), plan.spec.digest);
        CHECK_EQ(load_spec_file(copy).digest, plan.spec.digest);
        auto recipe = profiles::read(copy);
        for (auto& site : recipe.find("sites")->as_array()) {
            CHECK(!site.str("collector").empty());
            const auto key = site.str("site_id");
            site.erase("site_id");
            definitions.set(key, std::move(site));
        }
    }
    CHECK_EQ(converted.size(), definitions.size());
    catalog.set("sites", std::move(definitions));
    const auto actual = profiles::compile(catalog);
    for (const auto& [id, plan] : expected.plans) {
        const auto& check = actual.plans.at(id);
        CHECK_EQ(plan.spec.digest, check.spec.digest);
        CHECK_EQ(canonical_bytes(plan.research), canonical_bytes(check.research));
        CHECK_EQ(canonical_bytes(plan.limits), canonical_bytes(check.limits));
        CHECK(plan.enabled == check.enabled);
        CHECK(profiles::compatible(plan.spec, check.spec));
    }
}

TEST(reader_matrix_reports_registered_dependencies_and_native_worker_fallback) {
    const auto catalog =
        profiles::compile(profiles::read(std::string(GHN_FIXTURES) + "/../../../examples/readers.toml"));
    auto service = json::Value::object();
    const auto available = available_seed_kinds(service);
    const auto offers = [&](const std::string& name) {
        return std::find(available.begin(), available.end(), json::Value(name)) != available.end();
    };
    for (auto name : {"artifact", "json", "item", "owner_post", "video_channel"})
        CHECK(offers(name));
    CHECK(!offers("search"));
    for (const auto& id : {"channel", "stream"}) {
        const auto& spec = catalog.plans.at(id).spec;
        const auto& seed = spec.sites.front().seeds.front();
        const auto& dependency = reader_for(seed.kind)->requires_service;
        CHECK(!offers(seed.kind));
        CHECK_EQ(std::string(recipe_capability_refusal(spec, service, false)), dependency.refusal);
        CHECK_EQ(recipe_needs_worker(spec, service), std::string(id) == "channel");
        service.set(dependency.capability, true);
        CHECK(!recipe_capability_refusal(spec, service, true));
        CHECK(!recipe_needs_worker(spec, service));
    }
    service.set("search_seeds", true);
    const auto all = available_seed_kinds(service);
    CHECK_EQ(all.size(), seed_kinds().size());
    for (const auto& name : seed_kinds())
        CHECK(std::count(all.begin(), all.end(), json::Value(name)) == 1);
    auto docs = catalog.plans.at("monitor").spec;
    docs.sites.resize(1);
    const std::string digest(64, 'a');
    docs.sites.front().document_config_sha256 = digest;
    CHECK(recipe_needs_worker(docs, service));
    service.set("read_document", true);
    service.set("document_policy_digests", json::Array{std::string(64, 'b')});
    CHECK(recipe_needs_worker(docs, service));
    service.set("document_policy_digests", json::Array{digest});
    CHECK(!recipe_needs_worker(docs, service));
    const auto before = docs;
    docs.record_source = "outlet_fetch";
    docs.watch_id += ".other";
    CHECK(!standing_revision_allowed(before, docs));
}

TEST(reader_matrix_preserves_mode_boundaries) {
    const std::set<std::string> replayable{"item", "list", "feed", "sitemap", "api", "records", "json"};
    const std::set<std::string> dedicated{"artifact",    "index",         "search",       "youtube_atom", "jetstream",
                                          "telegram",    "naver_section", "naver_search", "naver_rss",    "ranked_html",
                                          "first_alert", "owner_post",    "video_channel"};
    const auto raw = profiles::read(std::string(GHN_FIXTURES) + "/../../../examples/readers.toml");
    const auto catalog = profiles::compile(raw);
    std::map<std::string, std::set<std::string>> accepted, abilities;
    for (const auto& [_, source] : catalog.plans) {
        if (source.mode != "standing") continue;
        for (const auto& site : source.spec.sites) {
            const auto& id = site.site_id;
            for (const auto& seed : raw.find("sites")->find(id)->find("seeds")->as_array()) {
                const auto kind = seed.str("kind");
                CHECK(replayable.contains(kind) != dedicated.contains(kind));
                CHECK((reader_for(kind)->research == ResearchInput::dedicated_only) == dedicated.contains(kind));
                for (const auto* mode : {"monitor", "collect", "study"}) {
                    auto input = raw;
                    input.find("sites")->find(id)->set("seeds", json::Array{seed});
                    auto profile = *raw.find("profiles")->find(mode);
                    profile.set("sites", json::Array{id});
                    profile.set("record_source", source.spec.record_source);
                    input.find("profiles")->set("candidate", profile);
                    const auto research = profile.str("mode") == "research";
                    if (research && dedicated.contains(kind)) {
                        std::string reason;
                        try {
                            profiles::compile(input);
                        } catch (const SpecError& error) {
                            reason = error.what();
                        }
                        CHECK(reason.find(kind + " requires a dedicated collector") != std::string::npos);
                        continue;
                    }
                    const auto plan = profiles::compile(input).plans.at("candidate");
                    const auto summary = plan.summary();
                    const auto& route = *summary.find("routes")->find(id);
                    CHECK_EQ(route.find("readers")->as_array().front().as_string(), kind);
                    accepted[plan.mode].insert(kind);
                    for (const auto& ability : route.find("abilities")->as_array())
                        abilities[plan.mode].insert(ability.as_string());
                    if (id == "news") {
                        const json::Array expected = plan.mode == "standing"
                            ? json::Array{"revisit", "pictures", "comments"} : json::Array{"pictures", "comments"};
                        CHECK(*route.find("abilities") == json::Value(expected));
                    }
                }
            }
        }
    }
    const auto& names = seed_kinds();
    const std::set<std::string> all(names.begin(), names.end());
    CHECK(accepted["standing"] == all);
    CHECK(accepted["mission"] == all);
    CHECK(accepted["research"] == replayable);
    CHECK_EQ(abilities["standing"].size(), ability_registry().size());
    CHECK(abilities["mission"] == abilities["research"]);
}

TEST(coverage_uses_recorded_research_limits_without_exposing_ledger_text) {
    auto result = json::parse(R"({
        "stop_reason":"answered",
        "harvest":{
            "documents":[],
            "receipt":{"effective_config":{"min_link_score":0.5},"stop_reason":"budget"},
            "ledger":[
                {"event":"scoring","url":"https://site.test/","similarity":{"links":[
                    {"url":"https://site.test/a?private","score":0.1}]}},
                {"event":"refusal","url":"https://site.test/b","refusal":"out_of_scope",
                 "detail":"terms_refused: private"},
                {"event":"refusal","url":"https://site.test/c","refusal":"content_type_unwanted"}
            ]
        }
    })");
    const auto report = research_coverage(result, false);
    CHECK_EQ(report.str("stop"), "answered");
    CHECK_EQ(report.str("collection_stop"), "budget");
    CHECK_EQ(report.find("outcomes")->integer("policy"), 1);
    CHECK_EQ(report.find("outcomes")->integer("selection"), 1);
    CHECK_EQ(report.find("outcomes")->integer("unsupported"), 1);
    const auto text = json::dump(report);
    CHECK(text.find("private") == std::string::npos);
    CHECK(text.find("terms_refused") != std::string::npos);
    result.find("harvest")->erase("receipt");
    CHECK_THROWS(research_coverage(result, false));
}

TEST(delegation_requires_independent_review_and_only_narrows) {
    auto raw = profiles::read(std::string(GHN_FIXTURES) + "/../../../examples/delegation.toml");
    auto bind = [&] { return delegation::bind(profiles::compile(raw), "policy", fields({{"study", "plan"}})); };
    auto rule = raw.find("delegations")->find("notices");
    auto selection = fields({{"binding", "notices"}});
    auto resolve = [&] { return delegation::resolve(bind(), "study", selection, "question", 1800000000); };
    CHECK_THROWS(resolve());
    rule->set("approval", bind().find("notices")->str("required_approval"));
    rule->set("enabled", true);
    CHECK_THROWS(resolve());
    for (auto id : {"collect", "study"}) raw.find("profiles")->find(id)->set("enabled", true);
    CHECK_THROWS(resolve());
    rule->set("approval", bind().find("notices")->str("required_approval"));
    auto request = resolve();
    CHECK(request.includes(1767225600, 0));
    CHECK(!request.includes(1767312000, 0));
    CHECK(!request.approved(bind(), 1893456000));
    CHECK_THROWS(delegation::resolve(bind(), "collect", selection, "question", 1800000000));
    selection.set("max_units", 2);
    CHECK_EQ(resolve().parameters.integer("max_requests"), 1);
    selection.set("from", 1767225599);
    CHECK_THROWS(resolve());
    selection.erase("from");
    selection.set("url", "https://elsewhere.test");
    CHECK_THROWS(resolve());
    selection.erase("url");
    rule->set("max_records", 17);
    CHECK_THROWS(resolve());
    rule->set("template", "study");
    CHECK_THROWS(bind());
}

TEST(delegation_retirement_requires_a_terminal_decision_and_bound_run) {
    auto request = fields({{"run_id", "question"}, {"collection_id", "private"}, {"approval", "review"}});
    const auto digest = ai::content_digest_of(request);
    auto mission = fields({{"id", "private"}, {"mode", "mission"}, {"delegation", "question"},
                           {"authorization", "review"}, {"request_sha256", digest}, {"profile_revision", "v1"}});
    auto run = fields({{"id", "0000000000000001"}, {"authorization", "review"}, {"profile_revision", "v1"}});
    auto status = json::Value::object();
    auto verify = [&] { delegation::verify_retirement(request, mission, status, run); };
    for (auto phase : {"failed", "cancelled", "authorization_refused"}) {
        status.set("phase", phase);
        mission.set("state", status.str("phase") == "authorization_refused" ? "completed" : phase);
        verify();
        mission.set("active_run", "0000000000000002");
        CHECK_THROWS(verify());
        mission.erase("active_run");
        mission.set("recovery_hold", "unresolved");
        CHECK_THROWS(verify());
        mission.erase("recovery_hold");
    }
    status.set("phase", "handoff_held");
    CHECK_THROWS(verify());
    status.set("phase", "accepted");
    CHECK_THROWS(verify());
    const auto id = "private-0000000000000001";
    status.set("return", fields({{"request_sha256", digest}, {"collection_run", id}}));
    CHECK_THROWS(verify());
    run.set("receipt", fields({{"run_id", id}}));
    verify();
    run.set("profile_revision", "v2");
    CHECK_THROWS(verify());
    run.set("profile_revision", "v1");
    request.set("approval", "later");
    CHECK_THROWS(verify());
}

TEST(delegation_cost_and_evidence_remain_bound_after_rollback_and_substitution) {
    auto raw = profiles::read(std::string(GHN_FIXTURES) + "/../../../examples/delegation.toml");
    for (auto id : {"study", "collect"}) raw.find("profiles")->find(id)->set("enabled", true);
    raw.find("profiles")->find("study")->set("delegation", "notices");
    auto* rule = raw.find("delegations")->find("notices");
    rule->set("enabled", true);
    const auto catalog = profiles::compile(raw);
    const auto& plan = catalog.plans.at("study");
    auto reviewed = delegation::bind(catalog, "policy", fields({{"study", "recipe"}}));
    auto* bound = reviewed.find("notices");
    bound->set("approval", bound->str("required_approval"));
    auto selection = fields({{"binding", "notices"}, {"max_requests", 1}});
    const auto now = static_cast<long long>(now_seconds());
    auto p = delegation::resolve(reviewed, "study", selection, "job", now).parameters;
    State state(temp_dir(), true);
    auto api = *catalog.plans.at("collect").spec.sites.front().seeds.front().api;
    auto grant = [&] { return reserve_api_units(state, api, now, [&] { return delegation::debit(state, p); }); };
    CHECK(grant());
    CHECK(!grant());
    CHECK_EQ(delegation::usage(state, p).integer("requests"), 1);
    CHECK_EQ(state.control_list("api_quota_units").at(0).second, "2");
    auto run = p.str("collection_id") + "-0000000000000001";
    const auto body = std::string("{\"source\":1}");
    const auto sha = sha256_hex(body);
    const RawBody bytes{sha, "application/json", body, "web_news"};
    auto watch = fields({{"watch_id", "mission-" + p.str("collection_id")}, {"site_id", "port"},
                         {"spec_sha256", p.str("spec_sha256")}, {"run_id", run}, {"body_sha256", sha}});
    auto row = fields({{"item_id", "notice"}, {"version", 1}, {"watch", watch}, {"title", "Notice"},
                       {"text", "Original"}, {"url", "https://example.org/a"}, {"published_at", "2026-01-01T01:00:00Z"},
                       {"thread", fields({{"post_id", "a"}, {"parent_id", "absent"}})}});
    auto stage = [&] { CHECK(delegation::stage(state, p, row, bytes, now)); };
    state.transaction(stage, false);
    CHECK_EQ(delegation::usage(state, p).integer("records"), 0);
    state.transaction(stage);
    CHECK(!delegation::stage(state, p, row, bytes, now));
    auto receipt = fields({{"run_id", run}, {"feed", fields({{"delivery_pending", false}, {"batches", json::Array{}}})}});
    CHECK_THROWS(delegation::assemble(state, p, receipt));
    auto proof = record_proof(sha256_hex("notice"), 1, sha);
    auto batch = fields({{"verified_records", json::Array{json::Array{proof, sha256_hex("batch")}}}});
    receipt.find("feed")->find("batches")->push(batch);
    const auto evidence = delegation::assemble(state, p, receipt);
    const auto question = *plan.research.find("request");
    const auto id = p.str("run_id");
    CHECK_EQ(delegation::verify(evidence, id, question).size(), 1U);
    CHECK(!evidence.find("relationships")->as_array().at(0).find("present")->as_bool());
    CHECK_THROWS(delegation::verify(evidence, "another", question));
    for (auto field : {"scope", "bytes", "relation", "charge", "item"}) {
        auto changed = evidence;
        if (std::string_view(field) == "scope") changed.find("request")->set("max_records", 257);
        if (std::string_view(field) == "bytes") changed.find("originals")->set(sha, "dGFtcGVy");
        if (std::string_view(field) == "relation") changed.set("relationships", json::Array{});
        if (std::string_view(field) == "charge") changed.find("usage")->set("units", 0);
        if (std::string_view(field) == "item") changed.find("records")->as_array().front().find("item")->set("text", "edited");
        changed.set("request_sha256", ai::content_digest_of(*changed.find("request")));
        changed.erase("sha256");
        changed.set("sha256", ai::content_digest_of(changed));
        CHECK_THROWS(delegation::verify(changed, id, question));
    }
}
