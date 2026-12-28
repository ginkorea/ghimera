#include "private_api.hpp"

#include <arpa/inet.h>
#include <netdb.h>
#include <openssl/crypto.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <map>
#include <optional>
#include <stdexcept>

#include "api.hpp"
#include "rx.hpp"
#include "util.hpp"

namespace ghn {

namespace {

using Clock = std::chrono::steady_clock;

struct Dropped {};  // a connection that is closed without a word

struct Address {
    sockaddr_storage at{};
    socklen_t size = 0;
};

// Loopback always; private, link-free ranges only when the setting says so. Never "every address".
std::optional<Address> bindable(const std::string& host, int port, bool allow_private) {
    Address address;
    auto* v4 = reinterpret_cast<sockaddr_in*>(&address.at);
    auto* v6 = reinterpret_cast<sockaddr_in6*>(&address.at);
    if (inet_pton(AF_INET, host.c_str(), &v4->sin_addr) == 1) {
        const auto n = ntohl(v4->sin_addr.s_addr);
        const bool own = n >> 24 == 10 || n >> 20 == (172u << 4 | 1) || n >> 16 == (192u << 8 | 168) || n >> 22 == (100u << 2 | 1);
        if (n >> 24 != 127 && !(allow_private && own)) return std::nullopt;
        v4->sin_family = AF_INET;
        v4->sin_port = htons(static_cast<uint16_t>(port));
        address.size = sizeof *v4;
        return address;
    }
    if (inet_pton(AF_INET6, host.c_str(), &v6->sin6_addr) != 1) return std::nullopt;
    if (!IN6_IS_ADDR_LOOPBACK(&v6->sin6_addr) && !(allow_private && (v6->sin6_addr.s6_addr[0] & 0xFE) == 0xFC)) return std::nullopt;
    v6->sin6_family = AF_INET6;
    v6->sin6_port = htons(static_cast<uint16_t>(port));
    address.size = sizeof *v6;
    return address;
}

void ready(int fd, short events, Clock::time_point deadline, const std::atomic<bool>& stopping) {
    for (;;) {
        const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - Clock::now()).count();
        if (left <= 0 || stopping) throw Dropped{};
        pollfd source{fd, events, 0};
        const int result = ::poll(&source, 1, static_cast<int>(std::min<long long>(left, 100)));
        if (result > 0 && (source.revents & events)) return;
        if (result > 0 || (result < 0 && errno != EINTR)) throw Dropped{};
    }
}

}  // namespace

ListenerConfig read_listener(strict::Model& m) {
    using strict::refuse;
    ListenerConfig c;
    c.host = m.str("host", c.host);
    c.port = static_cast<int>(m.integer("port", 0, 0, 65535));
    c.allow_private_address = m.boolean("allow_private_address", false);
    c.credential_env = m.str("credential_environment_variable", "", true);
    c.max_request_bytes = m.integer("max_request_bytes", 1'000'000, 1, 1LL << 32);
    c.max_header_bytes = m.integer("max_header_bytes", 16384, 256, 1 << 20);
    c.request_timeout_seconds = m.flt("request_timeout_seconds", 30, 0, false, 3600);
    c.max_connections = m.integer("max_connections", 16, 1, 1024);
    static const Regex name(R"(\A[A-Za-z_][A-Za-z0-9_]*\z)");
    if (!name.search(c.credential_env)) refuse(m.where() + ".credential_environment_variable", "names the environment variable that holds the token, never the token");
    if (!bindable(c.host, 0, true)) refuse(m.where() + ".host", "is one loopback or private address, never every address or a public one");
    if (!bindable(c.host, 0, c.allow_private_address)) refuse(m.where() + ".host", "is off this machine, which needs allow_private_address = true");
    return c;
}

PrivateApi::PrivateApi(ListenerConfig config, Answer answer) : config_(std::move(config)), answer_(std::move(answer)) {
    const auto token = read_api_secret(config_.credential_env);
    if (!token || token->empty() || std::any_of(token->begin(), token->end(), [](unsigned char c) { return c < 33 || c > 126; }))
        throw std::runtime_error("no usable token in $" + config_.credential_env);
    credential_digest_ = sha256_hex("Bearer " + *token);
    const auto address = bindable(config_.host, config_.port, config_.allow_private_address);
    if (!address) throw std::runtime_error("the listener's host may not be used");
    listener_ = ::socket(address->at.ss_family, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
    const int on = 1;
    sockaddr_storage bound{};
    socklen_t size = sizeof bound;
    if (listener_ < 0 || ::setsockopt(listener_, SOL_SOCKET, SO_REUSEADDR, &on, sizeof on) != 0 ||
        ::bind(listener_, reinterpret_cast<const sockaddr*>(&address->at), address->size) != 0 || ::listen(listener_, 64) != 0 ||
        ::getsockname(listener_, reinterpret_cast<sockaddr*>(&bound), &size) != 0) {
        if (listener_ >= 0) ::close(listener_);
        throw std::runtime_error("cannot listen on " + config_.host + " port " + std::to_string(config_.port));
    }
    port_ = ntohs(bound.ss_family == AF_INET ? reinterpret_cast<sockaddr_in&>(bound).sin_port : reinterpret_cast<sockaddr_in6&>(bound).sin6_port);
    accepting_ = std::thread([this] { accept(); });
}

PrivateApi::~PrivateApi() {
    stopping_ = true;
    accepting_.join();
    for (auto& connection : connections_) connection.thread.join();
    ::close(listener_);
}

void PrivateApi::accept() {
    while (!stopping_) {
        pollfd source{listener_, POLLIN, 0};
        const bool waiting = ::poll(&source, 1, 100) > 0 && (source.revents & POLLIN);
        const int fd = waiting ? ::accept4(listener_, nullptr, nullptr, SOCK_CLOEXEC | SOCK_NONBLOCK) : -1;
        connections_.remove_if([](auto& connection) {
            if (!connection.done) return false;
            connection.thread.join();
            return true;
        });
        if (fd < 0) continue;
        if (static_cast<long long>(connections_.size()) >= config_.max_connections) {
            ::close(fd);
            continue;
        }
        auto& connection = connections_.emplace_back();
        connection.thread = std::thread([this, fd, &connection] {
            bool replied = false;
            try {
                serve(fd);
                replied = true;
            } catch (const Dropped&) {
            } catch (const std::exception&) {
            }
            // A peer that sees EOF may reconnect immediately. The listener joins us before reusing the slot.
            connection.done = true;
            if (replied) ::shutdown(fd, SHUT_WR);
            ::close(fd);
        });
    }
}

void PrivateApi::serve(int fd) const {
    const auto deadline = Clock::now() + std::chrono::duration_cast<Clock::duration>(std::chrono::duration<double>(config_.request_timeout_seconds));
    std::string wire;
    const auto read_more = [&](size_t most) {
        ready(fd, POLLIN, deadline, stopping_);
        char buffer[65536];
        const auto n = ::recv(fd, buffer, std::min(sizeof buffer, most), 0);
        if (n < 0 && (errno == EAGAIN || errno == EINTR)) return;
        if (n <= 0) throw Dropped{};
        wire.append(buffer, static_cast<size_t>(n));
    };
    const auto reply = [&](const ApiReply& r) {
        const auto out = "HTTP/1.1 " + std::to_string(r.status) + " Ghimera\r\nContent-Type: application/json\r\nContent-Length: " +
                         std::to_string(r.body.size()) + "\r\nConnection: close\r\n\r\n" + r.body;
        for (size_t sent = 0; sent < out.size();) {
            ready(fd, POLLOUT, deadline, stopping_);
            const auto n = ::send(fd, out.data() + sent, out.size() - sent, MSG_NOSIGNAL);
            if (n < 0 && (errno == EAGAIN || errno == EINTR)) continue;
            if (n <= 0) throw Dropped{};
            sent += static_cast<size_t>(n);
        }
    };
    const auto max_head = static_cast<size_t>(config_.max_header_bytes);
    size_t end;
    while ((end = wire.find("\r\n\r\n")) == std::string::npos) {
        if (wire.size() >= max_head) throw Dropped{};
        read_more(max_head - wire.size());
    }
    const auto head = wire.substr(0, end);
    if (std::any_of(head.begin(), head.end(), [](unsigned char c) { return c > 126; })) throw Dropped{};
    const auto lines = split(head, '\n');
    const auto first = split(py_strip(lines.front()), ' ');
    if (first.size() != 3 || first[2] != "HTTP/1.1") throw Dropped{};
    std::map<std::string, std::string> headers;
    for (size_t i = 1; i < lines.size(); ++i) {
        const auto colon = lines[i].find(':');
        if (colon == std::string::npos || !headers.emplace(ascii_lower(lines[i].substr(0, colon)), py_strip(lines[i].substr(colon + 1))).second) throw Dropped{};
    }
    const auto supplied = sha256_hex(headers["authorization"]);
    if (CRYPTO_memcmp(supplied.data(), credential_digest_.data(), credential_digest_.size()) != 0) return reply({401, R"({"error":"unauthorized"})"});
    if (headers.contains("transfer-encoding")) throw Dropped{};
    const auto length = headers.contains("content-length") ? headers["content-length"] : "0";
    if (length.empty() || length.size() > 18 || length.find_first_not_of("0123456789") != std::string::npos) throw Dropped{};
    const auto size = std::stoull(length);
    if (size > static_cast<unsigned long long>(config_.max_request_bytes)) {
        reply({413, R"({"error":"request_too_large"})"});
        ::shutdown(fd, SHUT_WR);
        for (int part = 0; part < 256; ++part) {  // closing on unread bytes would take the answer back
            wire.clear();
            read_more(65536);
        }
        return;
    }
    const auto offset = end + 4;
    while (wire.size() - offset < size) read_more(size - (wire.size() - offset));
    ApiRequest request{first[0], first[1], wire.substr(offset, size)};
    reply(answer_(request, std::max(0.0, std::chrono::duration<double>(deadline - Clock::now()).count())));
}

}  // namespace ghn
