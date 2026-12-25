#include "profiles.hpp"
#include "record_json.hpp"
#include "testing.hpp"

using namespace ghn;
using ai::fields;

namespace {
auto example() { return profiles::read(std::string(GHN_FIXTURES) + "/../../../examples/profiles.toml"); }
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
}
