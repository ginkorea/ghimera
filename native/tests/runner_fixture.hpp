#pragma once
#include <algorithm>
#include <map>
#include <set>
#include "fetch.hpp"
#include "pace.hpp"
#include "policy.hpp"
#include "runner.hpp"
#include "state.hpp"
#include "util.hpp"

std::string temp_dir();
namespace runner_fixture {
using namespace ghn;
inline const std::string kFix = GHN_FIXTURES;
struct FakeTransport : Transport {
    std::map<std::string, Response> pages;
    std::vector<std::string> calls;
    std::vector<FetchRequest> requests;
    std::set<std::string> revalidate;
    Response get(const FetchRequest& req) override {
        calls.push_back(req.url);
        requests.push_back(req);
        Response r;
        r.url = req.url;
        r.final_url = req.url;
        auto it = pages.find(req.url);
        if (it == pages.end()) {
            r.status = 404;
            r.headers["content-type"] = "text/html";
            return r;
        }
        r = it->second;
        if (r.status == 200 && revalidate.count(req.url) &&
            std::find(req.headers.begin(), req.headers.end(),
                      std::pair<std::string, std::string>{"If-None-Match", r.header("etag")}) != req.headers.end()) {
            r.status = 304;
            r.body.clear();
        }
        r.url = req.url;
        if (r.final_url.empty()) r.final_url = req.url;
        return r;
    }
    std::string impersonation(const std::string& profile) const override { return profile; }
    void page(const std::string& url, const std::string& body, const std::string& type = "text/html; charset=utf-8",
              int status = 200) {
        Response r;
        r.status = status;
        r.headers["content-type"] = type;
        r.body = body;
        pages[url] = r;
    }
    int count(const std::string& url) const { return static_cast<int>(std::count(calls.begin(), calls.end(), url)); }
};

struct Harness {
    std::string dir = temp_dir();
    double clock = 1796808000.0;  // 2026-12-09T09:20:00Z
    State state{dir + "/state", true};
    Pacer pacer{state, 4, [this] { return clock; }, [this](double s) { clock += s; }, 11, 1e9};
    Decisions decisions;
    FakeTransport net;
    std::shared_ptr<RobotsCache> robots = std::make_shared<RobotsCache>();
    Harness() { decisions.load_file(kFix + "/decisions.toml"); }
    RunResult run(const Spec& spec, bool retain_origin = false) {
        RunnerOptions o;
        o.egress = "test-node";
        o.robots = robots;
        o.retain_origin_evidence = retain_origin;
        Runner r(net, state, pacer, decisions, o);
        return r.run(spec, utc_stamp(clock));
    }
};

}  // namespace runner_fixture
