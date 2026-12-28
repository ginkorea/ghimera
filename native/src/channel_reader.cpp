#include "compat/records.hpp"
#include "compat/mtproto.hpp"
#include "source_readers.hpp"

#include <algorithm>
#include <climits>

#include "mtproto_channels.hpp"
#include "run_context.hpp"

namespace ghn {

void SourceReaders::emit_mtproto_channels(Run& run, const Site& site, const Seed& seed) {
    const auto& recipe = *seed.mtproto;
    const auto& spec = run.spec;
    const auto host = url_host(seed.url);
    Got got;
    got.gate = engine_.decisions_.gate(spec.record_source, host, site.terms_decision);
    got.declared_ua = true;
    if (!got.gate.ok || !got.gate.api_terms) {
        run.refuse(seed.url, got.gate.ok ? "api_terms_required" : got.gate.code, got.gate.detail);
        return;
    }
    auto* worker = engine_.options_.worker;
    if (!engine_.options_.mtproto_worker || !worker || !worker->supports(compat::mtproto::poll)) {
        run.refuse(seed.url, compat::mtproto::worker_unavailable);
        return;
    }
    const auto scope = mtproto_cursor_scope(spec.watch_id, site.site_id, seed);
    const auto saved = engine_.state_.control_get(compat::mtproto::cursor, scope);
    auto cursor = saved ? json::parse(*saved) : json::Value::object();
    const int limit =
        std::min({site.max_items_per_run, 500,
                  engine_.options_.primary_delivery_room ? engine_.options_.primary_delivery_room() : 500});
    if (limit <= 0) {
        run.refuse(seed.url, compat::mtproto::daily_cap);
        return;
    }
    const auto bytes_limit = std::min<long long>(spec.max_body_bytes, 8 << 20);
    const bool public_audio = recipe.audio && engine_.options_.mtproto_public_audio;
    const bool mission = !engine_.options_.page_namespace.empty();
    auto args = json::Value::object();
    args.set("binding", recipe.binding);
    args.set("channels", json::Array(recipe.channels.begin(), recipe.channels.end()));
    args.set("cursor", cursor);
    args.set("partition", scope);
    args.set("mission", mission);
    args.set("audio", public_audio);
    if (public_audio) args.set("audio_bucket", engine_.options_.mtproto_audio_bucket);
    args.set("policy_host", host);
    args.set("terms_decision", got.gate.decision->id);
    args.set("max_events", limit);
    args.set("max_bytes", bytes_limit);
    args.set("timeout_seconds", recipe.duration_seconds - 0.5);
    int grants = 0;
    bool refused = false;
    auto stopped = [&] { return !refused && engine_.options_.cancelled && engine_.options_.cancelled(); };
    auto permit = [&](const std::string& method) {
        if (method != compat::mtproto::rpc || refused || grants >= recipe.rpc_per_run) {
            refused = true;
            return false;
        }
        // The worker runs the session's existing MTProto pacing. The native ledger
        // accounts for every granted operation and applies the shared host quota.
        auto pace = spec.pace;
        if (got.gate.decision->max_rate > 0)
            pace.min_delay = std::max(pace.min_delay, 1.0 / got.gate.decision->max_rate);
        pace.max_delay = std::max(pace.max_delay, pace.min_delay);
        try {
            Pacer::Slot slot(engine_.pacer_, host, pace, stopped, [&] {
                if (engine_.options_.request_time && engine_.options_.request_time() < 0.001)
                    throw HostUnavailable(host, "acquisition_stopped");
            });
            ++grants;
            run.add(host, "requests");
            return true;
        } catch (const HostUnavailable&) {
            refused = true;
            return false;
        }
    };
    json::Value result;
    try {
        result =
            run.call_worker(*worker, compat::mtproto::poll, std::move(args), recipe.duration_seconds, stopped, permit);
    } catch (const std::exception&) {
        run.refuse(seed.url, compat::mtproto::partial, "session worker did not finish the bounded poll");
        return;
    }
    const auto* events = result.find("events");
    const auto outcome = result.str("outcome");
    if (!events || !events->is_array() || events->size() > static_cast<size_t>(limit) ||
        (outcome != "done" && outcome != "deferred" && outcome != "incomplete") || (!grants && events->size()) ||
        json::dump(*events).size() > static_cast<size_t>(bytes_limit)) {
        run.refuse(seed.url, compat::mtproto::invalid_batch);
        return;
    }
    const auto retry = result.integer("retry_after", 0);
    if (retry > 0 && retry <= 31 * 86400) {
        engine_.pacer_.throttled(host, spec.pace, 0, std::to_string(retry));
        run.add(host, "throttled");
    }
    if (refused || outcome == "deferred")
        run.refuse(seed.url, compat::mtproto::deferred);
    else if (outcome == "incomplete")
        run.refuse(seed.url, compat::mtproto::partial);
    for (const auto& frame : events->as_array()) {
        if (stopped()) break;
        const auto peer = frame.str("peer");
        const auto channel = frame.str("channel");
        const auto position = frame.integer("position", -1);
        const auto previous = cursor.integer(peer, 0);
        const auto* wire = frame.find("item");
        try {
            if (!mtproto_peer(peer) ||
                std::find(recipe.channels.begin(), recipe.channels.end(), channel) == recipe.channels.end() ||
                (frame.has("position") && position <= previous) || (!wire && position < 1))
                throw std::invalid_argument("invalid MTProto progress");
            auto advance = [&] {
                if (position > 0) {
                    cursor.set(peer, static_cast<long long>(position));
                    engine_.state_.control_set(compat::mtproto::cursor, scope, json::dump(cursor));
                }
            };
            if (!wire) {
                advance();
                continue;
            }
            auto item = mtproto_record(*wire, peer, recipe, spec.source_id());
            const auto message = item.provider.integer("id");
            if (ascii_lower(item.author.str("handle")) != channel || message <= previous ||
                (position > 0 && position != message) || (!public_audio && item.media.has("audio_key")))
                throw std::invalid_argument("invalid MTProto worker item checkpoint");
            const auto raw_bytes = json::dump(item.provider);
            RawBody raw{sha256_hex(raw_bytes), "application/json", raw_bytes, spec.record_source};
            got.response = {};
            got.response.url = got.response.final_url = item.url;
            got.response.headers["content-type"] = "application/json";
            got.response.body = raw_bytes;
            const auto key = compat::mtproto::item_key + item.item_id;
            const auto known = engine_.state_.item(spec.watch_id, key);
            Extracted extracted{
                item.title, item.published,          "", item.body, "und", "undetermined", std::move(item.links),
                {},         compat::records::channel};
            if (engine_.emit_extracted(run, site, key, known, true, item.url, "", got, std::move(extracted), raw,
                                       "utf-8", &item, nullptr, nullptr, advance) &&
                !engine_.options_.stage_items) {
                std::lock_guard<std::mutex> lock(run.mu);
                run.raw.push_back(std::move(raw));
            }
        } catch (const std::exception&) {
            run.refuse(seed.url, compat::mtproto::partial, "message or checkpoint could not be staged");
            break;
        }
    }
}

}  // namespace ghn
