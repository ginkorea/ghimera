#include "atproto_config.hpp"

#include <algorithm>

#include "atproto_stream.hpp"
#include "spec_checks.hpp"
#include "strict.hpp"
#include "url.hpp"
#include "util.hpp"

namespace ghn {
using strict::Model;
using strict::refuse;

void read_stream(Model& m, Seed& s, bool v2) {
    const auto& where = m.where();
    if (const auto* raw_stream = m.get("jetstream")) {
        if (!v2 || s.kind != "jetstream") refuse(where, "Jetstream requires a ghimera.watch/2 jetstream seed");
        Model stream(*raw_stream, where + ".jetstream");
        AtprotoRecipe recipe;
        recipe.profile_url = stream.str("profile_url", "", true);
        recipe.profile_terms_decision = stream.str("profile_terms_decision", "", true);
        recipe.canonical_origin = stream.str("canonical_origin", "", true);
        recipe.actors = stream.strs("actors");
        recipe.languages = stream.strs("languages");
        recipe.body_patterns = stream.strs("body_patterns");
        recipe.keywords = stream.strs("keywords", false);
        std::erase(recipe.keywords, "");
        for (auto& keyword : recipe.keywords)
            keyword = utf8_casefold(keyword);
        if (stream.get("require_reported_place"))
            recipe.require_reported_place = stream.boolean("require_reported_place", false);
        recipe.allow_unfiltered = stream.boolean("allow_unfiltered", false);
        recipe.lookback_seconds = stream.integer("lookback_seconds", 300, 0, 86400);
        recipe.events_per_run = stream.integer("events_per_run", 1000, 1, 10000);
        recipe.duration_seconds = stream.integer("duration_seconds", 20, 1, 300);
        recipe.idle_seconds = stream.integer("idle_seconds", 5, 1, recipe.duration_seconds);
        if (stream.get("daily_cap")) recipe.daily_cap = stream.integer("daily_cap", 10000, 1, 1000000000);
        for (const auto* endpoint : {&s.url, &recipe.profile_url, &recipe.canonical_origin}) {
            const auto parsed = url_split(*endpoint);
            if (parsed.scheme != "https" || public_http_host(*endpoint).empty() || parsed.has_query ||
                parsed.has_fragment ||
                std::any_of(endpoint->begin(), endpoint->end(), [](unsigned char ch) { return ch <= 32 || ch == 127; }))
                refuse(stream.where(), "requires HTTPS URLs without credentials, queries or fragments");
            if (endpoint == &recipe.canonical_origin && !parsed.path.empty() && parsed.path != "/")
                refuse(stream.where(), "the canonical URL must be an origin");
        }
        if (recipe.actors.empty() && recipe.languages.empty() && recipe.body_patterns.empty() &&
            recipe.keywords.empty() && !recipe.require_reported_place && !recipe.allow_unfiltered)
            refuse(stream.where(), "set a selector or explicitly allow an unfiltered post subscription");
        if (recipe.actors.size() > 200 || recipe.languages.size() > 100 || recipe.body_patterns.size() > 100 ||
            recipe.keywords.size() > 100)
            refuse(stream.where(), "too many selectors for one shard");
        for (auto& actor : recipe.actors) {
            actor = py_strip(actor);
            actor.erase(0, actor.find_first_not_of('@'));
            if (!atproto_actor(actor)) refuse(stream.where(), "invalid actor handle or DID");
            if (!atproto_did(actor)) actor = ascii_lower(actor);
        }
        static const Regex language("\\A[A-Za-z]{2,8}(?:-[A-Za-z0-9]{1,8})*\\z");
        for (auto& lang : recipe.languages) {
            if (!language.search(lang)) refuse(stream.where(), "invalid language tag");
            lang = ascii_lower(lang.substr(0, lang.find('-')));
        }
        check_patterns(recipe.body_patterns, stream.where() + ".body_patterns");
        if (recipe.profile_terms_decision.empty()) refuse(stream.where(), "profile terms decision is empty");
        stream.finish();
        m.put("jetstream", stream.out());
        s.atproto_stream = std::move(recipe);
    }
    if (s.kind == "jetstream" && !s.atproto_stream) refuse(where, "missing Jetstream settings");
}

void check_stream_endpoints(const Site& s, const Seed& seed, const std::string& w) {
    if (seed.atproto_stream &&
        (!s.allows(url_host(seed.url)) || !s.allows(url_host(seed.atproto_stream->profile_url)) ||
         s.terms_decision.empty() || !s.cookies.empty()))
        refuse(w, "Jetstream requires listed endpoint hosts, a stream terms decision and no site cookies");
}
}  // namespace ghn
