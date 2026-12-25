// The private HTTP listener: one owner's bearer token on every request, one request per connection,
// and limits on size, time and connections. On this machine only, unless a setting names a private address.
#pragma once
#include <atomic>
#include <functional>
#include <list>
#include <mutex>
#include <string>
#include <thread>

#include "strict.hpp"

namespace ghn {

struct ListenerConfig {
    std::string host = "127.0.0.1", credential_env;
    int port = 0;  // 0: any free one
    bool allow_private_address = false;
    long long max_request_bytes = 0, max_header_bytes = 0, max_connections = 0;
    double request_timeout_seconds = 0;
};

ListenerConfig read_listener(strict::Model& table);

struct ApiRequest {
    std::string method, target, body;
};
struct ApiReply {
    int status = 200;
    std::string body;  // JSON
};

class PrivateApi {
public:
    // `answer` runs on the connection's own thread and has `seconds` left. The token is read from the environment, once.
    using Answer = std::function<ApiReply(const ApiRequest&, double seconds)>;
    PrivateApi(ListenerConfig config, Answer answer);
    ~PrivateApi();
    PrivateApi(const PrivateApi&) = delete;
    PrivateApi& operator=(const PrivateApi&) = delete;
    int port() const { return port_; }

private:
    struct Connection {
        std::thread thread;
        std::atomic<bool> done{false};
    };
    void accept();
    void serve(int fd) const;
    ListenerConfig config_;
    Answer answer_;
    std::string credential_digest_;
    int listener_ = -1, port_ = 0;
    std::atomic<bool> stopping_{false};
    std::list<Connection> connections_;
    std::thread accepting_;
};

}  // namespace ghn
