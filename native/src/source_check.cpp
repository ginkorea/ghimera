#include "source_check.hpp"

#include <algorithm>
#include <map>
#include <set>
#include <stdexcept>

#include "browser_records.hpp"
#include "record_json.hpp"
#include "record_shapes.hpp"
#include "source_feeds.hpp"
#include "source_rules.hpp"
#include "source_versions.hpp"
#include "url.hpp"
#include "util.hpp"

namespace ghn::ai {

using json::Value;
using record::given;

namespace {

void holds(bool good, const char* why) {
    if (!good) throw std::invalid_argument(why);
}
const Value* part(const Value& from, const char* key) { return given(from, key) ? from.find(key) : nullptr; }

struct SourceCheck {
    const Value& config;
    const StepRows& rows;
    std::vector<Value> sessions;

    bool told(const char* key, const Value& value) const {
        return std::any_of(rows.begin(), rows.end(), [&](const auto* row) { const auto* one = part(*row, key); return one && *one == value; });
    }
    bool selected(const Value& use, const std::string& url) const {
        return std::any_of(sessions.begin(), sessions.end(), [&](const auto& policy) { return session_permits(policy, url) && session_use(policy, url) == use; });
    }

    void row(size_t place) const {
        const auto& r = *rows[place];
        const auto url = r.str("url");
        if (const auto* use = part(r, "source_session")) holds(r.str("event") == "fetch" && selected(*use, url), "a session was used that the recipe does not give this page");
        if (const auto* way = part(r, "transport"); way && (r.str("route") == "http" || r.str("route") == "tor")) {
            const auto host = url_host(url);
            const auto* rules = part(config, "transport");
            holds(way->str("mode") == (rules ? transport_route(*rules, host) : "direct") && (way->str("network_class") == "onion") == ends_with(host, ".onion") && (way->str("mode") == "tor") == (r.str("route") == "tor"),
                  "a page was asked for over another route than the recipe says");
        }
        if (const auto* feed = part(r, "source_feed")) holds(part(config, "source_feeds") && *feed->find("policy") == *config.find("source_feeds") && feed->str("source_url") == url, "a feed was read under other settings");
        if (const auto* file = part(r, "local_input"))
            holds(part(config, "local_inputs") && file->str("policy_digest") == record::digest(*config.find("local_inputs")) && file->str("source_id") == url && file->integer("size_bytes") == r.integer("bytes_read"), "a file of the owner's was taken in under other settings");
        if (const auto* use = part(r, "source_refresh")) {
            const auto asked = std::any_of(rows.begin(), rows.begin() + static_cast<long>(place), [&](const auto* one) { return one->str("event") == "fetch" && one->str("url") == url && one->integer("status") == 304 && !given(*one, "refusal"); });
            holds(part(config, "source_refresh") && use->str("policy_sha256") == source_refresh_identity(*config.find("source_refresh")) && r.str("event") == "policy" && use->str("source_url") == url && asked,
                  "a kept original was used without the site's word that it still holds");
        }
    }

    void page(const KeptPage& p) const {
        const auto* extracted = p.about.find("extracted");
        const auto *human = part(p.about, "human_browser"), *own = part(p.about, "local_input"), *rendered = part(p.about, "rendered"), *use = part(p.about, "source_session"), *refresh = part(p.about, "source_refresh");
        for (const char* key : {"local_input", "rendered", "source_refresh"})
            if (const auto* one = part(p.about, key)) holds(told(key, *one), "how a page was come by is not in the log");
        const bool plain = !part(p.about, "transport") && !rendered && !use && !refresh;
        if (human) {
            browser::check_capture_body(p.raw, *human);
            holds(human->str("final_url") == p.url && plain && !own, "a page of a person's browser claims to be another");
        }
        holds(starts_with(p.url, "urn:ghimera:local:") == (own != nullptr), "a file of the owner's without its import");
        if (own) holds(own->str("source_id") == p.url && own->str("sha256") == p.sha256 && plain, "a file of the owner's claims to come from a site");
        if (use) holds(use->str("request_url") == p.url && selected(*use, p.url), "a page's session is not the recipe's");
        if (refresh) holds(refresh->str("source_url") == p.url && refresh->str("source_sha256") == p.sha256, "a kept original belongs to another page");
        if (rendered) holds(rendered->str("source_url") == p.url && rendered->str("source_sha256") == p.sha256, "what a browser made of a page belongs to another");
        if (p.parsed_as == "extraction" && p.parse.is_object()) holds((rendered ? rendered->str("html_sha256") : "") == p.parse.str("rendered_sha256"), "a page was read from something else than its browser made");
        if (p.parsed_as == "source_feed" && p.parse.is_object())
            holds(read_feed(p.raw, p.url, p.parse.str("content_type"), *p.parse.find("policy")) == p.parse && p.text == feed_text(p.parse), "a feed does not say what was read from it");
        if (p.parsed_as == "document_parse" && p.parse.is_object()) {
            const auto* policy = part(config, "document_extraction");
            holds(policy && p.parse.str("config_digest") == record::digest(*policy), "a file was read under another [document_extraction]");
        }
        if (const auto* scan = extracted ? part(*extracted, "pdf_transcription") : nullptr) {
            holds(part(config, "pdf_transcription") && *scan->find("config") == *config.find("pdf_transcription") && scan->str("source_sha256") == p.sha256 && scan->str("source_url") == p.url && starts_with(p.raw, "%PDF-"),
                  "a scan was read under other settings, or is another file");
            for (const auto& one : scan->find("pages")->as_array())
                for (const auto& call : one.find("calls")->as_array())
                    holds(std::any_of(rows.begin(), rows.end(), [&](const auto* r) { return r->str("url") == p.url && given(*r, "transcription_call") && *r->find("transcription_call") == call; }), "a scan's reading is not in the log");
        }
        const auto* images = p.about.find("images");
        if (!images || !images->size()) return;
        const auto* visuals = part(config, "visuals");
        std::set<std::string> seen;
        for (const auto& image : images->as_array()) {
            const auto& from = *image.find("candidate");
            holds(visuals && from.str("parent_url") == p.url && from.str("parent_sha256") == p.sha256 && seen.insert(image.str("sha256")).second && sha256_hex(record::unpack(image.str("raw"))) == image.str("sha256"), "a picture belongs to another page");
        }
    }
};

}  // namespace

void check_sources(const Value& config, const StepRows& rows, const std::vector<std::shared_ptr<const KeptPage>>& pages, const Value* graph) {
    const auto* sessions = config.find("source_sessions");
    const SourceCheck check{config, rows, sessions && sessions->is_array() ? read_sessions(*sessions) : std::vector<Value>{}};
    for (size_t i = 0; i < rows.size(); ++i) check.row(i);
    browser::check_rows(config, rows);
    // Bind both directions. A matching URL and digest cannot silently turn
    // an attended capture into an ordinary fetch by dropping its metadata.
    std::map<std::string, const Value*> captures;
    std::set<std::pair<std::string, std::string>> observed;
    for (const auto* row : rows) if (const auto* proof = part(*row, "human_browser")) {
        captures.emplace(proof->str("capture_id"), proof);
        observed.emplace(proof->str("final_url"), browser::capture_digest(*proof));
    }
    const auto verify = [&](const Value& document, const std::string& url, const std::string& digest) {
        if (const auto* proof = part(document, "human_browser")) {
            const auto found = captures.find(proof->str("capture_id"));
            holds(found != captures.end() && *found->second == *proof && proof->str("final_url") == url &&
                  browser::capture_digest(*proof) == digest, "browser evidence does not match its capture");
        } else holds(observed.empty() || !observed.contains({url, digest}), "browser capture provenance is missing");
    };
    for (const auto& page : pages) {
        verify(page->about, page->url, page->sha256);
        check.page(*page);
    }
    // Retained nodes are verified against the original run by Check::retained.
    if (graph && given(*graph, "nodes"))
        for (const auto& node : graph->find("nodes")->as_array())
            if (!given(node, "retained_source"))
                verify(node, node.str("source_url"), node.str("content_sha256"));
}

}  // namespace ghn::ai
