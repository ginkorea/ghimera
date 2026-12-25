#include "browser_log.hpp"

#include <algorithm>

#include "attended.hpp"
#include "record_json.hpp"
#include "record_shapes.hpp"
#include "run_steps.hpp"
#include "util.hpp"

namespace ghn {

using json::Value;

namespace {

Value row_of(const char* event, const std::string& reason, const std::string& url, const std::string& detail, double seconds) {
    auto row = ai::step(event, reason, {{"url", utf8_sanitize(url)}, {"latency_seconds", std::max(0.0, seconds)}});
    if (const auto said = collapse(utf8_sanitize(detail)); !said.empty()) row.set("detail", py_prefix(said, 400));
    return row;
}

}  // namespace

void BrowserLog::rendered(const std::string& url, const Value& render, double seconds) {
    auto row = row_of("render", "isolated_render_complete", url, "", seconds);
    row.set("route", "devtools_isolated");
    row.set("rendered", render);
    // The record holds the page and its files. One that is over the log's limit is named, not kept.
    if (static_cast<long long>(record::canonical(row).size()) + 4096 > max_row_bytes())
        row = row_of("policy", "isolated_render_complete", url, "html " + render.str("html_sha256") + ", " + std::to_string(render.find("resources")->size()) +
                                                                    " files; the record is over journal.max_record_bytes", seconds);
    enter(std::move(row));
}

void BrowserLog::render_refused(const std::string& url, const std::string& code, const std::string& detail, double seconds) {
    auto row = row_of("render", code, url, detail, seconds);
    row.set("route", "devtools_isolated");
    row.set("refusal", code);
    enter(std::move(row));
}

void BrowserLog::browser_move(const std::string& url, const Value& policy) {
    auto row = row_of("policy", "browser_source_action_reserved", url, "", 0);
    row.set("browser_action", ai::fields({{"schema", "ghimera.browser-source-action/1"}, {"action", "main_frame_navigation"}, {"url", url},
                                          {"policy_digest", record::digest(policy)}, {"target_id", policy.str("target_id")}}));
    enter(std::move(row));
}

void BrowserLog::seen_in_browser(const std::string& url, const BrowserCapture& seen, double seconds) {
    auto row = row_of("fetch", "route_result", url, "", seconds);
    row.set("route", "human_browser_dom");
    row.set("bytes_read", seen.bytes_read);
    row.set("human_browser", seen.evidence);
    enter(std::move(row));
}

void BrowserLog::browser_refused(const std::string& url, const CaptureRefused& why, double seconds) {
    auto row = row_of("fetch", why.stopped ? "request_cancelled" : why.code(), url, why.detail(), seconds);
    row.set("route", "human_browser_dom");
    row.set("bytes_read", why.bytes_read);
    row.set("refusal", why.code());
    row.set("human_assistance", why.helped);
    enter(std::move(row));
}

}  // namespace ghn
