// The settings of the two browsers and the records of what they gave: checked when they are read and
// when they are made, and again over a whole run's log. The shapes, field orders and digests are those
// of ghimera.browser_types, human_browser_types and human_browser_validation, so a record made by
// either version is checked by the same rules. A record of this collector's own driver says so.
#pragma once
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "json.hpp"

namespace ghn::browser {

inline constexpr const char* kDriver = "ghimera-devtools/1";
inline constexpr const char* kResponseStream = "ghimera-devtools-response-stream/1";
inline constexpr const char* kDocx = "application/vnd.openxmlformats-officedocument.wordprocessingml.document";

// Each throws record::RecordError naming what is wrong.
json::Value sealed_policy(const json::Value& table);  // [browser]
json::Value human_policy(const json::Value& table);   // [human_browser]

// Whether the person's browser settings let the collector open `url`.
bool permits(const json::Value& human, const std::string& url);
bool is_barrier(const std::string& refusal);  // a login, a paywall or a human check

// The decoded path, unless a server could read it as another one.
std::optional<std::string> safe_path(const std::string& url);

std::string essence(const std::string& content_type);  // "Text/HTML; charset=x" is text/html
// What the bytes show of the format they are said to have; empty when they do not show it.
std::string media_seen(const std::string& body, const std::string& type);

// The address a redirect leads to, when it names exactly one.
std::string redirect_target(const std::string& url, const std::vector<std::pair<std::string, std::string>>& headers);

// A chimera.browser-render/1 record: by itself, and under its settings when these are given.
void check_render(const json::Value& render, const json::Value* policy = nullptr, int max_redirects = -1);
// A page, download or shown document from a person's browser, under the settings it was read with.
void check_capture(const json::Value& evidence, const json::Value& policy);
inline std::string capture_digest(const json::Value& proof) {
    return proof.str(proof.str("acquisition") == "browser_dom" ? "dom_sha256" : "file_sha256");
}
void check_capture_body(const std::string& body, const json::Value& evidence);
void check_tor_proof(const json::Value& tor);  // the probe's own record
// The command line a browser must have been started with to go through Tor and nowhere else.
void check_tor_switches(const json::Value& arguments, const json::Value& tor_policy);
// A request for a person's help, under the settings.
void check_assistance(const json::Value& request, const json::Value& policy);

// Over a run's rows in order: every capture fits the run's settings, is counted once, and every move of a
// checked browser was entered in the log before it was made.
void check_rows(const json::Value& config, const std::vector<const json::Value*>& rows);

}  // namespace ghn::browser
