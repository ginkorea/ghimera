// Calls to servers of ours, the four search engines, and how several work together.
#include <arpa/inet.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <atomic>
#include <cstdlib>
#include <thread>

#include "fake_service.hpp"
#include "json.hpp"
#include "search.hpp"
#include "service.hpp"
#include "state.hpp"
#include "testing.hpp"
#include "tor.hpp"
#include "util.hpp"

using namespace ghn;

std::string temp_dir();

namespace {

constexpr double kNow = 1796808000.0;  // 2026-12-09T09:20:00Z
const std::string kOnion = "aaaqeayeaudaocajbifqydiob4ibceqtcqkrmfyydenbwha5dyp3kead.onion";

// A web server on this machine: one canned answer for every connection, and what was asked.
struct LocalServer {
    int socket = ::socket(AF_INET, SOCK_STREAM, 0), port = 0;
    std::string answer;
    std::vector<std::string> requests;
    std::atomic<bool> stop{false};
    std::thread thread;
    explicit LocalServer(std::string reply) : answer(std::move(reply)) {
        sockaddr_in address{};
        address.sin_family = AF_INET;
        address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        ::bind(socket, reinterpret_cast<sockaddr*>(&address), sizeof address);
        ::listen(socket, 8);
        socklen_t size = sizeof address;
        ::getsockname(socket, reinterpret_cast<sockaddr*>(&address), &size);
        port = ntohs(address.sin_port);
        thread = std::thread([this] {
            while (!stop) {
                pollfd ready{socket, POLLIN, 0};
                if (::poll(&ready, 1, 20) <= 0) continue;
                const int c = ::accept(socket, nullptr, nullptr);
                std::string got;
                char buffer[4096];
                for (;;) {
                    const auto head = got.find("\r\n\r\n");
                    const auto length = got.find("Content-Length: ");
                    if (head != std::string::npos && (length == std::string::npos || got.size() >= head + 4 + std::stoul(got.substr(length + 16)))) break;
                    const auto n = ::recv(c, buffer, sizeof buffer, 0);
                    if (n <= 0) break;
                    got.append(buffer, static_cast<size_t>(n));
                }
                requests.push_back(got);
                if (!answer.empty()) ::send(c, answer.data(), answer.size(), MSG_NOSIGNAL);
                else while (!stop) ::usleep(5000);
                ::close(c);
            }
        });
    }
    ~LocalServer() { done(); }
    void done() {
        stop = true;
        if (thread.joinable()) thread.join();
        if (socket >= 0) ::close(socket);
        socket = -1;
    }
    std::string url(const std::string& path = "/v1/x", const std::string& host = "127.0.0.1") const {
        return "http://" + host + ":" + std::to_string(port) + path;
    }
};

std::string http(const std::string& body, const std::string& status = "200 OK", const std::string& more = "") {
    return "HTTP/1.1 " + status + "\r\nContent-Type: application/json; charset=utf-8\r\nContent-Length: " + std::to_string(body.size()) +
           "\r\n" + more + "Connection: close\r\n\r\n" + body;
}

ServicePolicy local(const LocalServer& server) {
    ServicePolicy policy;
    policy.endpoint = server.url();
    policy.approved_addresses = {"127.0.0.1"};
    policy.allow_plaintext = true;
    policy.timeout_seconds = 5;
    return policy;
}

struct Failure {
    std::string why;
    bool transient = false;
};

Failure failure(const std::function<void()>& attempt) {
    try { attempt(); } catch (const ServiceError& e) { return {e.what(), e.transient()}; }
    return {};
}

std::string refused(const std::string& toml) {
    try { search_plan(toml_to_json(toml)); } catch (const SpecError& e) { return e.what(); }
    return "";
}

bool says(const std::string& text, const std::string& part) { return text.find(part) != std::string::npos; }

struct Bench {
    State state{temp_dir() + "/state", true};
    FakeWire wire;
    SearchUse use;
    std::vector<double> waits;
    std::unique_ptr<Searcher> searcher;
    double now = kNow;
    explicit Bench(const std::string& toml) {
        searcher = std::make_unique<Searcher>(search_plan(toml_to_json(toml)), wire, [this](double s) { waits.push_back(s); });
    }
    SearchResult find(const std::string& text = "find ports", int results = 2, const std::string& progress = "") {
        SearchAsk ask;
        ask.text = text;
        ask.results = results;
        ask.now = now;
        return searcher->find(ask, state, use, progress);
    }
    const ServiceRequest& last() const { return wire.calls.back().request; }
};

const std::string kSearx = "[search]\nschema = \"chimera.searxng/2\"\nendpoint = \"https://search.example/search\"\nlanguage = \"zh-TW\"\nsafe_search = 1\n"
                           "time_range = \"month\"\n";
const std::string kAhmia = R"([search]
schema = "ghimera.ahmia/1"
endpoint = "https://index.private.invalid/tor-snapshot/_search"
approved_addresses = ["10.0.0.10"]
allow_plaintext = false
allow_plaintext_credentials = false
authorization = "none"
timeout_seconds = 10.0
max_request_bytes = 16384
max_response_bytes = 131072
max_header_bytes = 8192
index_name = "tor-snapshot"
index_revision = "operator-declared-snapshot-1"
query_operator = "and"
max_results = 20
snippet_chars = 512
age_policy = "bounded_age"
max_observation_age_seconds = 604800
[[search.query_fields]]
name = "title"
boost = 2.0
[[search.query_fields]]
name = "content"
boost = 1.0
)";
const std::string kMcp = "[search]\nschema = \"ghimera.mcp-leads/1\"\nendpoint = \"https://mcp.example.org/";

std::string rows(const std::string& host, int count) {
    std::string out;
    for (int i = 1; i <= count; ++i)
        out += (i > 1 ? "," : "") + std::string("{\"url\":\"https://") + host + "/" + std::to_string(i) + "\",\"title\":\"" + host + "\"}";
    return "{\"results\":[" + out + "]}";
}

std::string engine(const std::string& id, const std::string& more = "") {
    return "[[discovery.providers]]\nid = \"" + id + "\"\ndomains = [\"open_web\"]\nquery_disclosure = \"planned_query\"\nuse_contract = \"crawl_and_retain\"\n" + more +
           "[discovery.providers.binding]\nschema = \"chimera.searxng/1\"\nendpoint = \"https://" + id + ".example/search\"\nlanguage = \"all\"\n";
}

std::string several(const std::string& settings, const std::string& engines) {
    return "[discovery]\nschema = \"ghimera.discovery/1\"\ntarget_domains = [\"open_web\"]\n" + settings + engines;
}

std::vector<std::string> urls(const SearchResult& result) {
    std::vector<std::string> out;
    for (const auto& hit : result.hits) out.push_back(hit.url);
    return out;
}

}  // namespace

TEST(a_service_call_carries_its_credential_and_nothing_from_the_environment) {
    LocalServer server(http(R"({"ok":true})", "200 OK", "X-Extra: 1\r\n"));
    ::setenv("SEARCH_TEST_KEY", "k-secret-1", 1);
    ::setenv("http_proxy", "http://127.0.0.1:9", 1);
    auto policy = local(server);
    policy.authorization = "bearer";
    policy.credential_env = {"SEARCH_TEST_UNSET", "SEARCH_TEST_KEY"};
    CHECK_THROWS(policy.check());  // a credential over plain http is a decision of its own
    policy.allow_plaintext_credentials = true;
    ServiceRequest request;
    request.body = "{\"q\":1}";
    CurlServiceWire wire;
    const auto response = wire.send(policy, request);
    policy.authorization = "api_key";
    wire.send(policy, request);
    policy.credential_env = {"SEARCH_TEST_UNSET"};
    CHECK(policy.credential_missing());
    const auto missing = failure([&] { wire.send(policy, request); });
    ::unsetenv("http_proxy");
    server.done();
    CHECK_EQ(response.status, 200);
    CHECK_EQ(response.body, std::string(R"({"ok":true})"));
    CHECK_EQ(response.content_type(), std::string("application/json"));
    CHECK_EQ(response.headers.at("x-extra"), std::string("1"));
    CHECK_EQ(server.requests.size(), size_t(2));
    CHECK(starts_with(server.requests[0], "POST /v1/x HTTP/1.1\r\n") && ends_with(server.requests[0], "\r\n\r\n{\"q\":1}"));
    CHECK(says(server.requests[0], "Authorization: Bearer k-secret-1\r\n") && says(server.requests[0], "Content-Type: application/json\r\n"));
    CHECK(says(server.requests[1], "Authorization: ApiKey k-secret-1\r\n"));
    CHECK(says(missing.why, "$SEARCH_TEST_UNSET") && !missing.transient);
}

TEST(a_service_call_stays_within_its_addresses_sizes_and_time_and_follows_nothing) {
    LocalServer server(http("{\"a\":\"" + std::string(500, 'x') + "\"}", "302 Found", "Location: http://127.0.0.1:1/elsewhere\r\n"));
    auto policy = local(server);
    CurlServiceWire wire;
    ServiceRequest request;
    CHECK_EQ(wire.send(policy, request).status, 302);
    request.max_bytes = 100;
    CHECK(says(failure([&] { wire.send(policy, request); }).why, "size limit"));
    request.max_bytes = 0;
    policy.max_header_bytes = 40;
    CHECK(says(failure([&] { wire.send(policy, request); }).why, "size limit"));
    policy.max_header_bytes = 4096;
    policy.max_request_bytes = 3;
    request.body = "1234";
    const auto before = server.requests.size();
    CHECK(says(failure([&] { wire.send(policy, request); }).why, "max_request_bytes"));
    policy.max_request_bytes = 100;
    // Every address a name has must be approved, or none is contacted.
    policy.endpoint = server.url("/v1/x", "service.test");
    for (const auto& addresses : std::vector<std::vector<std::string>>{{"127.0.0.2"}, {"127.0.0.1", "10.0.0.1"}}) {
        CurlServiceWire elsewhere([&](const std::string&, int) { return addresses; });
        CHECK(says(failure([&] { elsewhere.send(policy, request); }).why, "not approved"));
    }
    CurlServiceWire nowhere([](const std::string&, int) { return std::vector<std::string>{}; });
    CHECK(failure([&] { nowhere.send(policy, request); }).transient);
    CHECK_EQ(server.requests.size(), before);
    CurlServiceWire pinned([](const std::string&, int) { return std::vector<std::string>{"127.0.0.1"}; });
    CHECK_EQ(pinned.send(policy, request).status, 302);
    // A provider's own public service may not lead to this machine.
    policy.reach = ServiceReach::open;
    policy.approved_addresses.clear();
    CHECK(says(failure([&] { pinned.send(policy, request); }).why, "not approved"));
    server.done();
    CHECK(says(server.requests.back(), "Host: service.test:"));

    LocalServer silent("");
    auto slow = local(silent);
    request.timeout_seconds = 0.2;
    CHECK(failure([&] { wire.send(slow, request); }).transient);
    request.timeout_seconds = 0;
    request.cancelled = [] { return true; };
    CHECK(says(failure([&] { wire.send(slow, request); }).why, "cancelled"));
}

TEST(a_service_is_private_or_one_approved_https_gateway) {
    const auto valid = [](const std::string& endpoint, const std::vector<std::string>& addresses, const std::string& origin = "", bool shared = false) {
        ServicePolicy policy;
        policy.endpoint = endpoint;
        policy.approved_addresses = addresses;
        if (!origin.empty()) policy.reach = ServiceReach::gateway;
        policy.gateway_origin = origin;
        policy.gateway_shared = shared;
        try { policy.check(); } catch (const std::invalid_argument&) { return false; }
        return true;
    };
    const std::string origin = "https://inference.example.invalid", endpoint = origin + "/v1/chat/completions";
    for (const char* address : {"10.0.0.1", "127.0.0.1", "192.168.1.4", "172.16.0.1", "::1", "fc00::1"}) {
        CHECK(valid(endpoint, {address}));
        CHECK(!valid(endpoint, {address}, origin));
        CHECK(!valid(endpoint, {address}, origin, true));
    }
    for (const char* address : {"8.8.8.8", "2001:4860:4860::8888", "100.63.255.255", "100.128.0.0"}) {
        CHECK(!valid(endpoint, {address}));
        CHECK(valid(endpoint, {address}, origin));
    }
    CHECK(!valid(endpoint, {"100.64.0.2"}) && !valid(endpoint, {"100.64.0.2"}, origin) && valid(endpoint, {"100.64.0.2"}, origin, true));
    for (const char* address : {"169.254.169.254", "100.100.100.200", "168.63.129.16", "192.0.2.1", "224.0.0.1", "0.0.0.0", "::", "fe80::1", "2001:db8::1",
                                "::ffff:8.8.8.8", "::ffff:100.64.0.2", "2002:808:808::1", "64:ff9b::a9fe:a9fe", "010.0.0.1", "0:0:0:0:0:0:0:1", "name"}) {
        CHECK(!valid(endpoint, {address}));
        CHECK(!valid(endpoint, {address}, origin, true));
    }
    CHECK(!valid(endpoint, {}) && !valid(endpoint, {"10.0.0.1", "10.0.0.1"}) && !valid("https://10.0.0.2/x", {"10.0.0.1"}));
    for (const char* bad : {"http://inference.example.invalid/v1", "https://other.example.invalid/v1", "https://inference.example.invalid:444/v1",
                            "https://owner:secret@inference.example.invalid/v1", "https://inference.example.invalid/v1?", "https://inference.example.invalid/v1#"})
        CHECK(!valid(bad, {"8.8.8.8"}, origin));
    for (const char* bad : {"http://inference.example.invalid", "https://inference.example.invalid/", "https://inference.example.invalid:443", "https://INFERENCE.example.invalid",
                            "https://inference.example.invalid.", "https://inference.example.invalid:0", "https://owner@inference.example.invalid", "https://inference..example.invalid"})
        CHECK(!valid(endpoint, {"8.8.8.8"}, bad));

    const auto read = [](const std::string& toml) {
        const auto raw = toml_to_json(toml);
        strict::Model table(raw, "model");
        auto policy = read_service(table);
        table.finish();
        return policy;
    };
    const std::string gateway = "endpoint = \"" + endpoint + "\"\napproved_addresses = [\"8.8.8.8\"]\nauthorization = \"bearer\"\ncredential_env = \"MODEL_KEY\"\n"
                                "[gateway]\nschema = \"ghimera.self-hosted-gateway/1\"\norigin = \"" + origin + "\"\n";
    CHECK(read(gateway).reach == ServiceReach::gateway && !read(gateway).gateway_shared);
    CHECK(read(gateway + "address_scope = \"global_or_shared\"\n").gateway_shared);
    CHECK_THROWS(read(gateway + "verify = false\n"));
    CHECK_THROWS(read(replace_all(gateway, "MODEL_KEY", "sk-the-value")));

    // A gateway that redirects is refused, and its name resolves to nothing but the approved addresses.
    auto policy = read(replace_all(gateway, "MODEL_KEY", "SEARCH_TEST_KEY"));
    CurlServiceWire wire([](const std::string&, int) { return std::vector<std::string>{"8.8.8.8", "1.1.1.1"}; });
    CHECK(says(failure([&] { wire.send(policy, {}); }).why, "not approved"));
}

TEST(a_busy_server_is_waited_for_and_a_wrong_answer_is_not) {
    std::vector<double> waits;
    int tries = 0;
    const auto run = [&](const RetryPolicy& policy, int busy, bool transient) {
        waits.clear();
        tries = 0;
        return retry_transient(policy, [&] {
            if (++tries <= busy) throw ServiceError("busy", transient);
            return tries;
        }, [&](double s) { waits.push_back(s); });
    };
    CHECK_EQ(run({}, 1, true), 2);
    CHECK_THROWS(run({}, 1, false));
    CHECK_EQ(tries, 1);
    CHECK_THROWS(run({10, 1, 4}, 100, true));
    CHECK(waits == std::vector<double>({1, 2, 4}));  // the next wait would pass ten seconds
    for (const int status : {408, 409, 425, 429, 500, 502, 503, 504}) CHECK(transient_status(status));
    for (const int status : {200, 400, 401, 404, 501}) CHECK(!transient_status(status));
    CHECK_THROWS(read_retry(toml_to_json("initial_backoff_seconds = 40\n"), "retry"));
}

TEST(a_searxng_server_answers_in_json_or_in_its_own_page) {
    Bench b(kSearx + "response_format = \"json\"\n");
    b.wire.answer = [](const auto&) { return FakeWire::json(R"({"query":"x","results":[{"url":"https://a.example/1","title":"港口","content":"c","engine":"e"},{"url":"https://a.example/2","title":"B"},{"url":"https://a.example/3","title":"C"}]})"); };
    const auto result = b.find("港口 & docks/1");
    CHECK_EQ(b.last().method, std::string("GET"));
    CHECK_EQ(b.last().query, std::string("q=%E6%B8%AF%E5%8F%A3+%26+docks%2F1&language=zh-TW&safesearch=1&time_range=month&format=json"));
    CHECK(urls(result) == std::vector<std::string>({"https://a.example/1", "https://a.example/2"}));
    CHECK_EQ(result.hits[0].title, std::string("港口"));
    CHECK_EQ(result.hits[0].provider, std::string("searxng/search-api/1"));
    for (const auto& body : {"{}", "{\"results\":[{\"title\":\"no address\"}]}", "not json", "{\"results\":{}}"}) {
        b.wire.answer = [body](const auto&) { return FakeWire::json(body); };
        CHECK_EQ(b.find().refused, std::string("search_failed"));
    }
    b.wire.answer = [](const auto&) { return ServiceResponse{200, "<html></html>", {{"content-type", "text/html"}}}; };
    CHECK(says(b.find().detail, "configured format"));  // JSON is switched off there; the page is not read instead
    CHECK_EQ(b.last().query.find("theme"), std::string::npos);
    SearchAsk ask;
    ask.text = "x y z";
    ask.language = "ja";
    b.searcher->find(ask, b.state, b.use);
    CHECK(says(b.last().query, "&language=ja&"));

    const std::string page = R"(<!doctype html><html><body><a href="https://irrelevant.example/preferences">Preferences</a><div id="results"><div id="urls">
<article class="result result-default category-general"><a class="url_header" href="https://example.org/one">display URL</a>
<h3><a href="https://example.org/one">港口 <b>報告</b></a></h3><p class="content">原文 <strong>摘要</strong> &amp; evidence.</p>
<a class="cache_link" href="https://cache.example/one">cached</a></article>
<article class="result result-default"><h3><a href="/two">Second</a></h3></article></div></div></body></html>)";
    Bench h(kSearx + "response_format = \"html\"\n");
    std::string body = page;
    int status = 200;
    h.wire.answer = [&](const auto&) { return ServiceResponse{status, body, {{"content-type", "text/html; charset=utf-8"}}}; };
    const auto read = h.find();
    CHECK(says(h.last().query, "&theme=simple") && !says(h.last().query, "format="));
    CHECK(urls(read) == std::vector<std::string>({"https://example.org/one", "https://search.example/two"}));
    CHECK_EQ(read.hits[0].title, std::string("港口 報告"));
    CHECK_EQ(read.hits[0].snippet, std::string("原文 摘要 & evidence."));
    body = "<div id='results'><div id='urls'></div></div>";
    CHECK(h.find().refused.empty() && h.find().hits.empty());
    for (const auto& bad : {std::string("<html><h3><a href='https://example.org/one'>Not a results page</a></h3></html>"),
                            replace_all(replace_all(page, "<h3><a", "<h3><span"), "</a></h3>", "</span></h3>"),
                            std::string("<html><title>Just a moment...</title><div id='cf-chl-widget'>challenge</div></html>")}) {
        body = bad;
        CHECK_EQ(h.find().refused, std::string("search_failed"));
    }
    body = page;
    status = 302;
    CHECK(says(h.find().detail, "HTTP 302"));
}

TEST(an_ahmia_index_is_asked_exactly_and_partly_answered_is_not_answered) {
    Bench b(kAhmia);
    const auto packet = [](const std::string& change_from = "", const std::string& to = "") {
        const std::string whole = R"({"timed_out":false,"_shards":{"total":1,"successful":1,"skipped":0,"failed":0},"hits":{"hits":[{"_index":"tor-snapshot","_id":"source-1","_score":14.25,"_source":{"url":"http://)" +
            kOnion + R"(/report","title":"港口調查","meta":"Index excerpt only","content":"Longer index content","updated_on":"2026-12-09T09:19:00+00:00","is_banned":false}}]}})";
        if (!change_from.empty()) CHECK(says(whole, change_from));
        return FakeWire::json(change_from.empty() ? whole : replace_all(whole, change_from, to));
    };
    b.wire.answer = [&](const auto&) { return packet(); };
    const auto result = b.find(R"(find ports {"query":{"match_all":{}}})");
    CHECK_EQ(b.last().body, std::string(R"({"size":2,"track_total_hits":false,"_source":["url","title","meta","content","updated_on","is_banned"],"query":{"bool":{"must":[{"multi_match":{"query":"find ports {\"query\":{\"match_all\":{}}}","fields":["title^2.0","content^1.0"],"operator":"and"}}],"filter":[{"term":{"is_banned":false}},{"range":{"updated_on":{"gte":"2026-12-02T09:20:00Z","lte":"2026-12-09T09:20:00Z"}}}]}}})"));
    CHECK_EQ(result.hits.size(), size_t(1));
    const auto& hit = result.hits.front();
    CHECK_EQ(hit.snippet, std::string("Index excerpt only"));
    CHECK_EQ(hit.index.str("hit_id") + " " + hit.index.str("updated_on") + " " + hit.index.str("index_revision"),
             std::string("source-1 2026-12-09T09:19:00+00:00 operator-declared-snapshot-1"));
    CHECK_EQ(hit.index.find("retrieval_score")->as_number(), 14.25);
    // The same name the Python collector gives this index, so records of both agree.
    CHECK_EQ(hit.provider, std::string("ahmia/index-search/1:d6ce631b224205a897e3683da212bac8e07f1451458ef10b647898ac8446cd11"));
    for (const auto& [from, to] : std::vector<std::pair<std::string, std::string>>{
             {"\"timed_out\":false", "\"timed_out\":true"}, {"\"timed_out\":false", "\"timed_out\":0"},
             {"\"successful\":1,\"skipped\":0,\"failed\":0", "\"successful\":0,\"skipped\":0,\"failed\":1"},
             {"\"is_banned\":false", "\"is_banned\":true"}, {"tor-snapshot", "another-index"}, {kOnion, "not-validated.onion"},
             {kOnion, "b" + kOnion.substr(1)}, {kOnion, kOnion + ":broken"}, {"2026-12-09T09:19", "2026-12-10T09:19"},
             {"2026-12-09T09:19", "2026-11-09T09:19"}, {"\"_score\":14.25,", ""}}) {
        b.wire.answer = [&](const auto&) { return packet(from, to); };
        CHECK_EQ(b.find().refused, std::string("search_failed"));
    }
    CHECK(is_onion_v3("www." + kOnion) && !is_onion_v3("abcdefghijklmnop.onion"));
    CHECK(says(refused(replace_all(kAhmia, "tor-snapshot/_search", "tor-snapshot/_delete")), "_search"));
    CHECK(says(refused(replace_all(kAhmia, "10.0.0.10", "8.8.8.8")), "not private"));
    CHECK(says(refused(replace_all(kAhmia, "max_observation_age_seconds = 604800\n", "")), "bounded_age"));
    CHECK(says(refused(replace_all(kAhmia, "authorization = \"none\"", "authorization = \"api_key\"")), "credential_env"));
}

TEST(private_index_bindings_keep_their_reader_domain_even_when_renamed) {
    const auto service = search_plan(toml_to_json(kAhmia));
    CHECK(!service.providers.front().open_web && service.providers.front().onion);
    const auto scoped = R"([discovery]
schema = "ghimera.discovery/1"
target_domains = ["onion"]
allow_cross_domain_expansion = false
[[discovery.providers]]
id = "independent"
domains = ["onion"]
query_disclosure = "planned_query"
use_contract = "crawl_and_retain"
)" + replace_all(kAhmia, "[search", "[discovery.providers.binding");
    const auto named = search_plan(toml_to_json(scoped));
    CHECK(!named.providers.front().open_web && named.providers.front().onion);
    CHECK_EQ(named.providers.front().engine->identity(), service.providers.front().engine->identity());
    CHECK(says(refused(replace_all(scoped, "domains = [\"onion\"]", "domains = [\"open_web\"]")),
               "supports onion addresses only"));
}

TEST(a_search_tool_is_called_through_its_route_or_an_mcp_session) {
    const std::string leads = R"({"data":{"query":"find ports","answer":"prose with https://not-a-lead.example/x","queries_used":["port research"],"notes":[],"leads":[{"url":"https://example.org/report","title":"港口調查","snippet":"s"}]}})";
    ::setenv("SEARCH_TEST_KEY", "k-secret-1", 1);
    Bench b(kMcp + "api/v1/tools/web.search/invocations\"\ntool_name = \"web.search\"\ncredential_env = \"SEARCH_TEST_KEY\"\n");
    std::string body = leads;
    b.wire.answer = [&](const auto&) { return FakeWire::json(body); };
    CHECK(urls(b.find()) == std::vector<std::string>{"https://example.org/report"});
    CHECK_EQ(b.last().body, std::string(R"({"args":{"query":"find ports","limit":2}})"));
    CHECK_EQ(b.wire.calls.back().policy.authorization, std::string("bearer"));
    for (const auto& bad : {replace_all(leads, "\"query\":\"find ports\"", "\"query\":\"another\""), replace_all(leads, "\"leads\"", "\"lead\""),
                            replace_all(leads, "https://example.org/report", "file:///etc/passwd"),
                            std::string(R"({"data":{"leads":[],"queries_used":[],"notes":["provider not configured"]}})")}) {
        body = bad;
        CHECK_EQ(b.find().refused, std::string("search_failed"));
    }

    // Any other address speaks the Model Context Protocol: open, announce, call, close.
    Bench m(kMcp + "mcp\"\ntool_name = \"onion_search\"\nresults_path = [\"results\"]\nlimit_argument = \"\"\n");
    std::string result = R"({"content":[{"type":"text","text":"{\"results\":[{\"url\":\"https://example.org/a\"}]}"}]})";
    m.wire.answer = [&](const FakeWire::Call& call) -> ServiceResponse {
        if (call.request.method == "DELETE") return {405, "", {}};
        const auto asked = json::parse(call.request.body);
        if (asked.str("method") == "initialize")
            return {200, R"({"jsonrpc":"2.0","id":1,"result":{"protocolVersion":"2025-03-26","capabilities":{}}})", {{"content-type", "application/json"}, {"mcp-session-id", "s-1"}}};
        if (asked.str("method") == "notifications/initialized") return {202, "", {}};
        return {200, "event: message\r\ndata: {\"jsonrpc\":\"2.0\",\"method\":\"notifications/progress\"}\r\n\r\nevent: message\r\ndata: {\"jsonrpc\":\"2.0\",\"id\":2,\"result\":" + result + "}\r\n\r\n",
                {{"content-type", "text/event-stream"}}};
    };
    CHECK(urls(m.find()) == std::vector<std::string>{"https://example.org/a"});
    CHECK_EQ(m.wire.calls.size(), size_t(4));
    CHECK_EQ(m.wire.calls[2].request.body, std::string(R"({"jsonrpc":"2.0","id":2,"method":"tools/call","params":{"name":"onion_search","arguments":{"query":"find ports"}}})"));
    CHECK((m.wire.calls[2].request.headers.back() == std::pair<std::string, std::string>("Mcp-Session-Id", "s-1")));
    result = R"({"structuredContent":{"results":[]}})";
    CHECK(m.find().refused.empty());
    for (const char* bad : {R"({"isError":true,"structuredContent":{"results":[]}})", R"({"content":[]})", R"({"content":[{"type":"image"}]})"}) {
        result = bad;
        CHECK_EQ(m.find().refused, std::string("search_failed"));
    }
    CHECK(says(refused(kMcp + "mcp\"\nlimit_argument = \"query\"\n"), "differs"));
    CHECK(says(refused(replace_all(kMcp, "https:", "http:") + "mcp\"\napproved_addresses = [\"100.64.0.9\"]\ncredential_env = \"A\"\n"), "allow_plaintext_credentials"));
    CHECK_EQ(refused(replace_all(kMcp, "https:", "http:") + "mcp\"\napproved_addresses = [\"100.64.0.9\"]\ncredential_env = \"A\"\nallow_plaintext_credentials = true\n"), std::string());
}

TEST(gemini_is_asked_with_google_search_and_its_links_are_read_not_followed) {
    const std::string redirect = "https://vertexaisearch.cloud.google.com/grounding-api-redirect/AUZIYQ";
    Bench b("schema = \"ghimera.gemini-grounding/1\"\n");  // the file the Python worker takes with --grounding
    int status = 200;
    std::string body = R"({"candidates":[{"content":{"parts":[{"text":"Prose."}]},"groundingMetadata":{"webSearchQueries":["q"],"groundingChunks":[{"web":{"uri":")" + redirect +
        R"(1","title":"notice"}},{"web":{"uri":")" + redirect + R"(2","title":"local"}},{"web":{"uri":")" + redirect +
        R"(3"}},{"web":{"uri":"https://outlet.example.test/public/asean","title":"outlet"}}]}}]})";
    b.wire.answer = [&](const FakeWire::Call& call) -> ServiceResponse {
        if (call.request.method == "HEAD") {
            CHECK(call.policy.authorization == "none" && call.request.timeout_seconds == 8);
            return {302, "", {{"location", ends_with(call.policy.endpoint, "2") ? "http://10.0.0.5/internal" : "https://agenda.example.test/asean-summit"}}};
        }
        return FakeWire::json(body, status);
    };
    const auto result = b.find("summit dates", 8);
    CHECK(urls(result) == std::vector<std::string>({"https://agenda.example.test/asean-summit", "https://outlet.example.test/public/asean"}));
    const auto& post = b.wire.calls.front();
    CHECK_EQ(post.policy.endpoint, std::string("https://generativelanguage.googleapis.com/v1beta/models/gemini-3.6-flash:generateContent"));
    CHECK(post.policy.credential_header == "x-goog-api-key" && post.policy.credential_env == std::vector<std::string>({"GEMINI_API_KEY", "GOOGLE_API_KEY"}));
    CHECK(json::parse(post.request.body).find("tools")->as_array().front().has("google_search"));
    CHECK(says(post.request.body, "summit dates\\n\\nAnswer from official"));
    body = "{\"candidates\":[{}]}";
    CHECK(says(b.find().detail, "did not search"));
    status = 429;
    CHECK(says(b.find().detail, "HTTP 429"));
    CHECK_EQ(b.searcher->receipt(b.state, b.use, kNow).find("gemini-grounding")->integer("calls"), 3);  // the links it resolves are not searches
}

TEST(engines_take_turns_or_answer_together) {
    Bench b(several("", engine("one") + engine("two")));
    b.wire.answer = [](const FakeWire::Call& call) { return FakeWire::json(says(call.policy.endpoint, "one.") ? rows("one", 0) : rows("two", 2)); };
    CHECK(urls(b.find()) == std::vector<std::string>({"https://two/1", "https://two/2"}));  // nothing found is a reason to go on
    CHECK(starts_with(b.find().hits.front().provider, "binding:two/discovery-binding/1:"));
    b.wire.answer = [](const FakeWire::Call& call) { return FakeWire::json(says(call.policy.endpoint, "one.") ? rows("one", 1) : rows("two", 2)); };
    CHECK(urls(b.find()) == std::vector<std::string>{"https://one/1"});
    CHECK_EQ(b.wire.asked("https://two.example/search"), 2);

    Bench f(several("mode = \"fanout\"\nprovider_concurrency = 2\n", engine("one") + engine("two") + engine("three")));
    f.wire.answer = [](const FakeWire::Call& call) {
        if (says(call.policy.endpoint, "three.")) return FakeWire::json("", 503);
        return FakeWire::json(says(call.policy.endpoint, "one.") ? rows("one", 2) : replace_all(rows("two", 2), "https://two/1", "https://one/1"));
    };
    const auto together = f.find();  // one engine down does not lose the others' answers
    CHECK(urls(together) == std::vector<std::string>({"https://one/1", "https://one/2", "https://two/2"}));
    const auto receipt = f.searcher->receipt(f.state, f.use, kNow);
    CHECK_EQ(json::dump(receipt), std::string(R"({"one":{"calls":1,"failed":0,"answers":2,"calls_today":1},"two":{"calls":1,"failed":0,"answers":2,"calls_today":1},"three":{"calls":1,"failed":1,"answers":0,"calls_today":1}})"));
}

TEST(an_engine_that_keeps_failing_is_left_alone_and_a_busy_one_is_asked_again) {
    Bench b(several("", engine("one", "consecutive_failure_limit = 2\n") + engine("two")));
    b.wire.answer = [](const FakeWire::Call& call) { return says(call.policy.endpoint, "one.") ? FakeWire::json("", 500) : FakeWire::json(rows("two", 1)); };
    for (int i = 0; i < 4; ++i) CHECK_EQ(b.find().hits.size(), size_t(1));
    CHECK_EQ(b.wire.asked("https://one.example/search"), 2);
    CHECK_EQ(b.searcher->receipt(b.state, b.use, kNow).find("one")->str("held"), std::string("circuit_open"));

    Bench r(kSearx + "response_format = \"json\"\n[retry]\nmax_wait_seconds = 20\n");
    int busy = 2;
    r.wire.answer = [&](const auto&) { return busy-- > 0 ? FakeWire::json("", 503) : FakeWire::json(rows("a", 1)); };
    CHECK_EQ(r.find().hits.size(), size_t(1));
    double waited = 0;
    for (const double s : r.waits) waited += s;
    CHECK_EQ(waited, 3.0);
    CHECK_EQ(r.searcher->receipt(r.state, r.use, kNow).find("searxng")->integer("calls"), 3);  // each try is a call
}

TEST(searches_stop_at_the_days_limit) {
    Bench b(several("", engine("one", "calls_per_day = 1\n") + engine("two")) + "[limits]\ncalls_per_day = 3\n");
    b.wire.answer = [](const FakeWire::Call& call) { return FakeWire::json(rows(says(call.policy.endpoint, "one.") ? "one" : "two", 1)); };
    CHECK(urls(b.find()) == std::vector<std::string>{"https://one/1"});
    CHECK(urls(b.find()) == std::vector<std::string>{"https://two/1"});
    CHECK(urls(b.find()) == std::vector<std::string>{"https://two/1"});
    CHECK_EQ(b.find().refused, std::string("search_limit"));
    CHECK_EQ(b.wire.calls.size(), size_t(3));
    const auto row = *b.searcher->receipt(b.state, b.use, kNow).find("one");
    CHECK_EQ(row.str("held") + " " + std::to_string(row.integer("calls_per_day")), std::string("daily_limit 1"));
    b.now += 86400;
    SearchUse tomorrow;
    SearchAsk ask;
    ask.text = "again";
    ask.now = b.now;
    CHECK_EQ(b.searcher->find(ask, b.state, tomorrow).hits.size(), size_t(1));
    CHECK_EQ(b.searcher->receipt(b.state, tomorrow, b.now).find("one")->integer("calls_today"), 1);
}

TEST(a_question_whose_answers_dry_up_starts_with_another_engine) {
    Bench b(several("cold_start_fanout = true\nstagnation_window = 2\nmin_new_documents = 1\nmax_strategy_changes = 1\n", engine("one") + engine("two")));
    b.wire.answer = [](const FakeWire::Call& call) { return FakeWire::json(rows(says(call.policy.endpoint, "one.") ? "one" : "two", 1)); };
    CHECK_EQ(b.find("q q q", 2, "w:k").hits.size(), size_t(2));  // the first time, all of them
    b.searcher->learned(b.state, "w:k", 2);
    for (int i = 0; i < 2; ++i) {
        CHECK(urls(b.find("q q q", 2, "w:k")) == std::vector<std::string>{"https://one/1"});
        b.searcher->learned(b.state, "w:k", 0);
    }
    for (int i = 0; i < 3; ++i) {
        CHECK(urls(b.find("q q q", 2, "w:k")) == std::vector<std::string>{"https://two/1"});
        b.searcher->learned(b.state, "w:k", 0);  // max_strategy_changes = 1: it stays there
    }
}

TEST(onion_and_open_web_answers_are_kept_apart) {
    const std::string onions = replace_all(replace_all(engine("onions"), "[\"open_web\"]", "[\"onion\"]"), "onions.example", "o.example");
    const std::string both = replace_all(several("allow_cross_domain_expansion = true\nmode = \"fanout\"\n", engine("web") + onions), "target_domains = [\"open_web\"]", "target_domains = [\"open_web\", \"onion\"]");
    Bench b(both);
    b.wire.answer = [](const auto&) { return FakeWire::json("{\"results\":[{\"url\":\"https://a.example/\",\"title\":\"\"},{\"url\":\"http://" + kOnion + "/\",\"title\":\"\"}]}"); };
    CHECK_EQ(b.find().hits.size(), size_t(2));
    Bench web(several("", engine("web")));
    web.wire.answer = b.wire.answer;
    CHECK(urls(web.find()) == std::vector<std::string>{"https://a.example/"});
    CHECK(says(refused(replace_all(both, "allow_cross_domain_expansion = true\n", "")), "allow_cross_domain_expansion"));
    CHECK(says(refused(several("", engine("web") + engine("web"))), "repeats"));
    CHECK(says(refused(several("", engine("web") + onions)), "covers none"));
    CHECK(says(refused(several("", engine("web", "max_calls = 3\n"))), "max_calls' is refused: the core no longer has run ceilings"));
    CHECK(says(refused(kSearx + "response_format = \"json\"\n" + several("", engine("web"))), "either [search] or [discovery]"));
    CHECK(says(refused(several("", replace_all(engine("web"), "chimera.searxng/1", "chimera.corpus/1"))), "binding.schema"));
    const std::string hidden = replace_all(kSearx, "https://search.example", "http://" + kOnion) + "response_format = \"json\"\n";
    CHECK(says(refused(hidden), "--tor-proxy"));
    CHECK_EQ(search_plan(toml_to_json(hidden), "socks5h://127.0.0.1:9050").providers.front().engine->service().proxy, std::string("socks5h://127.0.0.1:9050"));
}

TEST(the_example_search_file_is_readable) {
    const auto plan = load_search_file(std::string(GHN_FIXTURES) + "/../../../examples/native-search.toml");
    CHECK_EQ(plan.providers.size(), size_t(2));
    CHECK(plan.providers[1].calls_per_day == 40 && plan.calls_per_day == 200 && plan.retry.has_value());
}

TEST(a_providers_name_is_the_python_collectors) {
    const auto plan = search_plan(toml_to_json(R"([discovery]
schema = "ghimera.discovery/1"
target_domains = ["open_web", "onion"]
allow_cross_domain_expansion = true
mode = "ordered_fallback"
cold_start_fanout = true
provider_concurrency = 2
stagnation_window = 2
min_new_documents = 1
min_new_answers = 1
max_strategy_changes = 3
[[discovery.providers]]
id = "web"
domains = ["open_web"]
query_disclosure = "planned_query"
use_contract = "crawl_and_retain"
max_response_bytes = 65536
max_results = 8
timeout_seconds = 15.0
consecutive_failure_limit = 3
[discovery.providers.binding]
schema = "ghimera.mcp-leads/1"
endpoint = "https://discovery.example/mcp"
tool_name = "web_search"
[[discovery.providers]]
id = "onions"
domains = ["onion"]
query_disclosure = "planned_query"
use_contract = "crawl_and_retain"
max_response_bytes = 65536
max_results = 8
timeout_seconds = 20.0
consecutive_failure_limit = 3
[discovery.providers.binding]
schema = "ghimera.mcp-leads/1"
endpoint = "https://onion-index.example/mcp"
tool_name = "onion_search"
)"));  // examples/discovery.toml
    CHECK_EQ(plan.providers[0].identity, std::string("binding:web/discovery-binding/1:4c8508e021cbb238a14c5d1eb4f270a3e4dd97ff2a6ecd3314b8563f479d1c3f"));
    CHECK_EQ(plan.providers[1].identity, std::string("binding:onions/discovery-binding/1:143a9046938c4fb2af254dae6480e1a01b77b55b82e9469cc463529b04628bbb"));
}

TEST(a_search_server_at_an_address_of_ones_own_needs_no_second_approval) {
    for (const std::string host : {"127.0.0.1:8888", "192.168.1.20", "[::1]:8888", "localhost:8888"}) CHECK_EQ(refused(replace_all(kSearx, "https://search.example", "http://" + host) + "response_format = \"json\"\n"), std::string());
}
