#include "tor.hpp"

#include <arpa/inet.h>
#include <openssl/evp.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <chrono>

#include "fetch.hpp"
#include "url.hpp"
#include "util.hpp"

namespace ghn {

bool is_onion_v3(const std::string& host) {
    const auto parts = split(ascii_lower(host), '.');
    if (parts.size() < 2 || parts.back() != "onion" || parts[parts.size() - 2].size() != 56) return false;
    std::string bytes;
    unsigned bits = 0, held = 0;
    for (const char c : parts[parts.size() - 2]) {
        const auto value = std::string_view("abcdefghijklmnopqrstuvwxyz234567").find(c);
        if (value == std::string_view::npos) return false;
        bits = (bits << 5 | static_cast<unsigned>(value)) & 0xFFFF;
        if ((held += 5) >= 8) bytes += static_cast<char>(bits >> (held -= 8) & 0xFF);
    }
    if (bytes.size() != 35 || bytes[34] != 3) return false;
    const auto checked = ".onion checksum" + bytes.substr(0, 32) + bytes[34];
    unsigned char digest[EVP_MAX_MD_SIZE];
    unsigned length = 0;
    return EVP_Digest(checked.data(), checked.size(), digest, &length, EVP_sha3_256(), nullptr) == 1 &&
           bytes[32] == static_cast<char>(digest[0]) && bytes[33] == static_cast<char>(digest[1]);
}

namespace {

class Socks {
public:
    Socks(const std::string& proxy, double seconds)
        : end_(Clock::now() + std::chrono::duration_cast<Clock::duration>(std::chrono::duration<double>(seconds))) {
        const auto at = url_split(proxy);
        sockaddr_storage address{};
        socklen_t size = 0;
        auto* v4 = reinterpret_cast<sockaddr_in*>(&address);
        auto* v6 = reinterpret_cast<sockaddr_in6*>(&address);
        if (inet_pton(AF_INET, at.hostname().c_str(), &v4->sin_addr) == 1) {
            v4->sin_family = AF_INET;
            v4->sin_port = htons(static_cast<uint16_t>(at.port()));
            size = sizeof *v4;
        } else if (inet_pton(AF_INET6, at.hostname().c_str(), &v6->sin6_addr) == 1) {
            v6->sin6_family = AF_INET6;
            v6->sin6_port = htons(static_cast<uint16_t>(at.port()));
            size = sizeof *v6;
        } else throw FetchError("tor: the proxy is named by its own address, like 127.0.0.1");
        socket_ = ::socket(address.ss_family, SOCK_STREAM | SOCK_CLOEXEC, 0);
        if (socket_ < 0 || ::connect(socket_, reinterpret_cast<sockaddr*>(&address), size) != 0) {
            if (socket_ >= 0) ::close(socket_);
            throw FetchError("tor: nothing answers at " + proxy);
        }
    }
    ~Socks() { ::close(socket_); }
    Socks(const Socks&) = delete;
    Socks& operator=(const Socks&) = delete;

    void send(const std::string& bytes) {
        for (size_t done = 0; done < bytes.size();) {
            const auto n = ::send(socket_, bytes.data() + done, bytes.size() - done, MSG_NOSIGNAL);
            if (n <= 0) throw FetchError("tor: the proxy closed the connection");
            done += static_cast<size_t>(n);
        }
    }
    std::string take(size_t count) {
        std::string out(count, '\0');
        for (size_t done = 0; done < count;) {
            const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(end_ - Clock::now()).count();
            pollfd ready{socket_, POLLIN, 0};
            if (left <= 0 || ::poll(&ready, 1, static_cast<int>(left)) <= 0) throw FetchError("tor: no answer in time");
            const auto n = ::recv(socket_, out.data() + done, count - done, 0);
            if (n <= 0) throw FetchError("tor: the proxy closed the connection");
            done += static_cast<size_t>(n);
        }
        return out;
    }

private:
    using Clock = std::chrono::steady_clock;
    int socket_ = -1;
    Clock::time_point end_;
};

std::string counted(const std::string& text) { return static_cast<char>(text.size()) + text; }

}  // namespace

std::string tor_resolve(const std::string& proxy, const std::string& user, const std::string& password,
                        const std::string& host, double seconds) {
    if (host.empty() || host.size() > 255) throw FetchError("guard: " + host + " is not a host name");
    Socks socks(proxy, seconds);
    socks.send(std::string("\x05\x01\x02", 3));  // a name and password, or Tor would share circuits
    if (socks.take(2) != std::string("\x05\x02", 2)) throw FetchError("tor: the proxy does not separate circuits");
    socks.send("\x01" + counted(user) + counted(password));
    if (socks.take(2) != std::string("\x01\x00", 2)) throw FetchError("tor: the proxy refused the circuit's name");
    socks.send(std::string("\x05\xF0\x00\x03", 4) + counted(host) + std::string(2, '\0'));  // Tor's RESOLVE
    const auto head = socks.take(4);
    if (head[0] != 5 || head[1] != 0) throw FetchError("tor: " + host + " could not be looked up");
    char text[INET6_ADDRSTRLEN];
    if (head[3] == 1) return inet_ntop(AF_INET, socks.take(4).data(), text, sizeof text);
    if (head[3] == 4) return inet_ntop(AF_INET6, socks.take(16).data(), text, sizeof text);
    throw FetchError("tor: the proxy answered with something other than an address");
}

}  // namespace ghn
