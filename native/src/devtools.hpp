// Chromium's DevTools protocol: JSON commands and events, over the pipe of a browser this program
// started or a loopback WebSocket of one that a person keeps open. One thread speaks at a time.
#pragma once
#include <sys/types.h>

#include <chrono>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>

#include "json.hpp"

namespace ghn {

class DevtoolsError : public std::runtime_error {
public:
    using std::runtime_error::runtime_error;
};
class DevtoolsTimeout : public DevtoolsError {
public:
    DevtoolsTimeout() : DevtoolsError("the browser did not finish in time") {}
};
class DevtoolsCancelled : public DevtoolsError {
public:
    DevtoolsCancelled() : DevtoolsError("the browser work was cancelled") {}
};

class DevtoolsWire {
public:
    virtual ~DevtoolsWire() = default;
    virtual void send(const std::string& message) = 0;
    // One whole message, or nothing when none came in time. Throws DevtoolsError once the browser is gone.
    virtual std::optional<std::string> receive(double seconds) = 0;
};

// What a browser started by this program may send and receive in all, and how much it may write to its log.
struct WireBounds {
    size_t total = 0, log = 0;
};
class PipeWire : public DevtoolsWire {
public:
    // Takes both descriptors; `log` is the browser's standard error.
    PipeWire(int socket, int log, WireBounds bounds);
    ~PipeWire() override;
    PipeWire(const PipeWire&) = delete;
    PipeWire& operator=(const PipeWire&) = delete;
    void send(const std::string& message) override;
    std::optional<std::string> receive(double seconds) override;
    // Waits until every process that held the pipe is gone.
    bool drained(double seconds);

private:
    void spend(size_t bytes);
    void read_log();
    int socket_, log_;
    WireBounds bounds_;
    size_t used_ = 0, logged_ = 0;
    std::string buffer_;
};
std::unique_ptr<DevtoolsWire> socket_wire(const std::string& url, double connect_seconds, size_t max_message_bytes,
                                          const std::function<bool()>& cancelled);

class Devtools {
public:
    using Clock = std::chrono::steady_clock;

    Devtools(DevtoolsWire& wire, double seconds, std::function<bool()> cancelled = {})
        : wire_(wire), cancelled_(std::move(cancelled)) { allow(seconds); }

    // Called for each event, never while another event is being handled.
    std::function<void(const std::string& method, const json::Value& params, const std::string& session)> on_event;

    long post(const std::string& method, json::Value params = json::Value::object(), const std::string& session = "");
    std::optional<json::Value> reply(long id);  // once; throws DevtoolsError when the browser refused it
    json::Value call(const std::string& method, json::Value params = json::Value::object(), const std::string& session = "");

    void until(const std::function<bool()>& done);  // handles events; DevtoolsTimeout, DevtoolsCancelled
    bool pump(double seconds);                      // one message; false when none came
    void pause(double seconds);                     // handles events for so long

    void allow(double seconds) { deadline_ = Clock::now() + std::chrono::duration_cast<Clock::duration>(std::chrono::duration<double>(seconds)); }
    void extend(Clock::duration time) { deadline_ += time; }  // for waits that are not the browser's
    void tidy(double seconds) { cancelled_ = {}; allow(seconds); }  // the last commands of a cancelled operation too
    double left() const { return std::chrono::duration<double>(deadline_ - Clock::now()).count(); }
    void check() const;

private:
    void handle(const json::Value& event);
    DevtoolsWire& wire_;
    std::function<bool()> cancelled_;
    Clock::time_point deadline_;
    long next_ = 0;
    bool handling_ = false;
    std::map<long, std::string> asked_;
    std::map<long, json::Value> replies_;
    std::deque<json::Value> events_;
};

// Runs a function of our own in a world apart from the page's scripts, and returns what it returns.
json::Value in_page(Devtools& browser, const std::string& session, const std::string& frame, const std::string& function,
                    json::Array arguments = {}, bool user_gesture = true);

// Return only readiness and URL while waiting. Otherwise capture readiness and the bounded
// document together so a change between a poll and extraction cannot satisfy the rule.
json::Value read_document(Devtools& browser, const std::string& session, const std::string& frame, long long most, bool doctype,
                          const std::string& element_id = {}, bool wait_for_element = false);

}  // namespace ghn
