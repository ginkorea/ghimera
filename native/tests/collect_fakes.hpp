// Made-up pages, vectors and models for runs that answer a question.
#pragma once
#include <cmath>
#include <map>
#include <mutex>

#include "ai_client.hpp"
#include "collect.hpp"
#include "fake_service.hpp"
#include "record_json.hpp"
#include "testing.hpp"
#include "util.hpp"

using namespace ghn;
using namespace ghn::ai;

const std::string kHost = "https://example.org/";

inline double part(const std::string& digest, size_t at) { return std::stoull(digest.substr(at, 8), nullptr, 16) / 4294967296.0 - 0.5; }

// The vector the Python run's made-up server gives a text.
inline std::vector<double> vector_of(const std::string& text) {
    const auto digest = sha256_hex(text);
    const double near = utf8_casefold(text).find("ports") != std::string::npos ? 1 : 0;
    return {near + part(digest, 0), part(digest, 8), part(digest, 16), part(digest, 24)};
}

inline ServiceResponse vectors_for(const std::string& body, bool coarse = false) {
    const auto request = json::parse(body);
    json::Array data;
    for (const auto& text : request.find("input")->as_array()) {
        auto vector = vector_of(text.as_string());
        if (coarse) for (auto& x : vector) x = std::nearbyint(x * 256) / 256;  // as a store holds them
        data.push_back(fields({{"object", "embedding"}, {"index", data.size()}, {"embedding", json::Array(vector.begin(), vector.end())}}));
    }
    return FakeWire::json(json::dump(fields({{"object", "list"}, {"model", request.str("model")}, {"data", data}, {"usage", fields({{"prompt_tokens", 4}, {"total_tokens", 4}})}})));
}

inline std::string completion(const json::Value& content) {
    return json::dump(fields({{"id", "x"}, {"model", "fixture-model"},
                              {"choices", json::Array{fields({{"index", 0}, {"message", fields({{"role", "assistant"}, {"content", json::dump(content)}})}, {"finish_reason", "stop"}})}},
                              {"usage", fields({{"prompt_tokens", 7}, {"completion_tokens", 5}, {"total_tokens", 12}})}}));
}

inline json::Value reading(const std::string& decision = "accept", const std::string& relevance = "") {
    auto out = fields({{"decision", decision}, {"kind", "news"}, {"publisher", "unknown"}, {"language", "en"}, {"reason", "said " + decision}});
    if (!relevance.empty()) out.set("relevance", relevance);
    return out;
}

struct MadeUpSite : PageSource {
    std::map<std::string, json::Value> pages;
    std::function<void(const std::string&)> asked;
    std::vector<std::string> fetched;
    std::mutex mu;

    KeptPage fetch(const std::string& url, const Scope&, StepLog& log, RunSpend& spend) override {
        if (asked) asked(url);
        ++spend.fetches;
        const auto found = pages.find(url);
        {
            std::lock_guard lock(mu);
            fetched.push_back(url);
        }
        if (found == pages.end()) {
            log.append(step("fetch", "fetch_failed", {{"url", url}, {"route", "http"}, {"refusal", "fetch_failed"}, {"detail", "HTTP 404"}}));
            throw PageRefused("fetch_failed", "HTTP 404");
        }
        KeptPage page;
        page.url = found->second.str("url");
        page.raw = found->second.str("raw");
        page.sha256 = sha256_hex(page.raw);
        spend.bytes_read += static_cast<long long>(page.raw.size());
        log.append(step("fetch", "route_result", {{"url", url}, {"route", "http"}, {"status", 200}, {"bytes_read", page.raw.size()}}));
        return page;
    }
    void read(KeptPage& page) override {
        const auto& found = pages.at(page.url);
        if (found.str("text").empty()) throw PageRefused("extraction_failed", "the page has no text");
        page.title = found.str("title");
        page.text = found.str("text");
        page.language = found.str("language");
        if (!found.find("canonical_url")->is_null()) page.canonical_url = found.str("canonical_url");
        for (const auto& link : found.find("links")->as_array()) page.links.push_back({link.as_array()[0].as_string(), link.as_array()[1].as_string(), 0});
        page.parse = *found.find("parse");
    }
    void add(const std::string& name, const std::string& text, const std::vector<std::string>& links = {}, const std::string& raw = "") {
        json::Array all;
        for (const auto& link : links) all.push_back(json::Array{link.find("//") == std::string::npos ? kHost + link : link, link});
        const auto body = raw.empty() ? name + text : raw;
        pages[kHost + name] = fields({{"url", kHost + name}, {"raw", body}, {"title", name}, {"text", text}, {"language", "en"}, {"canonical_url", json::Value()}, {"links", all},
                                      {"parse", fields({{"schema", "chimera.extraction-evidence/1"}, {"source_sha256", sha256_hex(body)}, {"source_url", kHost + name}, {"text_sha256", sha256_hex(text)},
                                                        {"config_digest", sha256_hex("")}, {"parser_revision", "r1"}, {"encoding", "utf-8"}, {"decode_replacements", 0}, {"selection", "generic"},
                                                        {"profile_id", {}}, {"locators", json::Array{}}, {"missing_fields", json::Array{}}, {"declared_language", {}}, {"language_confidence", 1.0},
                                                        {"language_margin", 1.0}, {"language_sample_chars", 1}, {"language_hint_disagrees", false}, {"raw_markdown_sha256", sha256_hex(text)}, {"omitted_links", 0}})}});
    }
};

// A kept answer holds how long its call took, and its digest goes into later rows, so no call takes any time here.
struct Timeless : AiModel {
    ModelClient client;
    explicit Timeless(const ModelService& service, ServiceWire& wire, long long max_input_chars = 0) : client(service, wire, max_input_chars) {}
    ModelReply ask(const std::vector<ModelMessage>& messages, const json::Value& schema, const std::string& operation) override {
        try {
            auto reply = client.ask(messages, schema, operation);
            reply.evidence.set("latency_seconds", 0.0);
            return reply;
        } catch (AiCallError& e) {
            e.evidence.set("latency_seconds", 0.0);
            throw;
        }
    }
    std::string identity() const override { return client.identity(); }
};

inline void still(json::Value& value) {
    if (value.is_array()) for (auto& one : value.as_array()) still(one);
    if (!value.is_object()) return;
    const auto copy = value;
    for (const auto& [name, _] : copy.members()) {
        if (name == "latency_seconds") value.set(name, 0.0);
        else if (name == "detail") value.set(name, "");
        else still(*value.find(name));
    }
    if (value.has("result") && value.has("result_sha256")) value.set("result_sha256", record_digest(*value.find("result")));
}

// Whether the rows, without the clock, are those of a recorded run ([event, digest] each).
inline void same_rows(const StepRows& rows, const json::Value& recorded, const std::string& name, const std::function<void(json::Value&)>& more = [](json::Value&) {}) {
    const auto& expected = recorded.as_array();
    CHECK_EQ(rows.size(), expected.size());
    const auto event_of = [&](size_t i) { return i < expected.size() ? expected[i].as_array()[0].as_string() : ""; };
    for (size_t i = 0; i < std::min(rows.size(), expected.size()); ++i) {
        // Batches of one page are sent together, so their rows stand in the order the answers came.
        size_t first = i, last = i;
        if (event_of(i) == "encoding") {
            while (first > 0 && event_of(first - 1) == "encoding") --first;
            while (event_of(last + 1) == "encoding") ++last;
        }
        bool found = false;
        std::string got;
        for (size_t j = first; j <= last && !found; ++j) {
            auto row = *rows[j];
            still(row);
            more(row);
            row.set("sequence", i);
            got = record_json(row);
            found = sha256_hex(got) == expected[i].as_array()[1].as_string();
        }
        if (found) continue;
        ++ghn_test::failures();
        std::cerr << "  row " << i << " of " << name << " (" << event_of(i) << ") differs: " << got << "\n";
        break;
    }
}
