// What the two browsers gave, and what a person's was about to contact, as rows of a run's log.
#pragma once
#include <string>

#include "json.hpp"

namespace ghn {

struct BrowserCapture;
class CaptureRefused;

class BrowserLog {
public:
    virtual ~BrowserLog() = default;
    void rendered(const std::string& url, const json::Value& render, double seconds);
    void render_refused(const std::string& url, const std::string& code, const std::string& detail, double seconds);
    void browser_move(const std::string& url, const json::Value& policy);
    virtual void seen_in_browser(const std::string& url, const BrowserCapture& seen, double seconds);
    virtual void browser_refused(const std::string& url, const CaptureRefused& why, double seconds);

protected:
    virtual void enter(json::Value row) = 0;
    virtual long long max_row_bytes() const = 0;
};

}  // namespace ghn
