#include <array>
#include <chrono>
#include <future>
#include <thread>

#include <arpa/inet.h>
#include <openssl/sha.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include "atproto_stream.hpp"
#include "fetch.hpp"
#include "pageviews.hpp"
#include "sse.hpp"
#include "testing.hpp"
#include "util.hpp"
#include "worker.hpp"

using namespace ghn;

TEST(worker_waiting_calls_expire_without_interrupting_the_active_worker) {
    using namespace std::chrono_literals;
    Worker worker({"/bin/sh", "-c", R"(
        IFS= read -r line || exit 1
        printf '%s\n' '{"schema":"ghimera.worker/1","id":"1","ok":true,"ops":["render","detect_language"]}'
        IFS= read -r line || exit 1
        printf '%s\n' '{"schema":"ghimera.worker/1","id":"2","resource":"https://fixture.test/file","max_bytes":128}'
        IFS= read -r line || exit 1
        printf '%s\n' '{"schema":"ghimera.worker/1","id":"2","ok":true}'
        IFS= read -r line || exit 1
        printf '%s\n' '{"schema":"ghimera.worker/1","id":"3","ok":true,"language":"en"}'
    )"});
    std::promise<void> entered, release;
    auto entered_future = entered.get_future();
    auto release_future = release.get_future();
    auto holding = std::async(std::launch::async, [&] {
        return worker.call("render", json::Value::object(), 7.0, {}, {}, [&](const std::string&, long long) {
            entered.set_value();
            if (release_future.wait_for(5s) != std::future_status::ready)
                throw std::runtime_error("fixture did not release the active worker");
            auto result = json::Value::object();
            result.set("ok", true);
            return result;
        });
    });
    const auto started = entered_future.wait_for(3s) == std::future_status::ready;
    CHECK(started);
    if (!started) {
        release.set_value();
        return;
    }

    const auto check_refusal = [&](double timeout, const std::function<bool()>& cancelled, const char* expected) {
        Worker::Timing timing;
        std::string error;
        try { worker.call("detect_language", json::Value::object(), timeout, cancelled, {}, {}, &timing); }
        catch (const std::runtime_error& failure) { error = failure.what(); }
        CHECK_EQ(error, std::string(expected));
        CHECK(timing.wait_seconds > 0.0 && timing.wait_seconds < 2.0);
        CHECK_EQ(timing.occupied_seconds, 0.0);
        CHECK(holding.wait_for(0s) == std::future_status::timeout);
    };
    check_refusal(0.15, {}, "worker: request deadline exceeded");
    const auto cancel_at = std::chrono::steady_clock::now() + 125ms;
    check_refusal(3.0, [&] { return std::chrono::steady_clock::now() >= cancel_at; }, "worker: request cancelled");

    release.set_value();
    CHECK(holding.get().has("ok"));
    CHECK_EQ(worker.call("detect_language", json::Value::object()).str("language"), std::string("en"));
}

TEST(pageview_gzip_counts_across_fragments_and_checks_both_member_trailers) {
    FirstAlertRecipe::Pageviews plan;
    plan.pages = {{"en", "One page"}, {"ja", "東京"}};
    plan.max_uncompressed_bytes = 200;
    const auto first = gzip_deterministic("en One_page 2 0\nen.m One_");
    const auto second = gzip_deterministic("page 7 0\nja %E6%9D%B1%E4%BA%AC 3 0\nfr Other 9 0");
    const auto body = first + std::string(2, '\0') + second;
    PageviewBody reader(plan);
    reader.reset();
    for (size_t i = 0; i != body.size(); ++i) CHECK(reader.write(std::string_view(body).substr(i, 1)));
    CHECK(reader.finish() == sha256_hex(body));
    CHECK(reader.counts() == std::vector<long long>({9, 3}));

    reader.reset();
    CHECK(reader.write(std::string_view(body).substr(0, body.size() - 1)));
    bool incomplete = false;
    try { reader.finish(); }
    catch (const std::invalid_argument&) { incomplete = true; }
    CHECK(incomplete);

    plan.max_uncompressed_bytes = 16;
    reader.reset();
    CHECK(!reader.write(body));
}

namespace {

Response loopback_http_reply(const std::string& reply, FetchRequest request, int hold_millis = 0) {
    const int listener = socket(AF_INET, SOCK_STREAM, 0);
    CHECK(listener >= 0);
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    CHECK(bind(listener, reinterpret_cast<const sockaddr*>(&address), sizeof(address)) == 0);
    CHECK(listen(listener, 1) == 0);
    socklen_t address_size = sizeof(address);
    CHECK(getsockname(listener, reinterpret_cast<sockaddr*>(&address), &address_size) == 0);
    std::jthread server([&] {
        pollfd ready{listener, POLLIN, 0};
        const int peer = poll(&ready, 1, 3000) == 1 ? accept(listener, nullptr, nullptr) : -1;
        close(listener);
        if (peer < 0) return;
        timeval timeout{3, 0};
        setsockopt(peer, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
        std::array<char, 1024> input;
        std::string request;
        while (request.size() < 8192 && request.find("\r\n\r\n") == std::string::npos) {
            const auto length = recv(peer, input.data(), input.size(), 0);
            if (length <= 0) break;
            request.append(input.data(), length);
        }
        for (size_t offset = 0; offset < reply.size();) {
            const auto length = send(peer, reply.data() + offset, reply.size() - offset, MSG_NOSIGNAL);
            if (length <= 0) break;
            offset += static_cast<size_t>(length);
        }
        if (hold_millis) {
            pollfd peer_closed{peer, POLLIN, 0};
            poll(&peer_closed, 1, hold_millis);
        }
        close(peer);
    });
    CurlTransport transport;
    transport.allow_private_for_tests(true);
    request.url = "http://127.0.0.1:" + std::to_string(ntohs(address.sin_port)) + "/data";
    request.declared_ua = true;
    return transport.get(request);
}

}  // namespace

// LeakSanitizer checks that the worker's cached libcurl handle dies with the thread.
TEST(curl_reuses_http_on_a_worker_and_releases_it_when_the_worker_exits) {
    auto work = std::async(std::launch::async, [] {
        const std::string reply = "HTTP/1.1 200 OK\r\nConnection: close\r\nContent-Length: 2\r\n\r\nok";
        FetchRequest request;
        request.timeout = 3;
        const auto first = loopback_http_reply(reply, request);
        const auto second = loopback_http_reply(reply, request);
        return first.status == 200 && first.body == "ok" && second.status == 200 && second.body == "ok";
    });
    CHECK(work.get());
}

TEST(curl_interrupts_an_incomplete_http_body_and_reuses_the_worker) {
    using namespace std::chrono_literals;
    const std::string partial = "HTTP/1.1 200 OK\r\nConnection: close\r\nContent-Length: 100\r\n\r\npartial";
    FetchRequest request;
    request.timeout = 5;
    const auto interrupt_at = std::chrono::steady_clock::now() + 350ms;
    request.cancelled = [&] { return std::chrono::steady_clock::now() >= interrupt_at; };
    bool interrupted = false;
    try { loopback_http_reply(partial, request, 3000); }
    catch (const FetchInterrupted&) { interrupted = true; }
    CHECK(interrupted);

    const std::string complete = "HTTP/1.1 200 OK\r\nConnection: close\r\nContent-Length: 2\r\n\r\nok";
    request.cancelled = {};
    const auto next = loopback_http_reply(complete, request);
    CHECK_EQ(next.body, std::string("ok"));
}

TEST(curl_pageview_body_stream_keeps_original_compressed_bytes) {
    const auto body = gzip_deterministic("en One_page 7 0\n");
    const auto reply = "HTTP/1.1 200 OK\r\nContent-Type: application/gzip\r\nContent-Encoding: gzip\r\n"
                       "Connection: close\r\nContent-Length: " + std::to_string(body.size()) + "\r\n\r\n" + body;
    FirstAlertRecipe::Pageviews plan;
    plan.pages = {{"en", "One page"}};
    plan.max_uncompressed_bytes = 100;
    PageviewBody reader(plan);
    FetchRequest request;
    request.timeout = 3;
    request.body_sink = &reader;
    const auto response = loopback_http_reply(reply, request);
    CHECK(response.status == 200 && !response.truncated && response.body.empty());
    CHECK(response.bytes == body.size() && reader.finish() == sha256_hex(body));
    CHECK(reader.counts() == std::vector<long long>({7}));
}

TEST(curl_event_stream_marks_only_the_planned_live_stop_complete) {
    const std::string wire = ": heartbeat\r\ndata: {\r\ndata: \"value\":1}\r\n\r\ndata: partial tail\n";
    const std::string head = "HTTP/1.1 200 OK\r\nContent-Type: text/event-stream; charset=utf-8\r\n\r\n";
    double began = 0;
    std::vector<std::string> received;
    EventStreamBody decoder({0.25, {}}, [&](double epoch) { began = epoch; received.clear(); },
                            [&](const std::string& frame) { received.push_back(frame); });
    FetchRequest request;
    request.timeout = 2;
    request.body_sink = &decoder;
    request.event_stream = decoder.window();
    const auto early = loopback_http_reply(head + wire, request);
    CHECK(early.status == 200 && !early.stream_complete);
    const auto complete = loopback_http_reply(head + wire, request, 2800);
    CHECK(complete.status == 200 && complete.stream_complete && !complete.truncated && complete.body.empty());
    CHECK(began > 0 && received == std::vector<std::string>({"{\n\"value\":1}"}));
    CHECK_EQ(decoder.digest(), sha256_hex(wire));

    request.event_stream = EventStreamWindow{2, {}};
    request.timeout = 0.4;
    const auto idle = loopback_http_reply(head + wire, request, 2800);
    CHECK(idle.status == 200 && !idle.stream_complete);

    decoder.reset();
    decoder.begin(10);
    for (size_t i = 0; i < wire.size(); ++i) CHECK(decoder.write(std::string_view(wire).substr(i, 1)));
    CHECK(received == std::vector<std::string>({"{\n\"value\":1}"}));
    CHECK(!decoder.write(std::string(65537, 'x')));
}

TEST(jetstream_keyword_minimization_matches_incumbent_casefold_and_place_rules) {
    CHECK_EQ(utf8_casefold("Straße ΜΆΪΟΣ ﬃ İ Σς"), "strasse μάϊοσ ffi i\xcc\x87 σσ");
    auto event = json::parse(R"json({
        "kind": "commit", "did": "did:plc:synthetic", "time_us": 7,
        "commit": {
            "collection": "app.bsky.feed.post", "operation": "create", "rkey": "item",
            "record": {"text":"Die Straße neben dem Amt", "langs":["de-AT"], "createdAt":"2026-12-03T01:02:03Z"}
        }
    })json");
    AtprotoRecipe recipe{};
    recipe.canonical_origin = "https://posts.example.test";
    recipe.languages = {"de"};
    recipe.keywords = {utf8_casefold("STRASSE"), utf8_casefold("不存在")};
    CHECK(atproto_post(event, recipe, {}).has_value());
    std::vector<Regex> wrong;
    wrong.emplace_back("MISSING");
    CHECK(!atproto_post(event, recipe, wrong));
    recipe.require_reported_place = true;
    CHECK(!atproto_post(event, recipe, {}));
    recipe.require_reported_place = false;
    recipe.keywords = {"strasse.*"};
    CHECK(!atproto_post(event, recipe, {}));
    recipe.keywords = {"\ndie"};
    CHECK(atproto_post(event, recipe, {}).has_value());
    CHECK(atproto_did("did:web:example.test%3A443:user"));
    CHECK_EQ(atproto_subscription("https://stream.example.test/subscribe", {"did:web:example.test%3A443:user"}, 6),
             "https://stream.example.test/subscribe?wantedCollections=app.bsky.feed.post"
             "&wantedDids=did:web:example.test%253A443:user&cursor=6");
}

namespace {
void websocket_session(bool silent) {
    CurlTransport transport;
    if (!transport.text_streams()) return;
    transport.allow_private_for_tests(true);
    const int listener = socket(AF_INET, SOCK_STREAM, 0);
    CHECK(listener >= 0);
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    CHECK(bind(listener, reinterpret_cast<const sockaddr*>(&address), sizeof(address)) == 0);
    CHECK(listen(listener, 1) == 0);
    socklen_t address_size = sizeof(address);
    CHECK(getsockname(listener, reinterpret_cast<sockaddr*>(&address), &address_size) == 0);
    std::jthread server([&] {
        pollfd ready{listener, POLLIN, 0};
        const int peer = poll(&ready, 1, 3000) == 1 ? accept(listener, nullptr, nullptr) : -1;
        close(listener);
        if (peer < 0) return;
        timeval timeout{3, 0};
        setsockopt(peer, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
        std::string request;
        std::array<char, 1024> block;
        while (request.size() < 8192 && request.find("\r\n\r\n") == std::string::npos) {
            const auto received = recv(peer, block.data(), block.size(), 0);
            if (received <= 0) break;
            request.append(block.data(), received);
        }
        const auto lower = ascii_lower(request);
        constexpr std::string_view header = "\r\nsec-websocket-key:";
        const auto pos = lower.find(header);
        if (pos != std::string::npos) {
            const auto begin = pos + header.size();
            auto magic = py_strip(request.substr(begin, request.find("\r\n", begin) - begin));
            magic += "258EAFA5-E914-47DA-95CA-C5AB0DC85B11";
            std::array<unsigned char, SHA_DIGEST_LENGTH> digest;
            SHA1(reinterpret_cast<const unsigned char*>(magic.data()), magic.size(), digest.data());
            const auto accept_key = base64_encode(std::string(reinterpret_cast<char*>(digest.data()), digest.size()));
            auto reply = "HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
                         "Sec-WebSocket-Accept: " + accept_key + "\r\n\r\n";
            if (!silent) reply += "\x01\x02" "he" "\x89\x01" "?" "\x80\x03" "llo" "\x81\x09" "oversized";
            for (size_t offset = 0; offset < reply.size();) {
                const auto sent = send(peer, reply.data() + offset, reply.size() - offset, MSG_NOSIGNAL);
                if (sent <= 0) break;
                offset += sent;
            }
        }
        if (!silent) shutdown(peer, SHUT_WR);
        // Let automatic pong finish before closing the read side.
        while (recv(peer, block.data(), block.size(), 0) > 0) {}
        close(peer);
    });
    StreamRequest request;
    request.url = "http://127.0.0.1:" + std::to_string(ntohs(address.sin_port)) + "/subscribe";
    request.connect_seconds = request.idle_seconds = 2;
    request.max_message_bytes = 8;
    if (silent) request.duration_seconds = 0.15;
    int attempts = 0;
    request.request_time = [&] { ++attempts; return 2.0; };
    auto stream = transport.open_text_stream(request);
    CHECK(stream.status == 101 && stream.connection);
    if (!stream.connection) return;
    if (silent) {
        const auto begin = std::chrono::steady_clock::now();
        CHECK(!stream.connection->next());
        CHECK(std::chrono::steady_clock::now() - begin < std::chrono::seconds(1));
        CHECK_EQ(attempts, 1);
        return;
    }
    CHECK(stream.connection->next() == "hello");
    bool refused = false;
    try { stream.connection->next(); }
    catch (const FetchError&) { refused = true; }
    CHECK(refused);
    CHECK(attempts == 1);
}
}  // namespace

TEST(curl_websocket_reassembles_text_and_bounds_message_size) { websocket_session(false); }

TEST(delegation_silent_websocket_stops_at_deadline_before_idle_timeout) { websocket_session(true); }
