// The browser work against an installed Chromium, with a site on this machine and nothing else: skipped,
// with a note, where Chromium or bubblewrap is not installed. Each test starts a browser of its own with
// a profile of its own and stops that one; a browser that is already running is never looked at.
#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <signal.h>
#include <spawn.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

#include <atomic>
#include <filesystem>
#include <map>
#include <mutex>
#include <thread>

#include "attended.hpp"
#include "browser_records.hpp"
#include "devtools.hpp"
#include "dynamic.hpp"
#include "state.hpp"
#include "record_json.hpp"
#include "record_shapes.hpp"
#include "sealed_browser.hpp"
#include "testing.hpp"
#include "util.hpp"

using namespace ghn;
using ai::fields;
using json::Value;

std::string temp_dir();
extern char** environ;

namespace {

std::string chromium() {
    for (const char* path : {"/usr/lib64/chromium-browser/chromium-browser", "/usr/lib/chromium-browser/chromium-browser", "/usr/lib/chromium/chromium", "/opt/google/chrome/chrome"})
        if (std::filesystem::is_regular_file(path)) return path;
    return "";
}

bool installed(bool sealed) {
    if (!chromium().empty() && (!sealed || path_exists("/usr/bin/bwrap"))) return true;
    std::cerr << "  skipped: Chromium" << (sealed ? " or bubblewrap" : "") << " is not installed\n";
    return false;
}

struct Answer {
    std::string body, headers = "Content-Type: text/html; charset=utf-8\r\n";
    int status = 200;
};

// A web server on a loopback port.
class FixtureSite {
public:
    std::map<std::string, Answer> pages;
    FixtureSite() {
        listener_ = ::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
        sockaddr_in at{};
        at.sin_family = AF_INET;
        at.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        socklen_t size = sizeof at;
        ::bind(listener_, reinterpret_cast<sockaddr*>(&at), sizeof at);
        ::listen(listener_, 32);
        ::getsockname(listener_, reinterpret_cast<sockaddr*>(&at), &size);
        origin = "http://127.0.0.1:" + std::to_string(ntohs(at.sin_port));
        serving_ = std::thread([this] { while (!over_) serve(); });
    }
    ~FixtureSite() {
        over_ = true;
        serving_.join();
        ::close(listener_);
    }
    int asked(const std::string& path) {
        std::lock_guard lock(mu_);
        return asked_[path];
    }
    void put(const std::string& path, Answer answer) {
        std::lock_guard lock(mu_);
        pages[path] = std::move(answer);
    }
    std::string origin;

private:
    void serve() {
        pollfd ready{listener_, POLLIN, 0};
        if (::poll(&ready, 1, 50) <= 0) return;
        const int client = ::accept4(listener_, nullptr, nullptr, SOCK_CLOEXEC);
        timeval most{0, 500000};
        ::setsockopt(client, SOL_SOCKET, SO_RCVTIMEO, &most, sizeof most);
        std::string request;
        char block[4096];
        for (ssize_t n; request.find("\r\n\r\n") == std::string::npos && (n = ::recv(client, block, sizeof block, 0)) > 0;) request.append(block, static_cast<size_t>(n));
        const auto line = split(request.substr(0, request.find("\r\n")), ' ');
        if (line.size() > 1) {
            Answer answer{"none", "Content-Type: text/plain\r\n", 404};
            {
                std::lock_guard lock(mu_);
                ++asked_[line[1]];
                if (const auto found = pages.find(line[1]); found != pages.end()) answer = found->second;
            }
            const auto out = "HTTP/1.1 " + std::to_string(answer.status) + " X\r\n" + answer.headers + "Content-Length: " + std::to_string(answer.body.size()) + "\r\nConnection: close\r\n\r\n" + answer.body;
            for (size_t off = 0; off < out.size();) {
                const auto n = ::send(client, out.data() + off, out.size() - off, MSG_NOSIGNAL);
                if (n <= 0) break;
                off += static_cast<size_t>(n);
            }
        }
        ::close(client);
    }
    int listener_;
    std::atomic<bool> over_ = false;
    std::mutex mu_;
    std::map<std::string, int> asked_;
    std::thread serving_;
};

// The browser "a person keeps open": started here, with its own empty profile.
class OpenBrowser {
public:
    OpenBrowser() {
        try { start(); }
        catch (...) {
            stop();
            throw;
        }
    }
    ~OpenBrowser() { stop(); }
    bool tab_open() {
        Devtools browser(*wire_, 10);
        return browser.call("Target.getTargetInfo", fields({{"targetId", target}})).find("targetInfo")->str("targetId") == target;
    }
    std::string endpoint, target;

private:
    void start() {
        const auto profile = dir_ + "/profile";
        std::vector<std::string> command{chromium(), "--headless", "--remote-debugging-port=0", "--user-data-dir=" + profile, "--no-first-run",
                                         "--disable-background-networking", "--log-level=3", "about:blank"};
        std::vector<char*> arguments;
        for (auto& one : command) arguments.push_back(one.data());
        arguments.push_back(nullptr);
        posix_spawnattr_t alone;
        posix_spawnattr_init(&alone);
        posix_spawnattr_setflags(&alone, POSIX_SPAWN_SETSID);
        posix_spawn_file_actions_t quiet;
        posix_spawn_file_actions_init(&quiet);
        for (int fd : {0, 1, 2}) posix_spawn_file_actions_addopen(&quiet, fd, "/dev/null", O_RDWR, 0);
        ::posix_spawn(&pid_, arguments[0], &quiet, &alone, arguments.data(), environ);
        posix_spawnattr_destroy(&alone);
        posix_spawn_file_actions_destroy(&quiet);
        for (int i = 0; i < 200 && endpoint.empty(); ++i) {
            ::usleep(50000);
            if (!path_exists(profile + "/DevToolsActivePort")) continue;
            const auto lines = split(read_file(profile + "/DevToolsActivePort"), '\n');
            if (lines.size() > 1 && !lines[1].empty()) endpoint = "ws://127.0.0.1:" + lines[0] + lines[1];
        }
        wire_ = socket_wire(endpoint, 5, 1 << 26, {});
        Devtools browser(*wire_, 10);
        target = browser.call("Target.createTarget", fields({{"url", "about:blank"}})).str("targetId");
    }
    void stop() {
        wire_.reset();
        if (pid_ > 0) {
            ::kill(-pid_, SIGKILL);
            int status = 0;
            ::waitpid(pid_, &status, 0);
        }
        std::error_code error;
        for (int i = 0; i < 20 && std::filesystem::remove_all(dir_, error) == static_cast<uintmax_t>(-1); ++i) ::usleep(50000);
    }
    std::string dir_ = temp_dir();
    pid_t pid_ = -1;
    std::unique_ptr<DevtoolsWire> wire_;
};

Value person(const OpenBrowser& browser, const FixtureSite& site) {
    return fields({{"schema", "ghimera.human-browser/1"}, {"adapter", "devtools"}, {"adapter_revision", "ghimera-human-chromium/1"}, {"driver_version", "ghimera-devtools/1"},
        {"session_id", "desk"}, {"control_endpoint", browser.endpoint}, {"target_id", browser.target}, {"lifecycle", "caller_managed"},
        {"network_boundary", "operator_managed_browser"}, {"declared_route", "direct"},
        {"origins", json::Array{fields({{"origin", site.origin}, {"path_prefixes", json::Array{"/"}}, {"allow_http", true}})}},
        {"assistance_reasons", json::Array{}}, {"max_assistance_attempts", 0}, {"timeout_seconds", 20}, {"assistance_timeout_seconds", 10}, {"cleanup_timeout_seconds", 3},
        {"max_dom_bytes", 1000000}});
}

Value guard() {
    return fields({{"schema", "ghimera.browser-navigation/1"}, {"adapter_revision", "ghimera-chromium-navigation-guard/1"},
        {"interception_owner", "exclusive_main_frame_during_operation"}, {"max_redirects", 3}, {"admission_timeout_seconds", 5}, {"cleanup_timeout_seconds", 3}});
}

struct Moves : BrowserAdmission {
    std::vector<std::string> urls;
    std::string refused;
    int yielded = 0;
    void admit(const std::string& url, bool, double) override {
        if (!refused.empty() && url.find(refused) != std::string::npos) throw GhimeraRefused("robots_disallowed", "not here");
        urls.push_back(url);
    }
    void yield() override { ++yielded; }
};

const auto anywhere = [](const std::string&) { return true; };

std::string refusal(AttendedBrowser& browser, const std::string& url, BrowserAdmission* moves = nullptr) {
    try { browser.capture(url, 1 << 26, 20, anywhere, moves); }
    catch (const CaptureRefused& e) { return e.code() + ": " + e.detail(); }
    return "";
}

}  // namespace

bool sealed_available() { return installed(true); }

Value sealed_policy(const std::string& dir) {
    File file(std::fopen(chromium().c_str(), "rb"), std::fclose);
    if (!file) throw std::runtime_error("cannot read synthetic browser executable");
    const auto digest = sha256_file(file.get(), std::filesystem::file_size(chromium()));
    Value policy = fields({{"schema", "chimera.browser/1"}, {"engine", "devtools"}, {"executable", chromium()}, {"executable_sha256", digest},
        {"isolator", "/usr/bin/bwrap"}, {"work_directory", dir + "/work"}, {"sandbox_work_directory", "/run/ghimera"}, {"max_workers", 1}, {"timeout_seconds", 30},
        {"cleanup_timeout_seconds", 5}, {"max_input_bytes", 1000000}, {"max_rendered_bytes", 1000000}, {"max_protocol_bytes", 8000000}, {"max_diagnostic_bytes", 32000},
        {"max_resources", 20}, {"resource_types", json::Array{"script", "stylesheet", "fetch", "xhr"}},
        {"resource_content_types", json::Array{"text/javascript", "application/json", "text/css"}}, {"ready_selector", "#ready"}, {"settle_seconds", 0.3},
        {"viewport_width", 1280}, {"viewport_height", 800}});
    return policy;
}

TEST(chromium_initial_application_snapshot_sees_just_the_first_two_slots) {
    if (!installed(true)) return;
    auto policy = sealed_policy(temp_dir());
    policy.set("ready_selector", "#stream a[href]");
    SealedBrowser browser(policy);
    Response page;
    page.url = page.final_url = "https://example.org/start";
    page.status = 200;
    page.headers["content-type"] = "text/html; charset=utf-8";
    page.body = read_file(std::string(GHN_FIXTURES) + "/application.html");
    const auto scope = [](const auto& url) { return starts_with(url, "https://example.org/"); };
    const auto refused = [](const auto&, long long) -> std::optional<Response> { CHECK(false); return {}; };
    const auto made = browser.render(page, scope, refused, 3, 30);
    const auto html = record::unpack(made.str("html"));
    CHECK(html.find("Bureau port notice 1</a>") != std::string::npos);
    CHECK(html.find("Bureau port notice 2</a>") != std::string::npos);
    CHECK(html.find("Bureau port notice 3</a>") == std::string::npos);
}

TEST(chromium_runs_a_pages_scripts_with_no_network_of_its_own) {
    if (!installed(true)) return;
    const auto dir = temp_dir();
    auto policy = sealed_policy(dir);
    SealedBrowser browser(policy);
    Response page;
    page.url = page.final_url = "https://site.test/a";
    page.status = 200;
    page.headers["content-type"] = "text/html; charset=utf-8";
    page.body = "<!DOCTYPE html><html><head><meta charset=utf-8><script src=/moved.js></script></head><body><p id=text>shell</p><img src=/p.png>"
                "<iframe src=https://other.test/frame></iframe></body></html>";
    std::vector<std::string> asked;
    const auto fetch = [&](const std::string& url, long long) -> std::optional<Response> {
        asked.push_back(url);
        Response r;
        r.url = r.final_url = url;
        r.status = 200;
        const std::map<std::string, std::pair<std::string, std::string>> files{
            {"https://site.test/app.js", {"text/javascript", "fetch('/data.json').then(r=>r.json()).then(d=>{document.getElementById('text').textContent=d.text+' '+innerWidth;"
                                                               "document.body.insertAdjacentHTML('beforeend','<i id=ready></i>');});"
                                                               "try{new WebSocket('wss://site.test/live')}catch(e){}; window.open('https://site.test/popup');"
                                                               "fetch('https://elsewhere.test/track').catch(()=>{}); fetch('/post',{method:'POST',body:'x'}).catch(()=>{});"}},
            {"https://site.test/data.json", {"application/json", "{\"text\":\"読めた\"}"}}};
        if (url == "https://site.test/moved.js") {
            r.status = 302;
            r.headers["location"] = "/app.js";
            r.headers["content-type"] = "text/html";
            return r;
        }
        const auto found = files.find(url);
        if (found == files.end()) return std::nullopt;
        r.headers["content-type"] = found->second.first;
        r.body = found->second.second;
        return r;
    };
    const auto scope = [](const std::string& url) { return starts_with(url, "https://site.test/"); };
    const auto made = browser.render(page, scope, fetch, 3, 30);
    const auto html = record::unpack(made.str("html"));
    CHECK(html.find("読めた 1280") != std::string::npos);
    CHECK(starts_with(html, "<!DOCTYPE html>"));
    CHECK_EQ(join(asked, " "), std::string("https://site.test/moved.js https://site.test/app.js https://site.test/data.json"));
    CHECK(made.str("worker_network_namespace") != made.str("parent_network_namespace"));
    std::map<std::string, std::string> outcome;
    for (const auto& one : made.find("resources")->as_array())
        outcome[one.str("method") + " " + one.str("resource_type") + " " + one.str("url")] = record::given(one, "refusal") ? one.str("refusal") : std::to_string(one.integer("status"));
    CHECK_EQ(outcome["GET script https://site.test/app.js"], std::string("200"));
    CHECK_EQ(outcome["GET fetch https://site.test/data.json"], std::string("200"));
    CHECK_EQ(outcome["GET fetch https://elsewhere.test/track"], std::string("out_of_scope"));
    CHECK_EQ(outcome["POST fetch https://site.test/post"], std::string("out_of_scope"));
    CHECK_EQ(outcome["GET websocket wss://site.test/live"], std::string("out_of_scope"));
    CHECK_EQ(outcome["GET image https://site.test/p.png"], std::string("out_of_scope"));
    CHECK_EQ(outcome["GET document https://other.test/frame"], std::string("out_of_scope"));
    for (const auto& [what, how] : outcome) if (outcome.size() < 8) std::cerr << "    " << what << " -> " << how << "\n";
    CHECK(std::filesystem::is_empty(dir + "/work"));  // nothing is left of the browser
    // A page that never gets ready ends at the time limit, and the browser with it.
    page.body = "<html><body>never</body></html>";
    try {
        browser.render(page, scope, fetch, 3, 3);
        CHECK(false);
    } catch (const GhimeraRefused& e) { CHECK_EQ(e.code(), std::string("bound_exceeded")); }
    CHECK(std::filesystem::is_empty(dir + "/work"));
}

TEST(chromium_kept_open_gives_pages_files_and_next_pages) {
    if (!installed(false)) return;
    FixtureSite site;
    const std::string pdf = "%PDF-1.4\n" + std::string(300000, 'x');
    site.pages = {
        {"/a", {"<h1>One</h1><script>document.body.append('made by a script')</script>"}},
        {"/old", {"", "Location: /a\r\n", 302}},
        {"/closed", {"", "Location: /secret\r\n", 302}},
        {"/loop", {"", "Location: /loop\r\n", 302}},
        {"/report", {"<a id=get href=/files/r.pdf>get</a><a id=save download href=/files/r.pdf>save</a>"}},
        {"/files/r.pdf", {pdf, "Content-Type: application/pdf\r\nContent-Disposition: attachment; filename=r.pdf\r\n"}},
        {"/shown.pdf", {pdf, "Content-Type: application/pdf\r\n"}},
        {"/not.pdf", {"not a pdf", "Content-Type: application/pdf\r\nContent-Disposition: attachment\r\n"}},
        {"/list?page=1", {"<a rel=next href='/list?page=2'>next</a>"}},
        {"/list?page=2", {"<p>second</p>"}},
        {"/two", {"<a class=n href=/a>1</a><a class=n href=/a>2</a>"}},
        {"/away", {"<script>location='/a'</script>"}},
    };
    OpenBrowser open;
    CHECK(!open.endpoint.empty());
    const auto plain = person(open, site);
    {
        AttendedBrowser browser(plain, nullptr);
        const auto seen = browser.capture(site.origin + "/a", 1 << 26, 20, anywhere, nullptr);
        CHECK(seen.body.find("made by a script") != std::string::npos);
        CHECK_EQ(seen.evidence.str("acquisition"), std::string("browser_dom"));
        CHECK(seen.evidence.str("browser_version").find("Chrom") != std::string::npos);
        CHECK_EQ(refusal(browser, "https://elsewhere.test/a").substr(0, 12), std::string("out_of_scope"));
    }
    auto checked = plain;
    checked.set("navigation", guard());
    {
        AttendedBrowser browser(checked, nullptr);
        Moves moves;
        const auto seen = browser.capture(site.origin + "/old", 1 << 26, 20, anywhere, &moves);
        CHECK_EQ(seen.evidence.str("final_url"), site.origin + "/a");
        CHECK_EQ(join(moves.urls, " "), site.origin + "/old " + site.origin + "/a");
        CHECK_EQ(seen.evidence.find("navigation")->find("hops")->size(), size_t(2));
        moves.refused = "/secret";
        CHECK_EQ(refusal(browser, site.origin + "/closed", &moves), std::string("robots_disallowed: not here"));
        CHECK_EQ(site.asked("/secret"), 0);  // stopped before it left the page
        CHECK_EQ(refusal(browser, site.origin + "/loop", &moves).substr(0, 12), std::string("fetch_failed"));
        CHECK_EQ(site.asked("/loop"), 1);
    }
    auto turning = checked;
    turning.set("pagination", json::Array{fields({{"source_url", site.origin + "/list?page=2"}, {"navigation_url", site.origin + "/list?page=1"}, {"selector", "a[rel=next]"}}),
                                          fields({{"source_url", site.origin + "/a"}, {"navigation_url", site.origin + "/two"}, {"selector", "a.n"}})});
    {
        AttendedBrowser browser(turning, nullptr);
        Moves moves;
        const auto seen = browser.capture(site.origin + "/list?page=2", 1 << 26, 20, anywhere, &moves);
        CHECK(seen.body.find("second") != std::string::npos);
        CHECK(seen.evidence.has("pagination"));
        CHECK_EQ(moves.urls.size(), size_t(2));
        CHECK(refusal(browser, site.origin + "/a", &moves).find("fits 2 elements") != std::string::npos);
    }
    auto files = checked;
    files.set("downloads", fields({{"schema", "ghimera.browser-downloads/1"}, {"adapter_revision", browser::kResponseStream}, {"max_file_bytes", 400000}, {"read_chunk_bytes", 65536},
        {"actions", json::Array{fields({{"source_url", site.origin + "/files/r.pdf"}, {"navigation_url", site.origin + "/report"}, {"selector", "#get"}, {"content_type", "application/pdf"}})}},
        {"navigation_content_types", json::Array{"application/pdf"}},
        {"inline", fields({{"schema", "ghimera.browser-inline/1"}, {"adapter_revision", browser::kResponseStream}, {"content_types", json::Array{"application/pdf"}}})}}));
    for (const bool with_guard : {true, false}) {
        if (!with_guard) files.erase("navigation");
        AttendedBrowser browser(files, nullptr);
        Moves moves;
        const auto before = site.asked("/files/r.pdf"), shown = site.asked("/shown.pdf");
        const auto clicked = browser.capture(site.origin + "/files/r.pdf", 1 << 26, 20, anywhere, &moves);
        CHECK(clicked.body == pdf);
        CHECK_EQ(clicked.evidence.str("acquisition"), std::string("browser_download"));
        CHECK_EQ(clicked.evidence.str("initiator_url"), site.origin + "/report");
        CHECK_EQ(site.asked("/files/r.pdf"), before + 1);
        auto saving = files;  // a link with a download attribute
        saving.find("downloads")->find("actions")->as_array()[0].set("selector", "#save");
        AttendedBrowser saver(saving, nullptr);
        if (with_guard) {
            CHECK(refusal(saver, site.origin + "/files/r.pdf", &moves).find("download attribute") != std::string::npos);
            CHECK_EQ(site.asked("/files/r.pdf"), before + 1);
        } else CHECK(saver.capture(site.origin + "/files/r.pdf", 1 << 26, 20, anywhere, &moves).body == pdf);
        const auto in_page = browser.capture(site.origin + "/shown.pdf", 1 << 26, 20, anywhere, &moves);
        CHECK(in_page.body == pdf);
        CHECK_EQ(in_page.evidence.str("acquisition"), std::string("browser_response"));
        CHECK_EQ(site.asked("/shown.pdf"), shown + 1);  // not asked for a second time
        CHECK_EQ(browser.capture(site.origin + "/a", 1 << 26, 20, anywhere, &moves).evidence.str("acquisition"), std::string("browser_dom"));
        CHECK_EQ(refusal(browser, site.origin + "/not.pdf", &moves).substr(0, 21), std::string("content_type_unwanted"));
    }
    files.find("downloads")->set("max_file_bytes", 200000);
    AttendedBrowser small(files, nullptr);
    CHECK_EQ(refusal(small, site.origin + "/shown.pdf").substr(0, 14), std::string("bound_exceeded"));
    CHECK(open.tab_open());
}

TEST(a_person_passes_a_login_in_chromium_and_the_collector_goes_on) {
    if (!installed(false)) return;
    FixtureSite site;
    site.pages["/members"] = {"<form>Sign in to continue <input type='password'></form>"};
    OpenBrowser open;
    auto policy = person(open, site);
    policy.set("navigation", guard());
    policy.set("assistance_reasons", json::Array{"login_wall"});
    policy.set("max_assistance_attempts", 1);
    struct Person : Assistant {
        FixtureSite& site;
        Value request;
        int looked = 0;
        explicit Person(FixtureSite& s) : site(s) {}
        void ask(const Value& one) override { request = one; }
        std::optional<std::string> answer() override {
            if (++looked < 3) return std::nullopt;
            site.put("/members", {"<h1>Members</h1><p>Read with their own login.</p>"});
            return "resume";
        }
    };
    auto helper = std::make_unique<Person>(site);
    auto& asked = *helper;
    AttendedBrowser browser(policy, std::move(helper));
    Moves moves;
    const auto seen = browser.capture(site.origin + "/members", 1 << 26, 20, anywhere, &moves);
    CHECK(seen.body.find("Read with their own login.") != std::string::npos);
    CHECK_EQ(asked.request.str("reason"), std::string("login_wall"));
    CHECK_EQ(moves.yielded, 1);
    CHECK_EQ(moves.urls.size(), size_t(2));  // the page is opened afresh, and that is checked again
    CHECK_EQ(seen.evidence.find("assistance")->size(), size_t(1));
    site.put("/members", {"<form>Sign in to continue <input type='password'></form>"});
    policy.set("assistance_reasons", json::Array{});
    policy.set("max_assistance_attempts", 0);
    AttendedBrowser alone(policy, nullptr);
    CHECK_EQ(refusal(alone, site.origin + "/members", &moves).substr(0, 10), std::string("login_wall"));
}

TEST(page_ready_waits_in_one_chromium_tab_and_preserves_access_checks) {
    if (!installed(false)) return;
    FixtureSite site;
    OpenBrowser open;
    auto policy = person(open, site);
    policy.set("navigation", guard());
    const auto url = site.origin + "/report";
    Value rules = json::Array{fields({{"url", url}, {"element_id", "published"}, {"timeout_seconds", 2}})};
    AttendedBrowser browser(policy, nullptr, {}, &rules);
    Moves moves;
    site.put("/report", {R"(<body><div class="cf-turnstile"></div><script>
        setTimeout(() => { document.body.innerHTML = '<article id="published">Final report</article>'; }, 350);
        </script></body>)"});
    const auto seen = browser.capture(url, 100000, 5, anywhere, &moves);
    CHECK(seen.body.find("Final report") != std::string::npos);
    CHECK(seen.body.find("cf-turnstile") == std::string::npos);
    CHECK_EQ(seen.bytes_read, static_cast<long long>(seen.body.size()));
    CHECK_EQ(seen.evidence.find("assistance")->size(), size_t(0));
    CHECK_EQ(seen.evidence.str("dom_sha256"), sha256_hex(seen.body));
    CHECK_EQ(site.asked("/report"), 1);
    CHECK_EQ(moves.urls.size(), size_t(1));

    // An element is a loading signal. It is never permission to use a blocked document.
    rules.as_array().front().set("timeout_seconds", 0.15);
    AttendedBrowser bounded(policy, nullptr, {}, &rules);
    site.put("/report", {"<div id='published' class='cf-turnstile'></div>"});
    CHECK(starts_with(refusal(bounded, url, &moves), "challenge_not_solved:"));
    site.put("/report", {"<div class='cf-turnstile'></div>"});
    CHECK(starts_with(refusal(bounded, url, &moves), "challenge_not_solved:"));
    site.put("/report", {"<form>Sign in to continue <input type='password'></form>"});
    CHECK(starts_with(refusal(bounded, url, &moves), "login_wall:"));
    site.put("/report", {"<p>Still preparing the report</p>"});
    CHECK(starts_with(refusal(bounded, url, &moves), "extraction_failed: page_ready.element_id"));
    site.put("/report", {"", "Location: /other\r\n", 302});
    CHECK(starts_with(refusal(bounded, url, &moves), "out_of_scope:"));
    CHECK_EQ(site.asked("/other"), 0);
    CHECK_EQ(site.asked("/report"), 6);
    site.put("/report", {"<p>Subscribe to continue reading</p>"});
    CHECK(starts_with(refusal(bounded, url, &moves), "paywall:"));
    // Cancel during the wait, after the tab has committed its new document. A request
    // reaching the server alone does not mean Chromium has finished navigating.
    site.put("/waiting", {"ok", "Content-Type: text/plain\r\n"});
    site.put("/report", {R"(<body><script>
        window.addEventListener('load', () => setTimeout(() => fetch('/waiting'), 100));
        </script></body>)"});
    bool stopped = false;
    try {
        browser.capture(url, 100000, 5, anywhere, &moves, [&]{ return site.asked("/waiting") > 0; });
    } catch (const CaptureRefused& e) {
        stopped = e.stopped;
    }
    CHECK(stopped);
    CHECK_EQ(site.asked("/report"), 8);
    CHECK_EQ(site.asked("/waiting"), 1);
    site.put("/other", {"<p>Other permitted page</p>"});
    CHECK(bounded.capture(site.origin + "/other", 100000, 5, anywhere, &moves).body.find("Other permitted page") != std::string::npos);
    CHECK(open.tab_open());
}

TEST(application_chromium_scroll_holdout_limits_and_checkpoint_recovery) {
    if (!installed(true)) return;
    const auto dir = temp_dir();
    auto policy = sealed_policy(dir);
    policy.set("ready_selector", "body");
    policy.set("settle_seconds", 0.1);
    SealedBrowser browser(policy);
    Response page;
    page.url = page.final_url = "https://example.org/start";
    page.status = 200;
    page.headers["content-type"] = "text/html; charset=utf-8";
    DynamicPolicy rules;
    rules.action = "scroll";
    rules.rows = ".item";
    rules.wait_ms = 250;
    rules.max_actions = 5;
    rules.settle_ms = 75;
    const auto render = [&](DynamicCapture& capture) {
        const auto refused = [](const auto&, long long) -> std::optional<Response> {
            CHECK(false);
            return {};
        };
        auto result = browser.render(page, anywhere, refused, 2, 15, {}, &capture);
        const auto html = record::unpack(result.str("html"));
        CHECK_EQ(result.str("html_sha256"), sha256_hex(html));
        CHECK(dynamic_evidence(html, sha256_hex(page.body)) == capture.trace);
        CHECK_THROWS(dynamic_evidence(html, "wrong source"));
        return html;
    };
    const auto inventory = json::parse(read_file(std::string(GHN_FIXTURES) + "/application.json"));
    const auto& holdout = *inventory.find("holdout");
    for (bool nested : {true, false}) {
        rules.container = nested ? holdout.str("container") : "";
        page.body = std::string("<!doctype html><body><main class=bulletins style='") +
                    (nested ? "overflow:auto;height:80px" : "") + R"('>
<div class=item style="position:sticky;top:0"><a href="/news/east">east</a></div>
<div style="height:6000px"></div></main><script>
let n=0;const anchor=document.querySelector("a");
const region=document.querySelector("main");
(region.clientHeight===80?region:window).onscroll=()=>{
    if(n>=2)return;
    const name=['west','north'][n++];
    setTimeout(()=>{anchor.href='/news/'+name;anchor.textContent=name},35);
};
</script>)";
        DynamicCapture capture(rules);
        capture.source = sha256_hex(page.body);
        const auto html = render(capture);
        CHECK_EQ(capture.trace.str("stop"), "no_progress");
        CHECK_EQ(capture.trace.integer("actions"), 4);
        CHECK_EQ(capture.trace.find("versions")->size(), 3U);
        for (const auto& name : holdout.find("rows")->as_array())
            CHECK(html.find(page.url.substr(0, page.url.rfind('/')) + "/news/" + name.as_string()) !=
                  std::string::npos);
    }
    rules.action = "load_more";
    rules.control = "#more";
    rules.rows = "a[href]";
    rules.frame = "#translation";
    rules.shadow = "#editions";
    rules.max_actions = 10;
    rules.wait_ms = 400;
    page.body = read_file(std::string(GHN_FIXTURES) + "/application.html");
    State state(dir + "/state", true);
    {
        DynamicCapture capture(rules);
        capture.run = "pinned";
        capture.attach(state, "watch", page.url, page.body);
        const auto save = capture.checkpoint;
        capture.checkpoint = [&](const Value& trace) {
            save(trace);
            if (trace.integer("actions") == 3) throw std::runtime_error("interrupted after reserving action three");
        };
        CHECK_THROWS(render(capture));
    }
    DynamicCapture resumed(rules);
    resumed.run = "pinned";
    resumed.attach(state, "watch", page.url, page.body);
    CHECK_EQ(resumed.trace.integer("actions"), 3);
    CHECK_EQ(resumed.trace.find("versions")->size(), 7U);
    render(resumed);
    CHECK_EQ(resumed.trace.integer("actions"), 9);
    CHECK_EQ(resumed.trace.str("stop"), "exhausted");
    CHECK_EQ(resumed.trace.find("versions")->size(), 15U);
    DynamicCapture separate(rules);
    separate.attach(state, "mission", page.url, page.body);
    CHECK(separate.trace.is_null());
    separate.run = "pinned";
    CHECK_THROWS(separate.attach(state, "watch", page.url, "different"));
    rules.max_actions = 2;
    DynamicCapture limited(rules);
    limited.run = "budget";
    limited.attach(state, "watch", page.url, page.body);
    render(limited);
    CHECK_EQ(limited.trace.str("stop"), "action_limit");
    CHECK_EQ(limited.trace.find("versions")->size(), 7U);
    DynamicCapture repeat(rules);
    repeat.run = "budget";
    repeat.attach(state, "watch", page.url, page.body);
    render(repeat);
    CHECK_EQ(repeat.trace.integer("actions"), 2);
    CHECK_EQ(repeat.trace.find("batches")->size(), 3U);
    for (const auto& [control, reason] : std::map<std::string, std::string>{
             {"", "missing_control"},
             {"<form><button id=more>submit</button></form>", "unsafe_control"},
             {"<button id=more onclick='document.querySelector(\"a\").textContent++'>More</button>", "action_limit"}}) {
        page.body = "<body><a href='/story/1'>1</a>" + control;
        DynamicCapture capture(rules);
        capture.source = sha256_hex(page.body);
        render(capture);
        CHECK_EQ(capture.trace.str("stop"), reason);
        CHECK_EQ(capture.trace.find("versions")->size(), reason == "action_limit" ? 3U : 1U);
    }
}
