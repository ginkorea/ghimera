// The two browsers without a browser: a tab that speaks the DevTools protocol from a few canned pages, the settings of a
// person's browser and of a sealed one, and someone who answers a request for help.
#pragma once
#include <unistd.h>

#include <algorithm>
#include <functional>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <vector>

#include "assistance.hpp"
#include "attended.hpp"
#include "devtools.hpp"
#include "record_json.hpp"
#include "url.hpp"
#include "util.hpp"
#include "worker.hpp"

namespace browser_fakes {

using namespace ghn;
using ai::fields;
using json::Value;

const std::string kFixtures = GHN_FIXTURES;
const std::string kSite = "https://site.test";

inline std::string refused(const std::function<void()>& act) {
    try { act(); }
    catch (const GhimeraRefused& e) { return e.code() + ": " + e.detail(); }
    catch (const std::exception& e) { return e.what(); }
    return "";
}
inline bool holds(const std::string& text, const std::string& part) { return text.find(part) != std::string::npos; }

// The value at "a.b.0.c".
inline Value* at(Value& root, const std::string& path) {
    auto* here = &root;
    for (const auto& step : split(path, '.')) here = here->is_array() ? &here->as_array().at(std::stoul(step)) : here->find(step);
    return here;
}

// ── a tab ──

struct WebPage {
    std::string body, type = "text/html";
    int status = 200;
    std::string location{}, disposition{};
};

// What Chromium does in one tab, as far as this collector asks for it.
class FakeTab {
public:
    std::map<std::string, WebPage> web;
    std::map<std::string, std::string> links;          // selector: where a click on it leads
    std::vector<std::string> contacted, commands;
    json::Array switches{"/usr/bin/chromium", "--proxy-server=socks5://127.0.0.1:9150", "--proxy-bypass-list=<-loopback>", "--host-resolver-rules=MAP * ~NOTFOUND, EXCLUDE 127.0.0.1"};
    std::string shown = "about:blank";
    bool from_cache = false;
    bool silent = false;  // never finishes loading

    struct Wire : DevtoolsWire {
        FakeTab& tab;
        explicit Wire(FakeTab& t) : tab(t) {}
        void send(const std::string& message) override { tab.command(json::parse(message)); }
        std::optional<std::string> receive(double seconds) override {
            if (tab.out_.empty()) {
                ::usleep(static_cast<useconds_t>(std::min(seconds, 0.005) * 1e6));
                return std::nullopt;
            }
            auto next = std::move(tab.out_.front());
            tab.out_.erase(tab.out_.begin());
            return next;
        }
    };
    AttendedBrowser::Connect connect() {
        return [this](const auto&) { return std::make_unique<Wire>(*this); };
    }
    bool said(const std::string& command) const { return std::find(commands.begin(), commands.end(), command) != commands.end(); }

private:
    void event(const std::string& method, Value params) { out_.push_back(json::dump(fields({{"method", method}, {"params", std::move(params)}, {"sessionId", "S"}}))); }
    void reply(int64_t id, Value result) { out_.push_back(json::dump(fields({{"id", id}, {"result", std::move(result)}, {"sessionId", "S"}}))); }

    void begin(const std::string& url, std::optional<int64_t> asked) {
        ++network_;
        asked_ = asked;
        before_.clear();
        step(url);
    }
    void step(const std::string& url) {
        url_ = url;
        if (!requests_) return contact();
        stop({});
    }
    void stop(Value more) {
        if (more.is_null()) {
            more = fields({});
            before_ = std::exchange(request_, "R." + std::to_string(++number_));
        }
        more.set("requestId", request_);
        more.set("request", fields({{"url", url_}, {"method", "GET"}, {"headers", fields({{"Cookie", "secret"}})}}));
        more.set("frameId", "F");
        more.set("resourceType", "Document");
        more.set("networkId", "N." + std::to_string(network_));
        if (redirected_) more.set("redirectedRequestId", before_);
        event("Fetch.requestPaused", std::move(more));
    }
    void contact() {
        contacted.push_back(url_);
        page_ = web.contains(url_) ? web[url_] : WebPage{"none", "text/html", 404, "", ""};
        if (!page_.location.empty()) {
            redirected_ = true;
            return step(page_.location);
        }
        redirected_ = false;
        if (!responses_) return commit();
        auto headers = json::Array{fields({{"name", "Content-Type"}, {"value", page_.type}})};
        if (!page_.disposition.empty()) headers.push_back(fields({{"name", "Content-Disposition"}, {"value", page_.disposition}}));
        if (!requests_) request_ = "R." + std::to_string(++number_);
        answering_ = true;
        stop(fields({{"responseStatusCode", page_.status}, {"responseHeaders", std::move(headers)}}));
    }
    void commit() {
        const auto loader = "L" + std::to_string(++loader_);
        shown = url_;
        event("Network.responseReceived", fields({{"requestId", "N." + std::to_string(network_)}, {"type", "Document"},
            {"response", fields({{"url", url_}, {"status", page_.status}, {"mimeType", page_.type}, {"fromDiskCache", from_cache}, {"headers", fields({{"Set-Cookie", "secret"}})}})}}));
        event("Page.frameNavigated", fields({{"frame", fields({{"id", "F"}, {"loaderId", loader}, {"url", url_}})}}));
        if (asked_) reply(*std::exchange(asked_, {}), fields({{"frameId", "F"}, {"loaderId", loader}}));
        if (!silent) event("Page.lifecycleEvent", fields({{"frameId", "F"}, {"loaderId", loader}, {"name", "DOMContentLoaded"}}));
    }

    void command(const Value& asked) {
        const auto id = asked.integer("id");
        const auto method = asked.str("method");
        const auto params = *asked.find("params");
        commands.push_back(method);
        if (method == "Target.getTargetInfo") reply(id, fields({{"targetInfo", fields({{"targetId", params.str("targetId")}, {"type", "page"}, {"url", shown}})}}));
        else if (method == "Browser.getVersion") reply(id, fields({{"product", "Chrome/158.0"}}));
        else if (method == "Target.attachToTarget") reply(id, fields({{"sessionId", "S"}}));
        else if (method == "Page.getFrameTree") reply(id, fields({{"frameTree", fields({{"frame", fields({{"id", "F"}, {"url", shown}})}})}}));
        else if (method == "Browser.getBrowserCommandLine") reply(id, fields({{"arguments", switches}}));
        else if (method == "Page.createIsolatedWorld") reply(id, fields({{"executionContextId", 1}}));
        else if (method == "Fetch.enable") {
            requests_ = responses_ = false;
            for (const auto& one : params.find("patterns")->as_array()) (one.str("requestStage") == "Request" ? requests_ : responses_) = true;
            reply(id, fields({}));
        } else if (method == "Fetch.disable") {
            requests_ = responses_ = false;
            reply(id, fields({}));
        } else if (method == "Page.navigate") begin(params.str("url"), id);
        else if (method == "Fetch.continueRequest") {
            reply(id, fields({}));
            std::exchange(answering_, false) ? commit() : contact();
        } else if (method == "Fetch.fulfillRequest") {
            reply(id, fields({}));
            answering_ = false;
            commit();
        } else if (method == "Fetch.failRequest") {
            reply(id, fields({}));
            redirected_ = answering_ = false;
            if (asked_) reply(*std::exchange(asked_, {}), fields({{"frameId", "F"}, {"errorText", "net::ERR_ABORTED"}}));
        } else if (method == "Fetch.takeResponseBodyAsStream") {
            read_ = 0;
            reply(id, fields({{"stream", "1"}}));
        } else if (method == "IO.read") {
            const auto part = page_.body.substr(read_, static_cast<size_t>(params.integer("size")));
            read_ += part.size();
            reply(id, fields({{"data", base64_encode(part)}, {"base64Encoded", true}, {"eof", read_ >= page_.body.size()}}));
        } else if (method == "Runtime.callFunctionOn") evaluate(id, params);
        else reply(id, fields({}));
    }
    void evaluate(int64_t id, const Value& params) {
        const auto function = params.str("functionDeclaration");
        const auto& given = params.find("arguments")->as_array().front();
        if (holds(function, "querySelectorAll")) {
            const auto link = links.find(given.str("value"));
            reply(id, fields({{"result", fields({{"value", link == links.end() ? 0 : 1}})}}));
            if (link != links.end()) begin(link->second, {});
            return;
        }
        const auto most = static_cast<size_t>(given.integer("value"));
        const auto& text = page_.body;
        reply(id, fields({{"result", fields({{"value", fields({{"url", shown}, {"content_type", page_.type}, {"text", base64_encode(text.substr(0, most))}, {"complete", text.size() <= most}})}})}}));
    }

    std::vector<std::string> out_;
    std::string url_, request_, before_;
    WebPage page_;
    std::optional<int64_t> asked_;
    bool requests_ = false, responses_ = false, redirected_ = false, answering_ = false;
    int number_ = 0, network_ = 0, loader_ = 0;
    size_t read_ = 0;
};

inline Value guard() {
    return fields({{"schema", "ghimera.browser-navigation/1"}, {"adapter_revision", "ghimera-chromium-navigation-guard/1"},
        {"interception_owner", "exclusive_main_frame_during_operation"}, {"max_redirects", 2}, {"admission_timeout_seconds", 5}, {"cleanup_timeout_seconds", 1}});
}
inline Value origin(const std::string& url, json::Array paths) { return fields({{"origin", url}, {"path_prefixes", std::move(paths)}, {"allow_http", false}}); }

inline Value person(bool checked = true) {
    auto out = fields({{"schema", "ghimera.human-browser/1"}, {"adapter", "devtools"}, {"adapter_revision", "ghimera-human-chromium/1"}, {"driver_version", "ghimera-devtools/1"},
        {"session_id", "desk"}, {"control_endpoint", "ws://127.0.0.1:9222/devtools/browser/B-1"}, {"target_id", "TAB1"}, {"lifecycle", "caller_managed"},
        {"network_boundary", "operator_managed_browser"}, {"declared_route", "direct"}, {"origins", json::Array{origin(kSite, {"/"})}},
        {"assistance_reasons", json::Array{}}, {"max_assistance_attempts", 0}, {"timeout_seconds", 20}, {"assistance_timeout_seconds", 5}, {"cleanup_timeout_seconds", 1},
        {"max_dom_bytes", 2000}});
    if (checked) out.set("navigation", guard());
    return out;
}
inline Value asks(Value policy, int attempts = 1, double seconds = 5) {
    policy.set("assistance_reasons", json::Array{"login_wall", "challenge_not_solved"});
    policy.set("max_assistance_attempts", attempts);
    policy.set("assistance_timeout_seconds", seconds);
    return policy;
}

struct Moves : BrowserAdmission {
    std::vector<std::string> urls;
    std::set<std::string> closed;
    int yielded = 0;
    void admit(const std::string& url, bool, double) override {
        if (closed.contains(url)) throw GhimeraRefused("robots_disallowed", "a closed page");
        urls.push_back(url);
    }
    void yield() override { ++yielded; }
};

// Answers with what `act` returns at each look.
struct Helper : Assistant {
    std::function<std::optional<std::string>(int)> act;
    std::vector<Value> requests;
    int looks = 0;
    explicit Helper(std::function<std::optional<std::string>(int)> how) : act(std::move(how)) {}
    void ask(const Value& request) override {
        requests.push_back(request);
        looks = 0;
    }
    std::optional<std::string> answer() override { return act(++looks); }
};

const auto anywhere = [](const std::string&) { return true; };
const std::string kLogin = "<form>Sign in to continue <input type='password'></form>";
const std::string kPdf = "%PDF-1.7 the report";

inline BrowserCapture look(FakeTab& tab, const Value& policy, const std::string& url, Moves& moves, std::unique_ptr<Assistant> helper = nullptr, long long most = 1 << 20, double seconds = 5) {
    AttendedBrowser browser(policy, std::move(helper), tab.connect());
    return browser.capture(url, most, seconds, anywhere, &moves);
}

inline std::string article(const std::string& title, const std::string& text) {
    return "<html><head><title>" + title + "</title></head><body><h1>" + title + "</h1><article><p>" + text + "</p></article></body></html>";
}

inline Value sealed(const std::string& dir) {
    return fields({{"schema", "chimera.browser/1"}, {"engine", "devtools"}, {"executable", kFixtures + "/fake_sandbox.py"}, {"executable_sha256", sha256_hex(read_file(kFixtures + "/fake_sandbox.py"))},
        {"isolator", kFixtures + "/fake_sandbox.py"}, {"work_directory", dir}, {"sandbox_work_directory", "/run/ghimera"}, {"max_workers", 2}, {"timeout_seconds", 10},
        {"cleanup_timeout_seconds", 2}, {"max_input_bytes", 10000}, {"max_rendered_bytes", 10000}, {"max_protocol_bytes", 200000}, {"max_diagnostic_bytes", 1000},
        {"max_resources", 4}, {"resource_types", json::Array{"script", "fetch"}}, {"resource_content_types", json::Array{"text/javascript", "application/json"}},
        {"settle_seconds", 0}, {"viewport_width", 1280}, {"viewport_height", 800}});
}

}  // namespace browser_fakes
