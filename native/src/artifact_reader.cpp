#include "artifact_reader.hpp"
#include "artifact_cache.hpp"
#include "state.hpp"
#include "url.hpp"
#include "util.hpp"

#include <algorithm>
#include <charconv>

namespace ghn::artifacts {
Session::Session(Visit& v, const Seed& s)
    : visit(v), seed(s), settings(s.artifact), expanded(settings.integer("max_expanded_bytes")),
      dedicated(v.spec.watch_id.starts_with("mission-") &&
                v.state.control_get("delegation-owner", v.spec.watch_id).has_value()),
      left(settings.integer("max_bytes")) {}

void Session::progress() {
    ensure(!visit.stopped(), "artifact_stopped");
    ensure(emitted < visit.site.max_items_per_run, "artifact_item_limit");
    if (dedicated) ensure(!visit.state.control_get("delegation-full", visit.spec.watch_id), "record_limit");
}
File Session::fetch(const std::string& name, std::optional<Range> range, const PinnedInput* prior) {
    progress();
    ensure(++requests <= settings.integer("max_objects"), "artifact_object_limit");
    ensure(requests <= visit.site.max_pages_per_run, "artifact_request_limit");
    if (!name.empty()) {
        const auto& approved = settings.find("members")->as_array();
        ensure(safe_name(name) &&
                   std::any_of(approved.begin(), approved.end(), [&](auto& s) { return s.as_string() == name; }),
               "artifact_member_refused");
    }
    File f;
    f.url = name.empty() ? seed.url : url_join(seed.url, name);
    Headers headers{{"Accept-Encoding", "identity"}};
    std::string coordinates;
    ensure(left > 0, "artifact_byte_limit");
    long long cap = std::min(left, visit.spec.max_body_bytes);
    if (range) {
        ensure(range->start >= 0 && range->start <= (1LL << 52) && range->size > 0 && range->size <= cap,
               "artifact_range_limit");
        cap = range->size;
        coordinates = std::to_string(range->start) + "-" + std::to_string(range->start + range->size - 1);
        headers.emplace_back("Range", "bytes=" + coordinates);
    }
    if (prior && (range || prior->original.body.size() > static_cast<size_t>(cap) ||
                  sha256_hex(prior->original.body) != prior->original.sha256))
        prior = nullptr;
    if (prior) headers.emplace_back("If-None-Match", prior->etag);
    if (auto pins = settings.find("local_sha256")) {
        f.got.gate = visit.gate(f.url);
        ensure(f.got.gate.ok, "artifact_local_refused");
        local_read(f, *pins, range, std::min(left, visit.spec.max_body_bytes));
    } else
        f.got = visit.fixed(f.url, headers, cap);
    auto& r = f.got.response;
    ensure(f.got.ok && direct_response(r, f.url), "artifact_unavailable");
    const auto bytes = static_cast<long long>(r.body.size());
    ensure(!r.truncated && bytes <= cap, "artifact_byte_limit");
    left -= bytes;
    visit.count("artifact_objects");
    visit.count("artifact_bytes", static_cast<int>(bytes));
    if (prior && r.status == 304) {
        if (bytes || !reusable_validator(r) || r.header("etag") != prior->etag ||
            (!r.content_type().empty() && r.content_type() != prior->original.content_type)) {
            visit.count("artifact_validator_fallback");
            return fetch(name);
        }
        f.raw = prior->original;
        f.validated_from = prior->acquired_at;
        // The transfer saved bytes, but each independent import must still
        // have authority and budget for the complete original.
        left -= static_cast<long long>(f.raw.body.size());
        visit.count("artifact_revalidated_bytes", static_cast<int>(f.raw.body.size()));
        return f;
    }
    if (range) {
        const auto prefix = "bytes " + coordinates + "/", actual = r.header("content-range");
        ensure(r.status == 206 && actual.starts_with(prefix) && bytes == range->size, "artifact_range_mismatch");
        long long total = 0;
        const auto end = actual.data() + actual.size();
        const auto parsed = std::from_chars(actual.data() + prefix.size(), end, total);
        ensure(parsed.ec == std::errc{} && parsed.ptr == end && total >= range->start + bytes,
               "artifact_range_mismatch");
    } else
        ensure(r.status == 200, "artifact_unavailable");
    f.raw = {sha256_hex(r.body), r.content_type(), std::move(r.body), visit.spec.record_source};
    return f;
}

void Session::emit(const File& file, std::string locator, std::string text, Value info, std::string stable) {
    progress();
    ensure(emitted < settings.integer("max_objects"), "artifact_object_limit");
    ensure(!locator.empty() && locator.size() <= 2048 && utf8_sanitize(text) == text, "artifact_invalid_projection");
    info.set("input", settings.has("local_sha256") ? "local" : "http");
    info.set("format", settings.str("format"));
    info.set("locator", locator);
    info.set("source_sha256", file.raw.sha256);
    if (!file.validated_from.empty()) {
        info.set("validated_from", file.validated_from);
        info.set("original_content_type", file.raw.content_type);
    }
    info.set("source_bytes", static_cast<long long>(file.raw.body.size()));
    EventRecord event;
    event.key = visit.site.site_id + ":artifact:" + sha256_hex(seed.url + "\n" + (stable.empty() ? locator : stable));
    event.url = file.url;
    event.title = locator;
    event.body = std::move(text);
    event.provider = Value::object();
    // Appending to a container must not republish an unchanged capture or row.
    if (info.has("record_sha256"))
        event.revision = info.str("record_sha256");
    else if (info.has("row") && info.has("key"))
        event.revision = sha256_hex(json::dump(json::Array{info.str("release"), info.str("key")}));
    else if (info.has("descriptor_sha256") || info.has("playlist_sha256")) {
        auto revision = info;
        revision.erase("descriptor_sha256");
        revision.erase("playlist_sha256");
        event.revision = sha256_hex(canonical_bytes(revision));
    } else
        event.revision = sha256_hex(canonical_bytes(info));
    event.provider.set("artifact", std::move(info));
    if (auto meta = event.provider.find("artifact")) event.language = meta->str("language");
    event.defer_validators = true;
    Extracted content;
    content.title = event.title;
    content.body = event.body;
    content.method = "artifact";
    content.language = visit.site.extraction.language.empty() ? "und" : visit.site.extraction.language;
    if (!event.language.empty()) content.language = event.language;
    content.language_source = content.language == "und" ? "undetermined" : "declared";
    visit.candidate();
    if (visit.keep(event.key, visit.state.item(visit.spec.watch_id, event.key), file.url, file.got, std::move(content),
                   file.raw, event)) {
        ++emitted;
        if (!batching) visit.flush_after(emitted);
        if (saved.insert(file.raw.sha256).second) visit.keep_raw(file.raw);
        visit.count("artifact_records");
    }
}
bool Session::isolated_batch() const {
    return !dedicated && visit.spec.sites.size() == 1 && !visit.spec.duplicates;
}

void Session::emit_rows(const File& file, std::vector<Row> rows, const std::function<void()>& checkpoint) {
    if (rows.empty()) return;
    auto write = [&] {
        for (auto& row : rows)
            emit(file, std::move(row.locator), std::move(row.text), std::move(row.info), std::move(row.identity));
    };
    // Batch only isolated files, without concurrent site locks or a research handoff.
    if (!isolated_batch() || (rows.size() == 1 && !checkpoint)) return write();
    const auto before = emitted;
    std::optional<Failure> stopped;
    batching = true;
    visit.stage_rows(file.raw, [&] {
        try {
            write();
            if (checkpoint) checkpoint();
        } catch (const Failure& e) {
            stopped = e;
        }
    });
    batching = false;
    // A delivery may only drain committed outbox entries.
    if (emitted / 2000 != before / 2000) visit.flush_after(2000);
    if (stopped) throw *stopped;
}
Value parse_json(std::string_view text) {
    try {
        return json::parse(std::string(text));
    } catch (const std::runtime_error&) {
        throw Failure{"artifact_invalid_json"};
    }
}
void Reader::read(Visit& visit, const Seed& seed) {
    Session session(visit, seed);
    try {
        if (session.settings.has("target"))
            archive(session);
        else if (session.settings.has("key"))
            bulk(session);
        else if (session.settings.has("max_segments"))
            media(session);
        else
            structured(session);
        visit.count("artifact_complete");
    } catch (const Failure& f) {
        visit.refuse(seed.url, f.reason);
    } catch (const std::invalid_argument&) {
        visit.refuse(seed.url, "artifact_malformed");
    }
}
}  // namespace ghn::artifacts
