// Reading through the browser a person keeps open, over its loopback DevTools socket: one tab that the
// settings name, on the pages they name. The collector opens addresses there, reads the page as it
// stands, follows a link its settings name, or takes a file as the tab receives it. It never logs in,
// never answers a human check and never closes the browser: such a page goes to the person or is
// recorded as a wall. The browser is theirs and is changed in nothing.
#pragma once
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>

#include "assistance.hpp"
#include "devtools.hpp"
#include "json.hpp"
#include "refusals.hpp"

namespace ghn {

// Asked before the tab may contact an address of its own page ([human_browser.navigation]).
class BrowserAdmission {
public:
    virtual ~BrowserAdmission() = default;
    // Checks scope, terms, robots and pace, enters the move in the run's log, and throws when it may not be.
    virtual void admit(const std::string& url, bool redirect, double seconds) = 0;
    virtual void yield() = 0;  // a person acts now: the place in the host's line is given back
};

class CaptureRefused : public GhimeraRefused {
public:
    CaptureRefused(std::string_view code, const std::string& detail, long long bytes, json::Array assistance, bool cancelled)
        : GhimeraRefused(code, detail), bytes_read(bytes), helped(std::move(assistance)), stopped(cancelled) {}
    long long bytes_read;
    json::Array helped;  // the requests for help and what came of them
    bool stopped;
};

struct BrowserCapture {
    std::string body, content_type;
    json::Value evidence;  // checked against the settings
    long long bytes_read = 0;
};

struct PageReady {
    std::string element_id;
    double timeout_seconds;
};

class AttendedBrowser {
public:
    using Connect = std::function<std::unique_ptr<DevtoolsWire>(const std::function<bool()>& cancelled)>;

    // `policy` is [human_browser] with adapter = "devtools". Without `connect` its control_endpoint is used.
    AttendedBrowser(const json::Value& policy, std::unique_ptr<Assistant> assistant, Connect connect = {},
                    const json::Value* page_ready = nullptr);

    const json::Value& policy() const { return policy_; }
    bool guarded() const { return policy_.has("navigation"); }
    bool through_tor() const { return policy_.str("declared_route") == "tor"; }
    bool cleared(const std::string& host) { std::lock_guard lock(help_); return assistant_ && assistant_->cleared(host); }

    BrowserCapture capture(const std::string& url, long long max_bytes, double seconds, const std::function<bool(const std::string&)>& scope,
                           BrowserAdmission* admission, const std::function<bool()>& cancelled = {});

private:
    json::Value policy_;
    std::unique_ptr<Assistant> assistant_;
    Connect connect_;
    std::map<std::string, PageReady> ready_;
    std::timed_mutex tab_;  // one page at a time
    std::mutex help_;
};

// [human_browser] with optional [[page_ready]] rules and [human_assistance] for assistance_reasons.
std::unique_ptr<AttendedBrowser> open_attended_browser(const std::string& path);

}  // namespace ghn
