#include "devtools.hpp"

#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/tcp.h>
#include <openssl/evp.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <random>

#include "private_store.hpp"
#include "url.hpp"
#include "util.hpp"
#include "worker.hpp"

namespace ghn {

using json::Value;

PipeWire::PipeWire(int socket, int log, WireBounds bounds) : socket_(socket), log_(log), bounds_(bounds) {
    ::fcntl(log_, F_SETFL, O_NONBLOCK);
}

PipeWire::~PipeWire() {
    ::close(socket_);
    ::close(log_);
}

void PipeWire::spend(size_t bytes) {
    used_ += bytes;
    if (used_ > bounds_.total) throw DevtoolsError("bound: browser.max_protocol_bytes=" + std::to_string(bounds_.total));
}

void PipeWire::read_log() {
    std::array<char, 4096> block;
    for (ssize_t n; (n = ::read(log_, block.data(), block.size())) > 0;) {
        logged_ += static_cast<size_t>(n);
        if (logged_ > bounds_.log) throw DevtoolsError("bound: browser.max_diagnostic_bytes=" + std::to_string(bounds_.log));
    }
}

void PipeWire::send(const std::string& message) {
    spend(message.size() + 1);
    for (size_t off = 0; off <= message.size();) {  // the ending zero goes with it
        const auto n = ::send(socket_, message.c_str() + off, message.size() + 1 - off, MSG_NOSIGNAL | MSG_DONTWAIT);
        if (n >= 0) {
            off += static_cast<size_t>(n);
            continue;
        }
        if (errno != EAGAIN && errno != EINTR) throw DevtoolsError("the browser is gone");
        pollfd ready{socket_, POLLOUT, 0};
        if (errno == EAGAIN && ::poll(&ready, 1, 5000) == 0) throw DevtoolsError("the browser takes no more commands");
    }
}

std::optional<std::string> PipeWire::receive(double seconds) {
    const auto until = std::chrono::steady_clock::now() + std::chrono::duration<double>(std::max(0.0, seconds));
    size_t looked = 0;
    for (;;) {
        if (const auto end = buffer_.find('\0', looked); end != std::string::npos) {
            auto message = buffer_.substr(0, end);
            buffer_.erase(0, end + 1);
            return message;
        }
        looked = buffer_.size();
        const auto left = std::chrono::duration<double, std::milli>(until - std::chrono::steady_clock::now()).count();
        pollfd ready[2]{{socket_, POLLIN, 0}, {log_, POLLIN, 0}};
        const int n = ::poll(ready, 2, static_cast<int>(std::max(0.0, left)));
        if (n < 0 && errno != EINTR) throw DevtoolsError("the browser's pipe failed");
        if (n <= 0) {
            if (left <= 1) return std::nullopt;
            continue;
        }
        if (ready[1].revents & POLLIN) read_log();
        if (!ready[0].revents) {
            if (ready[1].revents & (POLLHUP | POLLERR)) throw DevtoolsError("the browser is gone");
            continue;
        }
        std::array<char, 65536> block;
        const auto got = ::recv(socket_, block.data(), block.size(), MSG_DONTWAIT);
        if (got < 0 && (errno == EAGAIN || errno == EINTR)) continue;
        if (got <= 0) throw DevtoolsError("the browser is gone");
        spend(static_cast<size_t>(got));
        buffer_.append(block.data(), static_cast<size_t>(got));
    }
}

bool PipeWire::drained(double seconds) {
    const auto until = std::chrono::steady_clock::now() + std::chrono::duration<double>(seconds);
    std::array<char, 65536> block;
    for (int fd : {socket_, log_}) {
        ::fcntl(fd, F_SETFL, O_NONBLOCK);
        for (;;) {
            const auto n = ::read(fd, block.data(), block.size());
            if (n > 0 || (n < 0 && errno == EINTR)) continue;
            if (n == 0 || errno != EAGAIN) break;
            const auto left = std::chrono::duration<double, std::milli>(until - std::chrono::steady_clock::now()).count();
            pollfd ready{fd, POLLIN, 0};
            if (left <= 0 || ::poll(&ready, 1, static_cast<int>(left) + 1) == 0) return false;
        }
    }
    return true;
}

namespace {

// A WebSocket (RFC 6455) to this machine, without a library: libcurl speaks it only where it was built
// to, and Fedora's was not.
class SocketWire : public DevtoolsWire {
public:
    SocketWire(const std::string& url, double seconds, size_t most, std::function<bool()> cancelled) : most_(most), cancelled_(std::move(cancelled)) {
        const auto until = std::chrono::steady_clock::now() + std::chrono::duration<double>(seconds);
        const auto to = url_split(url);
        const auto host = to.hostname();
        sockaddr_storage at{};
        socklen_t size = sizeof(sockaddr_in);
        auto& four = reinterpret_cast<sockaddr_in&>(at);
        auto& six = reinterpret_cast<sockaddr_in6&>(at);
        if (::inet_pton(AF_INET, host.c_str(), &four.sin_addr) == 1 && starts_with(host, "127.")) {
            four.sin_family = AF_INET;
            four.sin_port = htons(static_cast<uint16_t>(to.port()));
        } else if (::inet_pton(AF_INET6, host.c_str(), &six.sin6_addr) == 1 && IN6_IS_ADDR_LOOPBACK(&six.sin6_addr)) {
            six.sin6_family = AF_INET6;
            six.sin6_port = htons(static_cast<uint16_t>(to.port()));
            size = sizeof six;
        } else throw DevtoolsError("the control endpoint is not on this machine");
        if (to.scheme != "ws") throw DevtoolsError("the control endpoint of a browser on this machine is ws://");
        socket_.reset(::socket(at.ss_family, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0));
        if (::connect(socket_.get(), reinterpret_cast<sockaddr*>(&at), size) && errno != EINPROGRESS) refused();
        const int now = 1;
        ::setsockopt(socket_.get(), IPPROTO_TCP, TCP_NODELAY, &now, sizeof now);
        const auto key = base64_encode(random(16));
        write("GET " + to.path + " HTTP/1.1\r\nHost: " + to.netloc + "\r\nUpgrade: websocket\r\nConnection: Upgrade\r\nSec-WebSocket-Key: " + key +
              "\r\nSec-WebSocket-Version: 13\r\n\r\n");
        size_t end;
        while ((end = buffer_.find("\r\n\r\n")) == std::string::npos)
            if (!read(until) || buffer_.size() > 65536) refused();
        std::array<unsigned char, EVP_MAX_MD_SIZE> digest;
        unsigned length = 0;
        const auto text = key + "258EAFA5-E914-47DA-95CA-C5AB0DC85B11";
        EVP_Digest(text.data(), text.size(), digest.data(), &length, EVP_sha1(), nullptr);
        const auto expected = base64_encode(std::string(digest.begin(), digest.begin() + length));
        std::string given;
        const auto lines = split(buffer_.substr(0, end), '\n');
        for (const auto& line : lines)
            if (const auto colon = line.find(':'); colon != std::string::npos && ascii_lower(line.substr(0, colon)) == "sec-websocket-accept") given = py_strip(line.substr(colon + 1));
        if (!starts_with(lines.front(), "HTTP/1.1 101") || given != expected) refused();
        buffer_.erase(0, end + 4);
    }

    void send(const std::string& message) override { frame(1, message); }

    std::optional<std::string> receive(double seconds) override {
        const auto until = std::chrono::steady_clock::now() + std::chrono::duration<double>(std::max(0.0, seconds));
        for (;;) {
            while (const auto kind = next()) {
                if (*kind == 8) throw DevtoolsError("the browser closed the connection");
                if (*kind == 1) return std::exchange(message_, {});
            }
            if (!read(until)) return std::nullopt;
        }
    }

private:
    [[noreturn]] static void refused() { throw DevtoolsError("no browser answers at the control endpoint"); }

    static std::string random(size_t bytes) {
        std::random_device entropy;
        std::string out;
        while (out.size() < bytes) out += static_cast<char>(entropy());
        return out;
    }

    void frame(int kind, const std::string& text) {
        std::string out(1, static_cast<char>(0x80 | kind));
        const auto size = text.size();
        const int wide = size < 126 ? 0 : size < 65536 ? 2 : 8;
        out += static_cast<char>(0x80 | (wide == 0 ? size : wide == 2 ? 126 : 127));
        for (int i = wide; i--;) out += static_cast<char>(size >> (8 * i) & 0xFF);
        const auto mask = random(4);
        out += mask;
        for (size_t i = 0; i < size; ++i) out += static_cast<char>(text[i] ^ mask[i % 4]);
        write(out);
    }

    // The kind of the next whole message or control frame; the text is in message_.
    std::optional<int> next() {
        for (;;) {
            const auto byte = [&](size_t at) { return static_cast<unsigned char>(buffer_[at]); };
            if (buffer_.size() < 2) return std::nullopt;
            const int kind = byte(0) & 0x0F;
            uint64_t size = byte(1) & 0x7F;
            const size_t wide = size == 126 ? 2 : size == 127 ? 8 : 0;
            if (buffer_.size() < 2 + wide) return std::nullopt;
            if (wide) size = 0;
            for (size_t i = 0; i < wide; ++i) size = size << 8 | byte(2 + i);
            if (byte(1) & 0x80 || size > most_ || message_.size() + size > most_) throw DevtoolsError("the browser sent a message that is too large or malformed");
            if (buffer_.size() < 2 + wide + size) return std::nullopt;
            const bool last = byte(0) & 0x80;
            const auto text = buffer_.substr(2 + wide, size);
            buffer_.erase(0, 2 + wide + size);
            if (kind == 9) frame(10, text);
            else if (kind == 8) return 8;
            else if (kind < 2) {
                message_ += text;
                if (last) return 1;
            }
        }
    }

    bool read(std::chrono::time_point<std::chrono::steady_clock, std::chrono::duration<double>> until) {
        for (;;) {
            std::array<char, 65536> block;
            const auto n = ::recv(socket_.get(), block.data(), block.size(), 0);
            if (n > 0) {
                buffer_.append(block.data(), static_cast<size_t>(n));
                return true;
            }
            if (n == 0 || (errno != EAGAIN && errno != EINTR && errno != ENOTCONN)) throw DevtoolsError("the browser closed the connection");
            const auto left = std::chrono::duration<double, std::milli>(until - std::chrono::steady_clock::now()).count();
            if (left <= 0 || (cancelled_ && cancelled_())) return false;
            pollfd ready{socket_.get(), POLLIN, 0};
            ::poll(&ready, 1, static_cast<int>(std::min(left, 100.0)) + 1);
        }
    }

    void write(const std::string& bytes) {
        const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        for (size_t off = 0; off < bytes.size();) {
            const auto n = ::send(socket_.get(), bytes.data() + off, bytes.size() - off, MSG_NOSIGNAL);
            if (n > 0) {
                off += static_cast<size_t>(n);
                continue;
            }
            if ((errno != EAGAIN && errno != EINTR) || std::chrono::steady_clock::now() > until) refused();
            pollfd ready{socket_.get(), POLLOUT, 0};
            ::poll(&ready, 1, 100);
        }
    }

    Descriptor socket_;
    size_t most_;
    std::function<bool()> cancelled_;
    std::string buffer_, message_;
};

}  // namespace

std::unique_ptr<DevtoolsWire> socket_wire(const std::string& url, double connect_seconds, size_t max_message_bytes, const std::function<bool()>& cancelled) {
    return std::make_unique<SocketWire>(url, connect_seconds, max_message_bytes, cancelled);
}

void Devtools::check() const {
    if (cancelled_ && cancelled_()) throw DevtoolsCancelled();
    if (Clock::now() >= deadline_) throw DevtoolsTimeout();
}

long Devtools::post(const std::string& method, Value params, const std::string& session) {
    auto message = Value::object();
    message.set("id", ++next_);
    message.set("method", method);
    message.set("params", std::move(params));
    if (!session.empty()) message.set("sessionId", session);
    asked_[next_] = method;
    wire_.send(json::dump(message));
    return next_;
}

std::optional<Value> Devtools::reply(long id) {
    const auto found = replies_.find(id);
    if (found == replies_.end()) return std::nullopt;
    const auto answer = std::move(found->second);
    replies_.erase(found);
    const auto method = asked_[id];
    asked_.erase(id);
    // The browser's own words can hold an address with a secret in it, so only the number is passed on.
    if (const auto* error = answer.find("error")) throw DevtoolsError("the browser refused " + method + " (" + std::to_string(error->integer("code")) + ")");
    const auto* result = answer.find("result");
    return result ? *result : Value::object();
}

Value Devtools::call(const std::string& method, Value params, const std::string& session) {
    const auto id = post(method, std::move(params), session);
    std::optional<Value> answer;
    until([&] { return (answer = reply(id)).has_value(); });
    return std::move(*answer);
}

void Devtools::until(const std::function<bool()>& done) {
    while (!done()) {
        check();
        pump(std::clamp(left(), 0.0, 0.25));
    }
}

void Devtools::pause(double seconds) {
    const auto end = Clock::now() + std::chrono::duration_cast<Clock::duration>(std::chrono::duration<double>(seconds));
    for (;;) {
        const auto wait = std::chrono::duration<double>(end - Clock::now()).count();
        if (wait <= 0) return;
        check();
        pump(std::min(wait, 0.25));
    }
}

void Devtools::handle(const Value& event) {
    if (!on_event) return;
    struct Turn {
        bool& on;
        explicit Turn(bool& flag) : on(flag) { on = true; }
        ~Turn() { on = false; }
    } turn(handling_);
    const auto* params = event.find("params");
    on_event(event.str("method"), params ? *params : Value::object(), event.str("sessionId"));
}

bool Devtools::pump(double seconds) {
    if (!handling_ && !events_.empty()) {
        const auto event = std::move(events_.front());
        events_.pop_front();
        handle(event);
        return true;
    }
    const auto text = wire_.receive(seconds);
    if (!text) return false;
    Value message;
    try { message = json::parse(*text); }
    catch (const std::exception&) { throw DevtoolsError("the browser sent something that is not JSON"); }
    if (message.has("id")) {
        const auto id = static_cast<long>(message.integer("id"));
        if (asked_.contains(id)) replies_[id] = std::move(message);
    } else if (handling_) {
        events_.push_back(std::move(message));
    } else {
        handle(message);
    }
    return true;
}

Value in_page(Devtools& browser, const std::string& session, const std::string& frame, const std::string& function, json::Array arguments, bool user_gesture) {
    auto world = Value::object();
    world.set("frameId", frame);
    world.set("worldName", "ghimera");
    auto ask = Value::object();
    ask.set("executionContextId", browser.call("Page.createIsolatedWorld", std::move(world), session).integer("executionContextId"));
    ask.set("functionDeclaration", function);
    auto given = Value::array();
    for (auto& argument : arguments) {
        auto one = Value::object();
        one.set("value", std::move(argument));
        given.push(std::move(one));
    }
    ask.set("arguments", std::move(given));
    ask.set("returnByValue", true);
    ask.set("awaitPromise", true);
    ask.set("userGesture", user_gesture);
    const auto answer = browser.call("Runtime.callFunctionOn", std::move(ask), session);
    const auto* result = answer.find("result");
    if (answer.has("exceptionDetails") || !result) throw DevtoolsError("a function of the collector failed in the page");
    const auto* value = result->find("value");
    return value ? *value : Value();
}

Value read_document(Devtools& browser, const std::string& session, const std::string& frame, long long most, bool doctype,
                    const std::string& element_id, bool wait_for_element) {
    return in_page(browser, session, frame, R"~((cap, doctype, id, wait) => {
        const ready = !id || document.getElementById(id) !== null;
        if (wait && !ready) return {url: document.URL, waiting: true};
        let text = document.documentElement ? document.documentElement.outerHTML : '';
        if (doctype && document.doctype) text = new XMLSerializer().serializeToString(document.doctype) + text;
        const bytes = new TextEncoder().encode(text);
        const kept = bytes.subarray(0, cap);
        let binary = '';
        for (let i = 0; i < kept.length; i += 4096) binary += String.fromCharCode(...kept.subarray(i, i + 4096));
        return {url: document.URL, content_type: document.contentType, text: btoa(binary), complete: bytes.length <= cap, ready};
    })~", {most, doctype, element_id, wait_for_element}, false);
}

}  // namespace ghn
