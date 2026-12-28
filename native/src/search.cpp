#include "compat/external.hpp"
#include "search.hpp"

#include "compat/index.hpp"
#include "credentials.hpp"
#include "refusals.hpp"

#include <arpa/inet.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <set>
#include <thread>

#include "fetch.hpp"
#include "html.hpp"
#include "recall.hpp"
#include "rx.hpp"
#include "tor.hpp"
#include "url.hpp"

namespace ghn {

using strict::Model;
using strict::refuse;

namespace {

[[noreturn]] void failed(const std::string& why) { throw ServiceError(why); }

void need_answer(const ServiceResponse& response) {
    if (response.status != 200) throw ServiceError("HTTP " + std::to_string(response.status), transient_status(response.status), response.status);
}

json::Value parse_answer(const std::string& text) {
    try { return json::parse(text); } catch (const std::exception&) { failed("the answer is not JSON"); }
}

const json::Value& member(const json::Value& object, const char* key) {
    const auto* value = object.is_object() ? object.find(key) : nullptr;
    if (!value) failed(std::string("the answer has no ") + key);
    return *value;
}

std::string text_member(const json::Value& object, const std::string& key, bool required = false) {
    const auto* value = object.is_object() ? object.find(key) : nullptr;
    if (value ? !value->is_string() : required) failed("the answer has no readable " + key);
    return value ? value->as_string() : "";
}

std::string form_encode(const std::string& text) {
    static constexpr char digits[] = "0123456789ABCDEF";
    std::string out;
    for (const unsigned char c : text) {
        if ((c < 128 && std::isalnum(c)) || c == '_' || c == '.' || c == '-' || c == '~') out += static_cast<char>(c);
        else if (c == ' ') out += '+';
        else { out += '%'; out += digits[c >> 4]; out += digits[c & 15]; }
    }
    return out;
}

ServiceRequest call(const SearchAsk& ask, const std::string& method) {
    ServiceRequest request;
    request.method = method;
    request.max_bytes = ask.max_bytes;
    request.timeout_seconds = ask.timeout_seconds;
    request.cancelled = ask.cancelled;
    return request;
}

// A provider's own service, or a server at addresses the file approves.
void place(ServicePolicy& policy, Model& m) {
    policy.endpoint = m.str("endpoint", policy.endpoint, policy.endpoint.empty());
    policy.timeout_seconds = 300;
    policy.reach = ServiceReach::open;
    const auto host = url_host(policy.endpoint) == "localhost" ? "127.0.0.1" : url_host(policy.endpoint);
    unsigned char bytes[16];
    const bool address = inet_pton(AF_INET, host.c_str(), bytes) == 1 || inet_pton(AF_INET6, host.c_str(), bytes) == 1;
    const bool own = address && !is_public_address(host);  // an address of this machine or network, written out in the file, is approved by that
    if (m.get("approved_addresses") || own) {
        policy.approved_addresses = m.get("approved_addresses") ? m.strs("approved_addresses") : std::vector<std::string>{host};
        policy.reach = ServiceReach::listed;
        policy.allow_plaintext = true;
    }
}

void checked(const ServicePolicy& policy, const std::string& where) {
    try { policy.check(); } catch (const std::exception& e) { refuse(where, e.what()); }
}

class Searx : public SearchEngine {
public:
    Searx(Model& m, const std::string& tor_proxy) {
        const bool two = m.literal("schema", "", {"chimera.searxng/1", "chimera.searxng/2"}, true) == "chimera.searxng/2";
        place(policy_, m);
        if (ends_with(url_host(policy_.endpoint), ".onion") && (policy_.proxy = tor_proxy).empty())
            refuse(m.where() + ".endpoint", "is an onion address, so it needs --tor-proxy");
        checked(policy_, m.where());
        if (url_split(policy_.endpoint).path.empty()) refuse(m.where() + ".endpoint", "is the search page's address, like https://search.example.org/search");
        language_ = m.str("language", "", true);
        if (language_.empty()) refuse(m.where() + ".language", "names a language, or all");
        safe_search_ = m.integer("safe_search", 0, 0, 2);
        time_range_ = m.literal("time_range", "", {"", "day", "month", "year"});
        if (two != (m.get("response_format") != nullptr)) refuse(m.where() + ".response_format", "belongs to chimera.searxng/2, which requires it");
        html_ = two && m.literal("response_format", "", {"json", "html"}, true) == "html";
    }
    std::string identity() const override { return html_ ? "searxng/search-html/1" : "searxng/search-api/1"; }
    const ServicePolicy& service() const override { return policy_; }

    std::vector<SearchHit> ask(ServiceWire& wire, const SearchAsk& ask) const override {
        auto request = call(ask, "GET");
        request.query = "q=" + form_encode(ask.text) + "&language=" + form_encode(ask.language.empty() ? language_ : ask.language) +
                        "&safesearch=" + std::to_string(safe_search_) + "&time_range=" + time_range_ +
                        (html_ ? "&theme=simple" : "&format=json");
        if (html_) request.headers = {{"Accept", "text/html"}};
        const auto response = wire.send(policy_, request);
        if (!html_barrier(response.content_type(), response.body).empty()) failed("the server asks for a person's check");
        need_answer(response);
        if (response.content_type() != (html_ ? "text/html" : "application/json")) failed("the server did not answer in the configured format");
        return html_ ? page(response, ask.results) : rows(response.body, ask.results);
    }

private:
    static std::vector<SearchHit> rows(const std::string& body, int limit) {
        std::vector<SearchHit> hits;
        const auto answer = parse_answer(body);
        const auto& results = member(answer, "results");
        if (!results.is_array()) failed("the answer has no list of results");
        for (const auto& row : results.as_array())
            hits.push_back({text_member(row, "url", true), text_member(row, "title", true), text_member(row, "content"), {}, {}});
        if (hits.size() > static_cast<size_t>(limit)) hits.resize(static_cast<size_t>(limit));
        return hits;
    }

    // SearXNG's own simple theme. Any other layout is a failure, not an empty answer.
    std::vector<SearchHit> page(const ServiceResponse& response, int limit) const {
        HtmlDoc doc(decode_body(response.body, response.headers.at("content-type")));
        const auto lists = doc.select("#results #urls");
        if (lists.size() != 1) failed("the page is not a SearXNG result page");
        std::vector<SearchHit> hits;
        for (const auto& row : doc.select("article.result", lists.front().node)) {
            if (hits.size() == static_cast<size_t>(limit)) break;
            const auto links = doc.select("h3 a[href]", row.node);
            if (links.size() != 1 || py_strip(attr(links.front().node, "href")).empty()) failed("a result has no single link");
            std::vector<std::string> words;
            for (const auto& part : doc.select("p.content", row.node)) words.push_back(collapse(text_content(part.node)));
            hits.push_back({url_join(policy_.endpoint, attr(links.front().node, "href")), collapse(text_content(links.front().node)), join(words, " "), {}, {}});
        }
        return hits;
    }

    ServicePolicy policy_;
    std::string language_, time_range_;
    long long safe_search_;
    bool html_;
};

class OnionIndex final : public SearchEngine {
public:
    explicit OnionIndex(Model& m) {
        m.literal("schema", "", {compat::index::binding}, true);
        policy_ = read_service(m);
        if (policy_.reach != ServiceReach::private_network) refuse(m.where() + ".gateway", "is not for an index, which stays on a private address");
        index_ = m.str("index_name", "", true);
        revision_ = m.str("index_revision", "", true);
        if (!Regex(R"(\A[a-z0-9][a-z0-9_-]*\z)").search(index_)) refuse(m.where() + ".index_name", "is lower-case letters, digits, _ and -");
        if (py_strip(revision_).empty()) refuse(m.where() + ".index_revision", "says which copy of the index this is");
        if (url_split(policy_.endpoint).path != "/" + index_ + "/_search") refuse(m.where() + ".endpoint", "ends in /" + index_ + "/_search");
        const auto* fields = m.get("query_fields");
        if (!fields || !fields->is_array() || fields->size() == 0) refuse(m.where() + ".query_fields", "names at least one field and its boost");
        auto listed = json::Value::array();
        std::set<std::string> names;
        for (const auto& field : fields->as_array()) {
            Model fm(field, m.where() + ".query_fields");
            const auto name = fm.literal("name", "", {"title", "h1", "meta", "content"}, true);
            if (!fm.get("boost")) refuse(fm.where() + ".boost", "is required");
            fields_.push(name + "^" + json::python_float(fm.flt("boost", 0, 0, false)));
            fm.finish();
            if (!names.insert(name).second) refuse(fm.where(), "names " + name + " twice");
            listed.push(fm.out());
        }
        m.put("query_fields", std::move(listed));
        operator_ = m.literal("query_operator", "and", {"and", "or"});
        max_results_ = static_cast<int>(m.integer("max_results", 20, 1, 1000));
        snippet_chars_ = static_cast<size_t>(m.integer("snippet_chars", 512, 1, 100000));
        const bool bounded = m.literal("age_policy", "all_observed", {"all_observed", "bounded_age"}) == "bounded_age";
        if (bounded != (m.get("max_observation_age_seconds") != nullptr))
            refuse(m.where() + ".max_observation_age_seconds", "goes with age_policy = \"bounded_age\"");
        if (bounded) max_age_ = static_cast<double>(m.integer("max_observation_age_seconds", 0, 1));
        digest_ = sha256_hex(canonical_bytes(m.out()));
    }
    std::string identity() const override { return compat::index::identity + digest_; }
    bool supports_open_web() const override { return false; }
    const ServicePolicy& service() const override { return policy_; }

    std::vector<SearchHit> ask(ServiceWire& wire, const SearchAsk& ask) const override {
        const auto object = [](std::initializer_list<std::pair<const char*, json::Value>> members) {
            auto out = json::Value::object();
            for (const auto& [key, value] : members) out.set(key, value);
            return out;
        };
        const int limit = std::min(ask.results, max_results_);
        json::Array filters{object({{"term", object({{"is_banned", false}})}})};
        if (max_age_)
            filters.push_back(object({{"range", object({{"updated_on", object({{"gte", utc_iso(ask.now - max_age_)}, {"lte", utc_iso(ask.now)}})}})}}));
        const auto match = object({{"query", ask.text}, {"fields", fields_}, {"operator", operator_}});
        auto request = call(ask, "POST");
        request.body = json::dump(object({
            {"size", limit}, {"track_total_hits", false},
            {"_source", json::Array{"url", "title", "meta", "content", "updated_on", "is_banned"}},
            {"query", object({{"bool", object({{"must", json::Array{object({{"multi_match", match}})}}, {"filter", filters}})}})}}));
        const auto started = std::chrono::steady_clock::now();
        const auto response = wire.send(policy_, request);
        need_answer(response);
        if (response.content_type() != "application/json") failed("the index did not answer in JSON");
        return read(parse_answer(response.body), limit, ask.now + std::chrono::duration<double>(std::chrono::steady_clock::now() - started).count());
    }

private:
    std::vector<SearchHit> read(const json::Value& answer, int limit, double now) const {
        const auto number = [](const json::Value& value) {
            if (!value.is_int() || value.as_int() < 0) failed("the index's shard counts are unreadable");
            return value.as_int();
        };
        const auto flag = [](const json::Value& value) {
            if (!value.is_bool()) failed("the index's answer is unreadable");
            return value.as_bool();
        };
        const auto& shards = member(answer, "_shards");
        const auto total = number(member(shards, "total"));
        number(member(shards, "skipped"));
        const auto& found = member(member(answer, "hits"), "hits");
        // A partial search is not a search that found less.
        if (flag(member(answer, "timed_out")) || number(member(shards, "failed")) || !total || number(member(shards, "successful")) != total ||
            !found.is_array() || found.size() > static_cast<size_t>(limit)) failed("the index searched only part, or answered more than was asked");
        std::vector<SearchHit> hits;
        for (const auto& hit : found.as_array()) {
            const auto& source = member(hit, "_source");
            const auto& score = member(hit, "_score");
            const auto url = text_member(source, "url", true), updated = text_member(source, "updated_on", true);
            const auto id = text_member(hit, "_id", true);
            const auto parts = url_split(url);
            const auto seen = parse_instant(updated);
            if (text_member(hit, "_index", true) != index_ || id.empty() || flag(member(source, "is_banned")) ||
                (!score.is_null() && !score.is_number()) || !is_authored_http_url(url) || parts.port() == 0 || parts.port() > 65535 ||
                (ascii_lower(parts.netloc) != parts.hostname() && ascii_lower(parts.netloc) != parts.hostname() + ":" + std::to_string(parts.port())) ||
                !is_onion_v3(parts.hostname()) || !seen || *seen > now || (max_age_ && *seen < now - max_age_))
                failed("an entry's address, index or age is not valid");
            auto evidence = json::Value::object();
            evidence.set("schema", compat::index::observation);
            evidence.set("index_name", index_);
            evidence.set("index_revision", revision_);
            evidence.set("hit_id", id);
            evidence.set("updated_on", updated);
            evidence.set("retrieved_at", utc_iso(now));
            evidence.set("retrieval_score", score);
            const auto meta = text_member(source, "meta"), content = text_member(source, "content");
            hits.push_back({url, text_member(source, "title"), py_prefix(meta.empty() ? content : meta, snippet_chars_), std::move(evidence), {}});
        }
        return hits;
    }

    ServicePolicy policy_;
    std::string index_, revision_, operator_, digest_;
    json::Value fields_ = json::Value::array();
    int max_results_;
    size_t snippet_chars_;
    double max_age_ = 0;
};

class McpTool : public SearchEngine {
public:
    explicit McpTool(Model& m) {
        static const Regex field(R"(\A[A-Za-z_][A-Za-z0-9_-]*\z)"), tool(R"(\A[A-Za-z_][A-Za-z0-9_.-]*\z)");
        m.literal("schema", "", {"ghimera.mcp-leads/1"}, true);
        place(policy_, m);
        if (m.get("allow_plaintext_credentials")) policy_.allow_plaintext_credentials = m.boolean("allow_plaintext_credentials", false);
        if (m.get("credential_env")) {
            policy_.credential_env = {m.str("credential_env", "")};
            policy_.authorization = "bearer";
        } else if (const auto name = bound_credentials().variable(policy_.endpoint); !name.empty()) {
            policy_.credential_env = {name};
            policy_.authorization = "bearer";
        }
        checked(policy_, m.where());
        tool_ = m.str("tool_name", "web_search");
        if (!tool.search(tool_)) refuse(m.where() + ".tool_name", "is a tool's name");
        const auto name = [&](const char* key, const char* fallback, bool optional = false) {
            auto value = m.str(key, fallback);
            if (!(optional && value.empty()) && !field.search(value)) refuse(m.where() + "." + key, "is a field's name");
            return value;
        };
        query_ = name("query_argument", "query");
        limit_ = name("limit_argument", "limit", true);
        url_ = name("url_field", "url");
        title_ = name("title_field", "title");
        snippet_ = name("snippet_field", "snippet");
        if (query_ == limit_) refuse(m.where() + ".limit_argument", "differs from query_argument");
        if (m.get("results_path")) results_path_ = m.strs("results_path");
        else m.put("results_path", json::Array{"data", "leads"});
        for (const auto& key : results_path_) if (key.empty()) refuse(m.where() + ".results_path", "holds an empty name");
        rest_ = url_split(policy_.endpoint).path.find("/tools/" + tool_ + "/invocations") != std::string::npos;
    }
    std::string identity() const override { return "mcp/tools-call/1"; }
    const ServicePolicy& service() const override { return policy_; }

    std::vector<SearchHit> ask(ServiceWire& wire, const SearchAsk& ask) const override {
        auto arguments = json::Value::object();
        arguments.set(query_, ask.text);
        if (!limit_.empty()) arguments.set(limit_, ask.results);
        const auto payload = rest_ ? invoke(wire, ask, arguments) : content_of(session_call(wire, ask, arguments));
        if (results_path_ == std::vector<std::string>{"data", "leads"}) {
            const auto& data = member(payload, "data");
            const auto filled = [&](const char* key) {
                const auto* value = data.is_object() ? data.find(key) : nullptr;
                return value && !value->is_null() && !(value->is_string() && value->as_string().empty()) && !((value->is_array() || value->is_object()) && !value->size());
            };
            if (const auto* query = data.find("query"); query && !(*query == json::Value(ask.text))) failed("the tool answered another question");
            if (filled("notes") && !filled("queries_used") && !filled("leads")) failed("the tool did not search");
        }
        const auto* value = &payload;
        for (const auto& key : results_path_) value = &member(*value, key.c_str());
        if (!value->is_array()) failed("the answer has no list of leads");
        std::vector<SearchHit> hits;
        for (const auto& row : value->as_array()) {
            const auto url = text_member(row, url_, true);
            if (!is_authored_http_url(url)) failed("a lead is not an http(s) address");
            const auto* evidence = row.find("index_evidence");
            hits.push_back({url, text_member(row, title_), text_member(row, snippet_), evidence && evidence->is_object() ? *evidence : json::Value(), {}});
        }
        if (hits.size() > static_cast<size_t>(ask.results)) hits.resize(static_cast<size_t>(ask.results));
        return hits;
    }

private:
    json::Value invoke(ServiceWire& wire, const SearchAsk& ask, const json::Value& arguments) const {
        auto request = call(ask, "POST");
        auto body = json::Value::object();
        body.set("args", arguments);
        request.body = json::dump(body);
        const auto response = wire.send(policy_, request);
        need_answer(response);
        return parse_answer(response.body);
    }

    // Model Context Protocol over Streamable HTTP: open a session, call the one tool, close it.
    json::Value session_call(ServiceWire& wire, const SearchAsk& ask, const json::Value& arguments) const {
        auto request = call(ask, "POST");
        const std::pair<std::string, std::string> accept{"Accept", "application/json, text/event-stream"};
        request.headers = {accept};
        const auto say = [&](const char* method, json::Value params, int id) {
            auto message = json::Value::object();
            message.set("jsonrpc", "2.0");
            if (id) message.set("id", id);
            message.set("method", method);
            if (!params.is_null()) message.set("params", std::move(params));
            request.body = json::dump(message);
            return wire.send(policy_, request);
        };
        auto client = json::Value::object(), opening = json::Value::object();
        client.set("name", "ghimera-native");
        client.set("version", "1");
        opening.set("protocolVersion", "2025-06-18");
        opening.set("capabilities", json::Value::object());
        opening.set("clientInfo", std::move(client));
        const auto opened = say("initialize", std::move(opening), 1);
        const auto version = text_member(reply(opened, 1), "protocolVersion", true);
        request.headers.emplace_back("MCP-Protocol-Version", version);
        const auto session = opened.headers.find("mcp-session-id");
        if (session != opened.headers.end()) request.headers.emplace_back("Mcp-Session-Id", session->second);
        say("notifications/initialized", {}, 0);
        auto params = json::Value::object();
        params.set("name", tool_);
        params.set("arguments", arguments);
        const auto answered = say("tools/call", std::move(params), 2);
        if (session != opened.headers.end()) {
            request.method = "DELETE";
            request.body.clear();
            try { wire.send(policy_, request); } catch (const ServiceError&) { /* the server ends it in its own time */ }
        }
        return reply(answered, 2);
    }

    static json::Value reply(const ServiceResponse& response, int id) {
        need_answer(response);
        const auto matches = [&](const json::Value& message) {
            const auto* answered = message.is_object() ? message.find("id") : nullptr;
            return answered && *answered == json::Value(id);
        };
        json::Value message;
        if (response.content_type() == "text/event-stream") {
            std::string data;
            auto lines = split(replace_all(response.body, "\r\n", "\n"), '\n');
            lines.emplace_back();
            for (const auto& line : lines) {
                if (starts_with(line, "data:")) data += (data.empty() ? "" : "\n") + line.substr(line.size() > 5 && line[5] == ' ' ? 6 : 5);
                if (!line.empty() || data.empty()) continue;
                message = parse_answer(data);
                if (matches(message)) break;
                data.clear();
            }
        } else {
            message = parse_answer(response.body);
        }
        if (!matches(message) || message.has("error")) failed("the MCP server refused the call");
        return member(message, "result");
    }

    static json::Value content_of(const json::Value& result) {
        const auto* error = result.is_object() ? result.find("isError") : nullptr;
        if (error && (!error->is_bool() || error->as_bool())) failed("the tool failed");
        if (const auto* structured = result.is_object() ? result.find("structuredContent") : nullptr; structured && !structured->is_null()) return *structured;
        const auto& content = member(result, "content");
        if (!content.is_array() || content.size() != 1 || text_member(content.as_array().front(), "type") != "text")
            failed("the tool gave neither structured content nor one JSON text");
        return parse_answer(text_member(content.as_array().front(), "text", true));
    }

    ServicePolicy policy_;
    std::string tool_, query_, limit_, url_, title_, snippet_;
    std::vector<std::string> results_path_{"data", "leads"};
    bool rest_;
};

class GroundedRestSearch : public SearchEngine {
public:
    explicit GroundedRestSearch(Model& m) {
        m.literal("schema", "", {"ghimera.gemini-grounding/1"}, true);
        const auto model = m.str("model", "gemini-3.6-flash");
        if (!Regex(R"(\A[a-z0-9][a-z0-9.-]*\z)").search(model)) refuse(m.where() + ".model", "is a model's name");
        policy_.endpoint = compat::external::grounding_endpoint;
        place(policy_, m);
        while (ends_with(policy_.endpoint, "/")) policy_.endpoint.pop_back();
        policy_.endpoint += "/models/" + model + ":generateContent";
        policy_.credential_env = m.get("key_env") ? m.strs("key_env") : std::vector<std::string>{"GEMINI_API_KEY", compat::external::grounding_key};
        policy_.authorization = "api_key";
        policy_.credential_header = "x-goog-api-key";
        resolve_seconds_ = m.flt("resolve_timeout_seconds", 8, 0, false, 60);
        checked(policy_, m.where());
    }
    std::string identity() const override { return "gemini-grounding/rest-v1beta/1"; }
    const ServicePolicy& service() const override { return policy_; }

    std::vector<SearchHit> ask(ServiceWire& wire, const SearchAsk& ask) const override {
        auto request = call(ask, "POST");
        request.body = R"({"contents":[{"role":"user","parts":[{"text":)" +
            json::quote(ask.text + "\n\nAnswer from official and authoritative sources (the organiser, the host government, state news agencies), with dates.") +
            R"(}]}],"tools":[{)" + json::quote(compat::external::grounding_tool) + ":{}}]}";
        const auto response = wire.send(policy_, request);
        need_answer(response);
        const auto answer = parse_answer(response.body);
        const json::Value* meta = nullptr;
        if (const auto* candidates = answer.is_object() ? answer.find("candidates") : nullptr; candidates && candidates->is_array() && candidates->size())
            meta = candidates->as_array().front().is_object() ? candidates->as_array().front().find("groundingMetadata") : nullptr;
        const auto listed = [&](const char* key) {
            const auto* value = meta && meta->is_object() ? meta->find(key) : nullptr;
            return value && value->is_array() ? value->as_array() : json::Array{};
        };
        const auto chunks = listed("groundingChunks");
        if (chunks.empty() && listed("webSearchQueries").empty()) failed("the provider did not search");
        std::vector<SearchHit> hits;
        std::set<std::string> seen;
        for (const auto& chunk : chunks) {
            if (hits.size() >= static_cast<size_t>(ask.results)) break;
            const auto* web = chunk.is_object() ? chunk.find("web") : nullptr;
            const auto* link = web && web->is_object() ? web->find("uri") : nullptr;
            if (!link || !link->is_string()) continue;
            const auto target = resolve(wire, link->as_string(), ask);
            if (target.empty() || !seen.insert(target).second) continue;
            const auto* title = web->find("title");
            hits.push_back({target, title && title->is_string() ? title->as_string() : "", "", {}, {}});
        }
        return hits;
    }

private:
    // Resolve a redirect with one HEAD. A target still needs separate admission.
    std::string resolve(ServiceWire& wire, const std::string& link, const SearchAsk& ask) const {
        if (url_host(link) != compat::external::grounding_redirect) return public_page(link);
        const auto parts = url_split(link);
        ServicePolicy redirector;
        redirector.reach = ServiceReach::open;
        redirector.endpoint = parts.scheme + "://" + parts.netloc + parts.path;
        ServiceRequest request;
        request.method = "HEAD";
        request.query = parts.query;
        request.timeout_seconds = resolve_seconds_;
        request.cancelled = ask.cancelled;
        try {
            const auto response = wire.send(redirector, request);
            const auto location = response.headers.find("location");
            return redirect_status(response.status) && location != response.headers.end() ? public_page(location->second) : "";
        } catch (const std::exception&) {
            return "";
        }
    }

    static std::string public_page(const std::string& url) {
        const auto host = url_host(url);
        if (!is_authored_http_url(url)) return "";
        unsigned char bytes[16];
        if (inet_pton(AF_INET, host.c_str(), bytes) == 1 || inet_pton(AF_INET6, host.c_str(), bytes) == 1) return is_public_address(host) ? url : "";
        const bool local = ends_with(host, ".local") || ends_with(host, ".internal") || ends_with(host, ".localhost");
        return local || host.find('.') == std::string::npos ? "" : url;
    }

    ServicePolicy policy_;
    double resolve_seconds_;
};

std::shared_ptr<const SearchEngine> read_engine(const json::Value& raw, const std::string& where, const std::string& tor_proxy, const KeptPages& store, json::Value* written = nullptr) {
    Model m(raw, where);
    const auto* schema = m.get("schema");
    const auto name = schema && schema->is_string() ? schema->as_string() : "";
    if (name == "ghimera.corpus-search/1") {
        if (written) *written = corpus::read_leads_policy(raw, where).record;
        return corpus::store_engine(raw, where, store);
    }
    std::shared_ptr<const SearchEngine> engine;
    if (starts_with(name, "chimera.searxng/")) engine = std::make_shared<Searx>(m, tor_proxy);
    else if (name == compat::index::binding) engine = std::make_shared<OnionIndex>(m);
    else if (name == "ghimera.mcp-leads/1") engine = std::make_shared<McpTool>(m);
    else if (name == "ghimera.gemini-grounding/1") engine = std::make_shared<GroundedRestSearch>(m);
    else refuse(m.where() + ".schema", std::string("is chimera.searxng/1 or /2, ") + compat::index::binding +
                ", ghimera.mcp-leads/1, ghimera.gemini-grounding/1 or ghimera.corpus-search/1");
    m.finish();
    if (written) *written = m.out();
    return engine;
}

SearchProvider read_provider(const json::Value& raw, const std::string& where, const std::string& tor_proxy, const KeptPages& store) {
    refuse_removed(raw, "discovery.providers", where);
    Model m(raw, where);
    SearchProvider provider;
    provider.id = m.str("id", "", true);
    if (!Regex(R"(\A[A-Za-z][A-Za-z0-9_-]*\z)").search(provider.id)) refuse(where + ".id", "is letters, digits, _ and -");
    const auto domains = m.strs("domains");
    const auto covers = [&](const char* domain) { return std::count(domains.begin(), domains.end(), domain); };
    provider.open_web = covers("open_web");
    provider.onion = covers("onion");
    if (domains.empty() || covers("open_web") > 1 || covers("onion") > 1 || domains.size() != static_cast<size_t>(covers("open_web") + covers("onion")))
        refuse(where + ".domains", "names open_web, onion or both, once each");
    m.literal("query_disclosure", "", {"planned_query"}, true);
    m.literal("use_contract", "", {"crawl_and_retain"}, true);
    provider.max_response_bytes = m.integer("max_response_bytes", 8 << 20, 1);
    provider.max_results = static_cast<int>(m.integer("max_results", 20, 1, 1000));
    provider.timeout_seconds = m.flt("timeout_seconds", 300, 0, false);
    provider.consecutive_failure_limit = static_cast<int>(m.integer("consecutive_failure_limit", 3, 1, 1000));
    if (m.get("calls_per_day")) provider.calls_per_day = static_cast<int>(m.integer("calls_per_day", 0, 1, 1000000));
    const auto* binding = m.get("binding");
    if (!binding) refuse(where + ".binding", "says which engine this is");
    json::Value written;
    provider.engine = read_engine(*binding, where + ".binding", tor_proxy, store, &written);
    if (provider.open_web && !provider.engine->supports_open_web())
        refuse(where + ".domains", "this index supports onion addresses only");
    m.put("binding", std::move(written));
    m.finish();
    provider.identity = "binding:" + provider.id + "/discovery-binding/1:" + sha256_hex(canonical_bytes(m.out()));
    return provider;
}

bool onion_address(const std::string& url) { return ends_with(url_host(url), ".onion"); }

}  // namespace

SearchPlan search_plan(const json::Value& raw, const std::string& tor_proxy, const KeptPages& store) {
    SearchPlan plan;
    const auto single = [&](const json::Value& binding, const std::string& where) {
        SearchProvider provider;
        provider.engine = read_engine(binding, where, tor_proxy, store);
        provider.open_web = provider.engine->supports_open_web();
        provider.identity = provider.engine->identity();
        provider.id = provider.identity.substr(0, provider.identity.find('/'));
        plan.providers.push_back(std::move(provider));
    };
    if (raw.is_object() && raw.has("schema")) {  // a binding file the Python worker takes with --grounding
        single(raw, "search");
        return plan;
    }
    Model m(raw, "file");
    const auto* search = m.get("search");
    const auto* discovery = m.get("discovery");
    if (!search == !discovery) refuse("", "the search file holds either [search] or [discovery]");
    if (search) single(*search, "search");
    if (discovery) {
        Model d(*discovery, "discovery");
        d.literal("schema", "", {"ghimera.discovery/1"}, true);
        const auto* providers = d.get("providers");
        if (!providers || !providers->is_array() || !providers->size()) refuse("discovery.providers", "names at least one engine");
        std::set<std::string> ids;
        for (const auto& one : providers->as_array()) {
            plan.providers.push_back(read_provider(one, "discovery.providers[" + std::to_string(ids.size()) + "]", tor_proxy, store));
            if (!ids.insert(plan.providers.back().id).second) refuse("discovery.providers", "id " + plan.providers.back().id + " repeats");
        }
        const auto targets = d.strs("target_domains");
        const auto wanted = [&](const char* domain) { return std::count(targets.begin(), targets.end(), domain) == 1; };
        const bool web = wanted("open_web"), onion = wanted("onion");
        if (targets.empty() || targets.size() != static_cast<size_t>(web + onion)) refuse("discovery.target_domains", "names open_web, onion or both, once each");
        if (!d.boolean("allow_cross_domain_expansion", false) && web && onion)
            refuse("discovery.allow_cross_domain_expansion", "is needed for both open_web and onion");
        const auto any = [&](bool SearchProvider::*domain) { return std::any_of(plan.providers.begin(), plan.providers.end(), [&](const auto& p) { return p.*domain; }); };
        if ((web && !any(&SearchProvider::open_web)) || (onion && !any(&SearchProvider::onion))) refuse("discovery.target_domains", "names a domain no engine covers");
        for (auto& provider : plan.providers) {
            provider.open_web &= web;
            provider.onion &= onion;
            if (!provider.open_web && !provider.onion) refuse("discovery.providers", provider.id + " covers none of target_domains");
        }
        plan.fanout = d.literal("mode", "ordered_fallback", {"ordered_fallback", "fanout"}) == "fanout";
        plan.cold_start_fanout = d.boolean("cold_start_fanout", false);
        plan.provider_concurrency = static_cast<int>(d.integer("provider_concurrency", 1, 1, 32));
        plan.stagnation_window = static_cast<int>(d.integer("stagnation_window", 2, 1, 1000000));
        plan.min_new_documents = static_cast<int>(d.integer("min_new_documents", 1, 1, 1000000));
        plan.min_new_answers = static_cast<int>(d.integer("min_new_answers", 1, 1, 1000000));  // of a research run; a watch has none
        plan.max_strategy_changes = static_cast<int>(d.integer("max_strategy_changes", 0, 0, 1000000));
        d.finish();
    }
    if (const auto* limits = m.get("limits")) {
        Model l(*limits, "limits");
        plan.calls_per_day = static_cast<int>(l.integer("calls_per_day", 0, 1, 1000000));
        l.finish();
    }
    if (const auto* retry = m.get("retry")) plan.retry = read_retry(*retry, "retry");
    m.finish();
    return plan;
}

SearchPlan load_search_file(const std::string& path, const std::string& tor_proxy, const KeptPages& store) {
    return search_plan(toml_to_json(read_file(path)), tor_proxy, store);
}

namespace {

// Keeps what the engine received, for the log.
struct Tap : ServiceWire {
    ServiceWire& wire;
    SearchAnswer& answer;
    Tap(ServiceWire& inner, SearchAnswer& into) : wire(inner), answer(into) {}
    ServiceResponse send(const ServicePolicy& policy, const ServiceRequest& request) override {
        auto response = wire.send(policy, request);
        answer.bytes += static_cast<long long>(response.body.size());
        answer.body = response.body;
        return response;
    }
};

}  // namespace

struct Searcher::Attempt {
    bool searched = false;
    std::vector<SearchHit> hits;
    std::string refused, detail;
};

Searcher::Searcher(SearchPlan plan, ServiceWire& wire, std::function<void(double)> sleep)
    : plan_(std::move(plan)), wire_(wire), sleep_(std::move(sleep)) {
    if (!sleep_) sleep_ = [](double seconds) { std::this_thread::sleep_for(std::chrono::duration<double>(seconds)); };
}

bool Searcher::reserve(const SearchProvider& provider, State& state, double now) const {
    bool granted = false;
    state.transaction([&] {
        const auto day = utc_day(now);
        int mine = 0, all = 0;
        for (const auto& [id, value] : state.control_list("search_calls")) {
            const auto held = json::parse(value);
            const int calls = held.str("day") == day ? static_cast<int>(held.integer("calls")) : 0;
            all += calls;
            if (id == provider.id) mine = calls;
        }
        if ((provider.calls_per_day && mine >= provider.calls_per_day) || (plan_.calls_per_day && all >= plan_.calls_per_day)) return;
        auto held = json::Value::object();
        held.set("day", day);
        held.set("calls", mine + 1);
        state.control_set("search_calls", provider.id, json::dump(held));
        granted = true;
    });
    return granted;
}

Searcher::Attempt Searcher::attempt(const SearchProvider& provider, int place, const SearchAsk& asked, State& state, SearchUse& use) const {
    struct NoRoom {};
    const auto hold = [&](const char* why, const char* code, const std::string& detail) {
        std::lock_guard lock(use.mu);
        use.providers[provider.id].held = why;
        return Attempt{false, {}, code, provider.id + ": " + detail};
    };
    {
        std::lock_guard lock(use.mu);
        const auto& mine = use.providers[provider.id];
        if (provider.consecutive_failure_limit && mine.failures_in_a_row >= provider.consecutive_failure_limit) {
            use.providers[provider.id].held = "circuit_open";
            return {false, {}, "search_failed", provider.id + ": left alone after repeated failures in this run"};
        }
    }
    auto ask = asked;
    if (provider.max_results) ask.results = std::min(ask.results, provider.max_results);
    ask.max_bytes = std::min(ask.max_bytes, provider.max_response_bytes);
    const auto started = std::chrono::steady_clock::now();
    const auto left = [&] { return asked.timeout_seconds - std::chrono::duration<double>(std::chrono::steady_clock::now() - started).count(); };
    bool again = false;
    const auto once = [&] {
        ask.timeout_seconds = std::min(provider.timeout_seconds, std::exchange(again, true) ? std::max(0.001, left()) : asked.timeout_seconds);
        if (ask.log)
            if (auto held = ask.log->before(provider, place, ask)) return *held;
        if (!reserve(provider, state, ask.now)) {
            if (ask.log) ask.log->after(provider, ask, {.refused = "calls_per_day is reached", .sent = false});
            throw NoRoom{};
        }
        const auto note = [&](bool answered, size_t answers) {
            std::lock_guard lock(use.mu);
            auto& mine = use.providers[provider.id];
            ++mine.calls;
            mine.failed += !answered;
            mine.failures_in_a_row = answered ? 0 : mine.failures_in_a_row + 1;
            mine.answers += static_cast<int>(answers);
        };
        SearchAnswer answer;
        Tap tap(wire_, answer);
        ask.received = &answer.body;
        const auto sent = std::chrono::steady_clock::now();
        const auto told = [&] {
            answer.seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - sent).count();
            if (ask.log) ask.log->after(provider, ask, answer);
        };
        try {
            answer.hits = provider.engine->ask(tap, ask);
        } catch (const std::exception& e) {
            note(false, 0);
            answer.refused = e.what();
            answer.cancelled = ask.cancelled && ask.cancelled();
            told();
            throw;
        }
        note(true, answer.hits.size());
        told();
        return answer.hits;
    };
    Attempt result;
    try {
        auto retry = plan_.retry.value_or(RetryPolicy{0, 1, 1});
        retry.max_wait_seconds = std::min(retry.max_wait_seconds, left());
        result.hits = retry_transient(retry, once, [&](double seconds) {
            for (double done = 0; done < seconds && !(ask.cancelled && ask.cancelled()); done += 1) sleep_(std::min(1.0, seconds - done));
            if (ask.cancelled && ask.cancelled()) throw ServiceError("the search was cancelled");
        });
    } catch (const NoRoom&) {
        return hold("daily_limit", "search_limit", "calls_per_day is reached");
    } catch (const std::exception& e) {
        return {false, {}, "search_failed", provider.id + ": " + e.what()};
    }
    result.searched = true;
    std::erase_if(result.hits, [&](const SearchHit& hit) { return !(onion_address(hit.url) ? provider.onion : provider.open_web); });
    for (auto& hit : result.hits) hit.provider = provider.identity;
    return result;
}

SearchResult Searcher::find(const SearchAsk& ask, State& state, SearchUse& use, const std::string& progress) const {
    std::vector<const SearchProvider*> order;
    for (const auto& provider : plan_.providers) order.push_back(&provider);
    bool first = false;
    if (!progress.empty()) {
        const auto held = state.control_get("search_progress", progress);
        first = !held;
        const auto changes = held ? json::parse(*held).integer("changes") : 0;
        std::rotate(order.begin(), order.begin() + changes % static_cast<long long>(order.size()), order.end());
    }
    std::vector<Attempt> attempts(order.size());
    if (const bool all = plan_.fanout || (plan_.cold_start_fanout && first); all && !(ask.log && ask.log->one_at_a_time())) {
        std::atomic<size_t> next{0};
        std::vector<std::jthread> threads;
        for (size_t k = 0; k < std::min(order.size(), static_cast<size_t>(plan_.provider_concurrency)); ++k)
            threads.emplace_back([&] {
                for (size_t i; (i = next++) < order.size();) attempts[i] = attempt(*order[i], static_cast<int>(i), ask, state, use);
            });
    } else {
        for (size_t i = 0; i < order.size(); ++i) {
            attempts[i] = attempt(*order[i], static_cast<int>(i), ask, state, use);
            if (!all && !attempts[i].hits.empty()) break;
        }
    }
    SearchResult result;
    if (std::none_of(attempts.begin(), attempts.end(), [](const auto& a) { return a.searched; })) {
        // Asking again later helps when a limit was the only reason, so that is what is said then.
        result.refused = std::all_of(attempts.begin(), attempts.end(), [](const auto& a) { return a.refused == "search_limit"; }) ? "search_limit" : "search_failed";
        for (const auto& a : attempts) result.detail += (result.detail.empty() ? "" : "; ") + a.detail;
        return result;
    }
    // Each engine's best answer before any engine's second.
    std::set<std::string> seen;
    size_t deepest = 0;
    for (const auto& a : attempts) deepest = std::max(deepest, a.hits.size());
    for (size_t rank = 0; rank < deepest; ++rank)
        for (auto& a : attempts)
            if (rank < a.hits.size() && seen.insert(canonical_url(a.hits[rank].url)).second) result.hits.push_back(std::move(a.hits[rank]));
    return result;
}

void Searcher::learned(State& state, const std::string& progress, int new_documents, int new_answers) const {
    const auto held = state.control_get("search_progress", progress);
    const auto before = held ? json::parse(*held) : json::Value::object();
    auto stagnant = new_documents >= plan_.min_new_documents || new_answers >= plan_.min_new_answers ? 0 : before.integer("stagnant") + 1;
    auto changes = before.integer("changes");
    if (stagnant >= plan_.stagnation_window) {
        changes = std::min<long long>(changes + 1, plan_.max_strategy_changes);
        stagnant = 0;
    }
    auto after = json::Value::object();
    after.set("stagnant", stagnant);
    after.set("changes", changes);
    state.control_set("search_progress", progress, json::dump(after));
}

json::Value Searcher::receipt(State& state, SearchUse& use, double now) const {
    auto out = json::Value::object();
    std::lock_guard lock(use.mu);
    for (const auto& provider : plan_.providers) {
        const auto used = use.providers.find(provider.id);
        if (used == use.providers.end()) continue;
        auto row = json::Value::object();
        row.set("calls", used->second.calls);
        row.set("failed", used->second.failed);
        row.set("answers", used->second.answers);
        const auto held = json::parse(state.control_get("search_calls", provider.id).value_or("{}"));
        row.set("calls_today", held.str("day") == utc_day(now) ? held.integer("calls") : 0);
        if (provider.calls_per_day) row.set("calls_per_day", provider.calls_per_day);
        if (!used->second.held.empty()) row.set("held", used->second.held);
        out.set(provider.id, std::move(row));
    }
    return out;
}

std::vector<std::string> Searcher::missing_credentials() const {
    std::vector<std::string> names;
    for (const auto& provider : plan_.providers)
        if (provider.engine->service().credential_missing()) names.push_back(join(provider.engine->service().credential_env, " or "));
    return names;
}

}  // namespace ghn
