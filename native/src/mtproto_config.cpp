#include "compat/records.hpp"
#include "compat/mtproto.hpp"
#include "mtproto_config.hpp"

#include <set>
#include "rx.hpp"
#include "spec.hpp"
#include "spec_checks.hpp"
#include "strict.hpp"
#include "url.hpp"
#include "util.hpp"

namespace ghn {
using strict::Model;
using strict::refuse;

void read_session_channels(Model& m, Seed& s, bool v2) {
    const auto& where = m.where();
    if (const auto* raw_mtproto = m.get(compat::records::channel)) {
        if (!v2 || s.kind != compat::records::channel) refuse(where, "MTProto requires a watch/2 session channel seed");
        Model mtproto(*raw_mtproto, where + compat::mtproto::seed_section);
        SessionChannels recipe;
        recipe.binding = mtproto.str("binding", "", true);
        recipe.canonical_origin = mtproto.str("canonical_origin", "", true);
        recipe.channels = mtproto.strs("channels");
        recipe.duration_seconds = mtproto.integer("duration_seconds", 120, 2, 600);
        recipe.rpc_per_run = mtproto.integer("rpc_per_run", 200, 1, 10000);
        recipe.audio = mtproto.boolean("audio", false);
        if (!id_pattern().search(recipe.binding)) refuse(mtproto.where(), "invalid private binding name");
        const auto endpoint = url_split(s.url);
        const auto origin = url_split(recipe.canonical_origin);
        if (endpoint.scheme != "https" || public_http_host(s.url).empty() || endpoint.has_query ||
            endpoint.has_fragment || (!endpoint.path.empty() && endpoint.path != "/") || origin.scheme != "https" ||
            public_http_host(recipe.canonical_origin).empty() || origin.has_query || origin.has_fragment ||
            (!origin.path.empty() && origin.path != "/"))
            refuse(mtproto.where(), "requires a public HTTPS policy origin and a public HTTPS post origin");
        if (recipe.channels.empty() || recipe.channels.size() > 500)
            refuse(mtproto.where(), "configure between 1 and 500 public channels");
        static const Regex username("\\A[a-zA-Z][a-zA-Z0-9_]{0,31}\\z");
        std::set<std::string> channels;
        for (auto& name : recipe.channels) {
            name = ascii_lower(name);
            if (!username.search(name) || !channels.insert(name).second)
                refuse(mtproto.where(), "invalid or repeated public channel username");
        }
        mtproto.finish();
        m.put(compat::records::channel, mtproto.out());
        s.mtproto = std::move(recipe);
    }
    if (s.kind == compat::records::channel && !s.mtproto) refuse(where, "missing MTProto settings");
}

void check_session_origin(const Site& s, const Seed& seed, const std::string& w) {
    if (seed.mtproto && (!s.allows(url_host(seed.url)) || s.terms_decision.empty() || !s.cookies.empty()))
        refuse(w, "MTProto requires a listed policy origin, a terms decision and no site cookies");
}
}  // namespace ghn
