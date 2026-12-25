#include "ability_context.hpp"
#include "picture_ability.hpp"

#include "documents.hpp"
#include "picture_words.hpp"
#include "reader.hpp"
#include "record_json.hpp"
#include "sink.hpp"
#include "run_context.hpp"

namespace ghn {

void capture_pictures(ReadItem& item) {
    if (!item.positions.empty())
        item.refs = PictureAbility(item.engine).capture_refs(item.run, item.site, item.identity, item.digest,
            item.published, item.positions, item.language, item.readings);
}

json::Value PictureAbility::capture_refs(Run& run, const Site& site, const std::string& item, const std::string& digest,
                                 const std::string& published_at, const std::vector<MediaPosition>& positions,
                                 const std::string& language, json::Value* readings) {
    auto refs = json::Value::array();
    if (positions.empty()) return refs;
    const auto decision = engine_.options_.media_admissions ?
        engine_.options_.media_admissions->find(run.spec.record_source, item, digest) : std::nullopt;
    if (!decision || !engine_.options_.media_store) {
        auto event = json::Value::object();
        event.set("source", run.spec.record_source);
        event.set("item_id", item);
        event.set("content_sha256", digest);
        event.set("filed_month", utc_day(parse_instant(published_at).value_or(engine_.pacer_.now())).substr(0, 7) + "-01");
        {
            std::lock_guard<std::mutex> lock(run.mu);
            run.media_pending.push_back(std::move(event));
        }
        run.count(site, "media_admission_pending", static_cast<int>(positions.size()));
        return refs;
    }
    Site attachment;
    attachment.via_tor = site.via_tor;
    attachment.tor = site.tor;
    attachment.user_agent = site.user_agent;
    attachment.ports = site.ports;
    attachment.robots = site.robots;
    attachment.robots.mode = "honor";
    attachment.hosts = site.hosts;
    attachment.session_headers = site.session_headers;
    for (const auto& seed : site.seeds) attachment.hosts.push_back(url_host(seed.url));
    attachment.hosts.insert(attachment.hosts.end(), site.media.hosts.begin(), site.media.hosts.end());
    auto& store = *engine_.options_.media_store;
    const auto catalog = "watch_media:" + store.identity();
    const bool held = *decision != MediaDecision::allow;
    for (const auto& position : positions) {
        if (engine_.options_.cancelled && engine_.options_.cancelled()) break;
        if (!engine_.options_.media_admissions->find(run.spec.record_source, item, digest)) break;
        const auto host = public_http_host(position.url);
        if (!held && (!attachment.allows(host) || !engine_.decisions_.gate(run.spec.record_source, host).ok)) {
            auto ref = json::Value::object();
            ref.set("ordinal", position.ordinal);
            ref.set("kind_index", position.kind_index);
            ref.set("kind", position.kind);
            ref.set("url", position.url);
            ref.set("outcome", "url_refused");
            refs.push(std::move(ref));
            run.count(site, "media_url_refused");
            continue;
        }
        const auto cache_key = sha256_hex(run.spec.record_source + "\n" + item + "\n" + digest + "\n" +
                                         run.spec.digest + "\n" + std::to_string(position.ordinal));
        if (!held) {
            if (auto known = engine_.state_.control_get(catalog, cache_key)) {
                refs.push(json::parse(*known));
                if (readings)
                    if (auto read = engine_.state_.control_get("picture_words:" + store.identity(), cache_key)) readings->push(json::parse(*read));
                continue;
            }
        }
        auto reader = [&](std::FILE* output, long long cap) {
            auto got = engine_.get(run, attachment, position.url, {}, false, output, cap);
            return got.ok ? std::move(got.response) : Response{};
        };
        const auto& reading = site.media.pictures ? site.media.pictures->reading : std::nullopt;
        const auto inspect = [&](const std::string& body, const std::string&) -> std::string {
            json::Value found;
            const auto outcome = read_picture(run, site, position.url, body, language, found);
            if (outcome.empty() && readings) {
                found.set("ordinal", position.ordinal);
                engine_.state_.control_set("picture_words:" + store.identity(), cache_key, json::dump(found));
                readings->push(std::move(found));
            }
            return outcome;
        };
        auto ref = capture_media(position, *decision, reader, engine_.options_.media_spool_directory, store, engine_.state_, reading ? InspectPicture(inspect) : InspectPicture());
        const auto outcome = ref.str("outcome");
        if (outcome == "stored" || outcome == "stored_dedup")
            engine_.state_.control_set(catalog, cache_key, json::dump(ref));
        refs.push(std::move(ref));
        run.count(site, "media_" + outcome);
    }
    return refs;
}

std::string PictureAbility::read_picture(Run& run, const Site& site, const std::string& url, const std::string& body, const std::string& language, json::Value& found) {
    const auto& wanted = *site.media.pictures->reading;
    auto* documents = engine_.options_.documents;
    docs::WordRules rules;
    rules.segmentation = wanted.page_segmentation;
    rules.min_confidence = wanted.min_word_confidence;
    rules.max_words = wanted.max_words;
    rules.max_chars = wanted.max_chars;
    rules.limits = ai::fields({{"max_pixels", wanted.max_pixels}, {"min_width", 1}, {"min_height", 1}, {"image_types", json::Array{"image/png", "image/jpeg", "image/webp"}}});
    try {
        if (!documents || !documents->reads_pictures()) throw std::runtime_error("the collector has no --documents file with a tesseract_library");
        rules.limits.set("max_image_bytes", documents->settings().max_input_bytes);
        if (wanted.words) rules.languages = docs::ocr_languages(wanted.language_routes, wanted.fallback_languages, language, true);
        for (const auto& one : rules.languages) documents->language_digest(one);
    } catch (const std::exception& e) {
        run.refuse(url, "picture_not_checked", e.what());
        return "store_failed";  // one of record_media's own words, which has it tried again
    }
    try {
        long long omitted = 0;
        auto ocr = docs::read_words(*documents, body, rules, engine_.options_.cancelled, &omitted);
        found = ai::fields({{"ocr", std::move(ocr)}, {"omitted_words", omitted}});
        return "";
    } catch (const docs::DocumentError& e) {
        run.refuse(url, "unsafe_picture", e.what());
        return "not_media";
    }
}

}  // namespace ghn
