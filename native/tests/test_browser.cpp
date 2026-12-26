// The two browsers without a browser: a tab and a sandbox that speak the DevTools protocol from a few
// canned pages, records that the Python version made, and whole runs over both. Nothing is contacted.
#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <openssl/evp.h>
#include <pty.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <filesystem>
#include <map>
#include <set>
#include <sstream>
#include <thread>

#include "assistance.hpp"
#include "attended.hpp"
#include "browser_fakes.hpp"
#include "browser_records.hpp"
#include "devtools.hpp"
#include "item.hpp"
#include "private_store.hpp"
#include "record_json.hpp"
#include "record_shapes.hpp"
#include "records_command.hpp"
#include "run_log.hpp"
#include "runner.hpp"
#include "sealed_browser.hpp"
#include "testing.hpp"
#include "url.hpp"
#include "util.hpp"
#include "worker.hpp"

using namespace ghn;
using namespace browser_fakes;
using ai::fields;
using json::Value;

std::string temp_dir();

namespace {

// ── a run ──

struct Net : Transport {
    std::map<std::string, Response> pages;
    std::vector<FetchRequest> requests;
    Response get(const FetchRequest& request) override {
        requests.push_back(request);
        Response r;
        if (const auto found = pages.find(request.url); found != pages.end()) r = found->second;
        else {
            r.status = 404;
            r.headers["content-type"] = "text/plain";
        }
        r.url = r.final_url = request.url;
        return r;
    }
    std::string impersonation(const std::string&) const override { return "none"; }
    void page(const std::string& url, const std::string& body, const std::string& type = "text/html; charset=utf-8", int status = 200) {
        Response r;
        r.status = status;
        r.headers["content-type"] = type;
        r.body = body;
        pages[url] = r;
    }
    int count(const std::string& url) const {
        return static_cast<int>(std::count_if(requests.begin(), requests.end(), [&](const auto& one) { return one.url == url; }));
    }
};

struct Desk {
    std::string dir = temp_dir();
    double clock = 1796808000.0;
    State state{dir + "/state", true};
    std::vector<double> waits;
    Pacer pacer{state, 4, [this] { return clock; }, [this](double s) { waits.push_back(s); clock += s; }, 11, 1e9};
    Decisions decisions;
    Net net;
    RunnerOptions options;
    RecordsPolicy records;
    Desk() {
        decisions.load_toml("schema = \"ghimera.decisions/1\"\n[[decision]]\nid = \"t\"\nsources = [\"outlet_fetch\"]\nhosts = [\"site.test\", \"files.test\", \"check.torproject.org\"]\n"
                            "decision = \"collect\"\nrobots = \"obey\"\n");
        options.egress = "node";
        options.robots = std::make_shared<RobotsCache>();
        records = records_policy(fields({{"schema", "ghimera.records/1"}, {"journal", fields({{"schema", "chimera.run-journal-config/1"}, {"directory", dir + "/runs"},
            {"max_record_bytes", 200000}, {"max_journal_bytes", 10000000}, {"max_summary_bytes", 1000000}, {"max_records", 500}})}}));
        options.records = &records;
    }
    RunResult run(const std::string& site, const std::string& hosts = "\"site.test\"") {
        const auto spec = load_spec_toml("schema = \"ghimera.watch/2\"\nwatch_id = \"desk\"\ntitle = \"Desk\"\nrecord_source = \"outlet_fetch\"\nschedule = \"*/30 * * * *\"\n"
                                         "[[sites]]\nsite_id = \"s\"\nhosts = [" + hosts + "]\n" + site);
        Runner runner(net, state, pacer, decisions, options);
        id = utc_stamp(clock);
        auto result = runner.run(spec, id);
        for (const auto& item : result.items) check_item(item);
        return result;
    }
    JournalReport log() const { return read_journal(records.journal, id); }
    void check_log() const { browser::check_rows(*log().header.find("config"), log().rows()); }
    std::string id;
};

std::string why(const RunResult& r, const std::string& reason) {
    for (const auto& one : r.receipt.find("refusals")->as_array()) if (one.str("reason") == reason) return one.str("detail") + " ";
    return "";
}
const std::string kItem = "seeds = [{ url = \"https://site.test/a\", kind = \"item\" }]\n";

}  // namespace

// ── records and settings ──

TEST(browser_records_of_the_python_version_hold_here_and_a_changed_one_does_not) {
    const std::map<std::string, std::vector<std::pair<std::string, Value>>> changes{
        {"HumanBrowserEvidence", {{"final_url", "https://publisher.example/elsewhere"}, {"dom_bytes", 5}, {"collector_dom_bytes_read", 1}, {"policy_digest", std::string(64, '0')},
                                  {"session_id", "other"}, {"declared_route", "tor"}, {"driver_version", "ghimera-devtools/1"}}},
        {"BrowserDownloadEvidence", {{"navigation_url", "https://publisher.example/research/z"}, {"file_bytes", 1}, {"collector_dom_bytes_read", 900000}, {"media_observation", "docx_archive_members"},
                                     {"download_adapter_revision", browser::kResponseStream}}},
        {"BrowserResponseEvidence", {{"document_url", "https://publisher.example/research/z"}, {"response_content_type", "text/html"}, {"file_bytes", 1}, {"navigation", {}}}}};
    const std::map<std::string, std::vector<std::pair<std::string, Value>>> deeper{
        {"a redirected page", {{"navigation.hops.1.url", "https://publisher.example/research/c"}, {"navigation.hops.1.redirected_from", "X"}, {"navigation.hops.1.network_id", "X"}, {"navigation.target_id", "X"}}},
        {"a page after a login", {{"assistance.0.action", "decline"}, {"assistance.0.request.attempt", 2}, {"assistance.0.request.capture_id", "x"}, {"assistance.0.request.observed_dom_bytes", 6}}},
        {"a page reached by a click", {{"pagination.landing_dom", "<html>two</html>"}, {"pagination.action.selector", "a"}, {"pagination", {}}}},
        {"a file by a click", {{"landing_navigation", {}}, {"initiator_url", {}}}},
        {"a page through Tor", {{"tor", {}}, {"tor.probe_body", "{\"IsTor\":false,\"IP\":\"185.220.101.4\"}"}, {"tor.network.response.fromDiskCache", true}, {"tor.network.requestId", "X"},
                                {"route_verification", "operator_declaration_only"}}}};
    int seen = 0;
    const auto samples = json::parse(read_file(kFixtures + "/browser_records.json"));
    for (const auto& one : samples.as_array()) {
        const auto name = one.str("name"), shape = one.str("shape");
        const auto evidence = record::parse(shape, one.str("evidence"));
        CHECK_EQ(record::text(evidence), one.str("evidence"));
        if (shape == "RenderResult") {
            const auto policy = browser::sealed_policy(json::parse(one.str("policy")));
            CHECK_EQ(record::digest(policy), one.str("policy_digest"));
            CHECK_EQ(refused([&] { browser::check_render(evidence, &policy, 1); }), std::string());
            CHECK(holds(refused([&] { browser::check_render(evidence, &policy, 0); }), "too often"));
            for (const auto& [path, value] : std::vector<std::pair<std::string, Value>>{{"html", record::pack("x")}, {"worker_network_namespace", "net:[1]"}, {"browser_sha256", std::string(64, '2')},
                     {"resources.0.headers.0.1", "/b.js"}, {"resources.1.body", record::pack("2;")}, {"resources.1.resource_type", "image"}, {"resources.1.content_type", "text/html"},
                     {"resources.1.redirected_from", 1}, {"resources.2.status", 200}}) {
                auto changed = evidence;
                *at(changed, path) = value;
                if (refused([&] { browser::check_render(changed, &policy, 1); }).empty()) CHECK_EQ("render accepted a changed " + path, std::string());
            }
            ++seen;
            continue;
        }
        const auto policy = browser::human_policy(json::parse(one.str("policy")));
        const auto body = record::unpack_standard(one.str("body"));
        CHECK_EQ(record::digest(policy), one.str("policy_digest"));
        CHECK_EQ(refused([&] { browser::check_capture(evidence, policy); browser::check_capture_body(body, evidence); }), std::string());
        CHECK(!refused([&] { browser::check_capture_body(body + " ", evidence); }).empty());
        auto all = changes.at(shape);
        if (const auto more = deeper.find(name); more != deeper.end()) all.insert(all.end(), more->second.begin(), more->second.end());
        for (const auto& [path, value] : all) {
            auto changed = evidence;
            auto* place = at(changed, path);
            if (!place || *place == value) continue;
            *place = value;
            if (refused([&] { browser::check_capture(changed, policy); }).empty()) CHECK_EQ(name + " accepted a changed " + path, std::string());
        }
        ++seen;
    }
    CHECK_EQ(seen, 9);
}

TEST(browser_settings_that_would_open_more_than_they_say_are_refused) {
    const auto human = [](const std::function<void(Value&)>& change) {
        auto policy = person();
        change(policy);
        return refused([&] { AttendedBrowser(policy, nullptr); });
    };
    CHECK_EQ(human([](Value&) {}), std::string());
    const auto files = [](const char* revision, json::Array types, Value shown = {}) {
        auto out = fields({{"schema", "ghimera.browser-downloads/1"}, {"adapter_revision", revision}, {"max_file_bytes", 10}, {"read_chunk_bytes", 5}, {"navigation_content_types", std::move(types)}});
        if (!shown.is_null()) out.set("inline", fields({{"schema", "ghimera.browser-inline/1"}, {"adapter_revision", revision}, {"content_types", std::move(shown)}}));
        return out;
    };
    const auto turn = [](const std::string& from, const std::string& to) { return json::Array{fields({{"source_url", to}, {"navigation_url", from}, {"selector", "a"}})}; };
    const std::vector<std::pair<const char*, std::function<void(Value&)>>> cases{
        {"control_endpoint", [](Value& p) { p.set("control_endpoint", "ws://10.0.0.5:9222/devtools/browser/B"); }},
        {"control_endpoint", [](Value& p) { p.set("control_endpoint", "ws://127.0.0.1:9222/devtools/page/B"); }},
        {"control_endpoint", [](Value& p) { p.erase("control_endpoint"); }},
        {"driver_version", [](Value& p) { p.set("driver_version", "1.63.0"); }},
        {"belong to the Python worker", [](Value& p) { p.set("adapter", "patchright_page"); p.set("driver_version", "1.63.0"); p.erase("control_endpoint"); }},
        {"allow_http", [](Value& p) { p.set("origins", json::Array{origin("http://site.test", {"/"})}); }},
        {"plain paths", [](Value& p) { p.set("origins", json::Array{origin(kSite, {"/a/../b"})}); }},
        {"twice", [](Value& p) { p.set("origins", json::Array{origin(kSite, {"/"}), origin(kSite + ":443", {"/a"})}); }},
        {"onion", [](Value& p) { p.set("origins", json::Array{origin("https://abc.onion", {"/"})}); }},
        {"go together", [](Value& p) { p.set("assistance_reasons", json::Array{"paywall"}); }},
        {"[human_assistance]", [](Value& p) { p = asks(p); }},
        {"adapter_revision", [&](Value& p) { p.set("downloads", files("ghimera-patchright-download-stream/1", {"application/pdf"})); }},
        {"needs actions", [&](Value& p) { p.set("downloads", files(browser::kResponseStream, {})); }},
        {"among navigation", [&](Value& p) { p.set("downloads", files(browser::kResponseStream, {"application/pdf"}, json::Array{browser::kDocx})); }},
        {"needs navigation", [&](Value& p) { p.erase("navigation"); p.set("pagination", turn(kSite + "/1", kSite + "/2")); }},
        {"from itself", [&](Value& p) { p.set("pagination", turn(kSite + "/1", kSite + "/1")); }},
        {"inside the origins", [&](Value& p) { p.set("pagination", turn(kSite + "/1", "https://other.test/2")); }},
        {"tor_verification", [](Value& p) { p.set("declared_route", "tor"); }},
        {"human_brows", [](Value& p) { p.set("human_browser", true); }}};
    for (const auto& [said, change] : cases) {
        const auto got = human(change);
        if (!holds(got, said) && !holds(got, "is not a field here")) CHECK_EQ(got, std::string(said));
    }
    const auto own = [](const std::function<void(Value&)>& change) {
        auto policy = sealed(temp_dir());
        change(policy);
        return refused([&] { SealedBrowser{policy}; });
    };
    CHECK_EQ(own([](Value&) {}), std::string());
    CHECK(holds(own([](Value& p) { p.set("engine", "patchright"); }), "belongs to the Python worker"));
    CHECK(holds(own([](Value& p) { p.set("executable_sha256", std::string(64, '0')); }), "executable_sha256"));
    CHECK(holds(own([](Value& p) { p.set("executable", "/no/such/chrome"); }), "not a program"));
    CHECK(holds(own([](Value& p) { p.set("sandbox_work_directory", "/home/x"); }), "one short folder in /run"));
    CHECK(holds(own([](Value& p) { p.set("max_protocol_bytes", 1000); }), "at least twice"));
    CHECK(holds(own([](Value& p) { p.set("settle_seconds", 10); }), "below timeout_seconds"));
    CHECK(holds(own([](Value& p) { p.set("resource_types", json::Array{"document"}); }), "resource_types"));
}

TEST(a_run_whose_log_leaves_out_a_move_of_the_browser_does_not_hold) {
    const auto samples = json::parse(read_file(kFixtures + "/browser_records.json"));
    const auto rows_for = [&](size_t which, const std::vector<std::string>& moves, const std::vector<std::string>& reads, int times = 1) {
        const auto& one = samples.as_array()[which];
        const auto policy = browser::human_policy(json::parse(one.str("policy")));
        std::vector<Value> rows;
        const auto enter = [&](const std::string& url, const char* action) {
            rows.push_back(fields({{"event", "policy"}, {"url", url}, {"reason", "browser_source_action_reserved"}, {"browser_action", fields({{"action", action}, {"url", url}, {"policy_digest", record::digest(policy)}, {"target_id", "TAB1"}})}}));
        };
        for (const auto& url : moves) enter(url, "main_frame_navigation");
        for (const auto& url : reads) enter(url, "inline_fetch");
        const auto evidence = record::parse(one.str("shape"), one.str("evidence"));
        for (int i = 0; i < times; ++i)
            rows.push_back(fields({{"event", "fetch"}, {"url", evidence.str("request_url")}, {"route", "human_browser_dom"},
                                   {"bytes_read", evidence.integer("collector_dom_bytes_read") + evidence.integer("collector_file_bytes_read")}, {"human_browser", evidence}}));
        std::vector<const Value*> list;
        for (const auto& row : rows) list.push_back(&row);
        return refused([&] { browser::check_rows(fields({{"human_browser", policy}}), list); });
    };
    const std::string base = "https://publisher.example/research/";
    CHECK_EQ(rows_for(0, {base + "a", base + "b"}, {}), std::string());
    CHECK(holds(rows_for(0, {base + "a"}, {}), "moved without an entry"));
    CHECK(holds(rows_for(0, {base + "a", base + "b", base + "a", base + "b"}, {}, 2), "twice"));
    CHECK(holds(rows_for(0, {base + "a", base + "b", "https://other.test/"}, {}), "does not fit"));
    CHECK(holds(rows_for(6, {base + "shown"}, {}), "second time"));  // the Python driver's second request for a shown file
    CHECK_EQ(rows_for(6, {base + "shown"}, {base + "shown"}), std::string());
}

// ── the tab a person keeps open ──

TEST(every_move_of_the_persons_browser_is_asked_about_before_it_is_made) {
    FakeTab tab;
    tab.web = {{kSite + "/old", {"", "", 302, kSite + "/new", ""}}, {kSite + "/new", {"<p>New</p>"}}, {kSite + "/shut", {"", "", 302, kSite + "/private", ""}},
               {kSite + "/away", {"", "", 302, "https://other.test/", ""}}, {kSite + "/1", {"", "", 302, kSite + "/2", ""}}, {kSite + "/2", {"", "", 302, kSite + "/3", ""}},
               {kSite + "/3", {"", "", 302, kSite + "/4", ""}}, {kSite + "/loop", {"", "", 302, kSite + "/loop", ""}}};
    Moves moves;
    const auto seen = look(tab, person(), kSite + "/old", moves);
    CHECK_EQ(seen.body, std::string("<p>New</p>"));
    CHECK_EQ(join(moves.urls, " "), kSite + "/old " + kSite + "/new");
    CHECK_EQ(seen.evidence.find("navigation")->find("hops")->as_array()[1].str("redirected_from"), std::string("R.1"));
    CHECK_EQ(seen.evidence.str("driver_version"), std::string("ghimera-devtools/1"));
    CHECK_EQ(seen.bytes_read, 10LL);
    moves.closed.insert(kSite + "/private");
    const auto fails = [&](const std::string& path) {
        tab.contacted.clear();
        return refused([&] { look(tab, person(), kSite + path, moves); });
    };
    CHECK_EQ(fails("/shut"), std::string("robots_disallowed: a closed page"));
    CHECK_EQ(join(tab.contacted, " "), kSite + "/shut");  // the closed page heard nothing
    CHECK(holds(fails("/away"), "out_of_scope"));
    CHECK_EQ(tab.contacted.size(), size_t(1));
    CHECK(holds(fails("/1"), "max_redirects"));
    CHECK_EQ(tab.contacted.size(), size_t(3));
    CHECK(holds(fails("/loop"), "in a circle"));
    CHECK_EQ(tab.contacted.size(), size_t(1));
    // Nothing about the person's browser is hidden, changed or taken, and it stays open.
    for (const char* never : {"Page.addScriptToEvaluateOnNewDocument", "Emulation.setUserAgentOverride", "Network.setUserAgentOverride", "Network.getCookies", "Storage.getCookies",
                              "Browser.setDownloadBehavior", "Browser.close", "Page.close", "Target.closeTarget"}) CHECK(!tab.said(never));
    CHECK_EQ(tab.commands.back(), std::string("Target.detachFromTarget"));
}

TEST(the_persons_other_pages_are_not_touched) {
    FakeTab tab;
    tab.web = {{kSite + "/a", {"<p>A</p>"}}};
    Moves moves;
    tab.shown = "https://bank.test/account";
    CHECK(holds(refused([&] { look(tab, person(false), kSite + "/a", moves); }), "outside human_browser.origins"));
    CHECK(tab.contacted.empty());
    CHECK(!tab.said("Target.attachToTarget"));
    tab.shown = "chrome-error://chromewebdata/";
    CHECK_EQ(look(tab, person(false), kSite + "/a", moves).body, std::string("<p>A</p>"));
    CHECK(moves.urls.empty());  // without [human_browser.navigation] nobody is asked
    CHECK(holds(refused([&] { look(tab, person(false), "https://other.test/", moves); }), "out_of_scope"));
    tab.web[kSite + "/big"] = {std::string(3000, 'x')};
    CHECK(holds(refused([&] { look(tab, person(false), kSite + "/big", moves); }), "max_dom_bytes"));
    tab.web[kSite + "/pic"] = {"x", "image/png"};
    CHECK(holds(refused([&] { look(tab, person(false), kSite + "/pic", moves); }), "content_type_unwanted"));
    tab.silent = true;
    CHECK(holds(refused([&] { look(tab, person(false), kSite + "/a", moves, nullptr, 1 << 20, 0.3); }), "did not finish"));
    tab.commands.clear();
    AttendedBrowser browser(person(false), nullptr, tab.connect());
    try {
        browser.capture(kSite + "/a", 1 << 20, 5, anywhere, nullptr, [&] { return tab.said("Page.navigate"); });
        CHECK(false);
    } catch (const CaptureRefused& e) { CHECK(e.stopped); }
    CHECK_EQ(tab.commands.back(), std::string("Target.detachFromTarget"));
}

TEST(files_come_through_the_persons_browser_by_a_click_by_address_or_as_shown) {
    FakeTab tab;
    const std::string docx = record::unpack_standard(json::parse(read_file(kFixtures + "/browser_records.json")).as_array()[5].str("body"));
    tab.web = {{kSite + "/report", {"<a id=get>Report</a>"}}, {kSite + "/r.pdf", {kPdf, "application/pdf"}}, {kSite + "/f", {"", "", 302, kSite + "/f.docx", ""}},
               {kSite + "/f.docx", {docx, "application/octet-stream", 200, "", "attachment; filename=f.docx"}}, {kSite + "/shown", {kPdf, "application/pdf"}},
               {kSite + "/fake.pdf", {"<p>not a file</p>", "application/pdf", 200, "", "attachment"}}, {kSite + "/a", {"<p>A</p>"}}, {kSite + "/gone.pdf", {"none", "application/pdf", 404, "", ""}}};
    tab.links = {{"#get", kSite + "/r.pdf"}, {"#wrong", kSite + "/a"}};
    auto policy = person();
    const auto file = [](const std::string& url, const char* selector) { return fields({{"source_url", kSite + url}, {"navigation_url", kSite + "/report"}, {"selector", selector}, {"content_type", "application/pdf"}}); };
    policy.set("downloads", fields({{"schema", "ghimera.browser-downloads/1"}, {"adapter_revision", browser::kResponseStream}, {"max_file_bytes", 1000}, {"read_chunk_bytes", 7},
        {"actions", json::Array{file("/r.pdf", "#get"), file("/a", "#wrong")}}, {"navigation_content_types", json::Array{"application/pdf", browser::kDocx}},
        {"inline", fields({{"schema", "ghimera.browser-inline/1"}, {"adapter_revision", browser::kResponseStream}, {"content_types", json::Array{"application/pdf"}}})}}));
    Moves moves;
    const auto clicked = look(tab, policy, kSite + "/r.pdf", moves);
    CHECK_EQ(clicked.body, kPdf);
    CHECK_EQ(clicked.content_type, std::string("application/pdf"));
    CHECK_EQ(join(moves.urls, " "), kSite + "/report " + kSite + "/r.pdf");
    CHECK(clicked.evidence.has("landing_navigation"));
    CHECK_EQ(clicked.bytes_read, static_cast<long long>(kPdf.size() + 20));
    const auto by_address = look(tab, policy, kSite + "/f", moves);
    CHECK(by_address.body == docx);
    CHECK_EQ(by_address.content_type, std::string(browser::kDocx));
    CHECK_EQ(by_address.evidence.str("final_url"), kSite + "/f.docx");
    CHECK_EQ(tab.shown, kSite + "/report");  // a download leaves the tab where it was
    const auto before = tab.contacted.size();
    const auto shown = look(tab, policy, kSite + "/shown", moves);
    CHECK_EQ(shown.body, kPdf);
    CHECK_EQ(shown.evidence.str("schema"), std::string("ghimera.browser-response-evidence/1"));
    CHECK_EQ(tab.contacted.size(), before + 1);  // the bytes the tab received: no second request
    CHECK_EQ(tab.shown, kSite + "/shown");
    CHECK_EQ(look(tab, policy, kSite + "/shown", moves).body, kPdf);
    CHECK(holds(refused([&] { look(tab, policy, kSite + "/fake.pdf", moves); }), "content_type_unwanted"));
    CHECK(holds(refused([&] { look(tab, policy, kSite + "/gone.pdf", moves); }), "content_type_unwanted"));
    CHECK(holds(refused([&] { look(tab, policy, kSite + "/a", moves); }), "a page came where"));
    CHECK(holds(refused([&] { look(tab, policy, kSite + "/shown", moves, nullptr, 10); }), "bound_exceeded"));
    policy.find("downloads")->set("max_file_bytes", 12);
    CHECK(holds(refused([&] { look(tab, policy, kSite + "/shown", moves); }), "bound_exceeded"));
    tab.web[kSite + "/f"].location = "https://other.test/f.docx";
    CHECK(holds(refused([&] { look(tab, policy, kSite + "/f", moves); }), "out_of_scope"));
    policy.erase("navigation");  // the settings need not have the moves checked
    policy.find("downloads")->set("max_file_bytes", 1000);
    CHECK_EQ(look(tab, policy, kSite + "/r.pdf", moves).body, kPdf);
}

TEST(a_next_page_is_reached_by_the_click_its_settings_name) {
    FakeTab tab;
    tab.web = {{kSite + "/list", {"<p>one</p>"}}, {kSite + "/list?page=2", {"<p>two</p>"}}, {kSite + "/list?page=3", {"<p>three</p>"}}};
    tab.links = {{"a.next", kSite + "/list?page=2"}};
    auto policy = person();
    const auto turn = [](const char* to) { return fields({{"source_url", kSite + to}, {"navigation_url", kSite + "/list"}, {"selector", "a.next"}}); };
    policy.set("pagination", json::Array{turn("/list?page=2"), turn("/list?page=3")});
    Moves moves;
    const auto seen = look(tab, policy, kSite + "/list?page=2", moves);
    CHECK_EQ(seen.body, std::string("<p>two</p>"));
    CHECK_EQ(seen.evidence.find("pagination")->str("landing_dom"), std::string("<p>one</p>"));
    CHECK_EQ(join(moves.urls, " "), kSite + "/list " + kSite + "/list?page=2");
    CHECK(holds(refused([&] { look(tab, policy, kSite + "/list?page=3", moves); }), "another page than the collector"));  // the click led elsewhere
    CHECK_EQ(join(tab.contacted, " "), kSite + "/list " + kSite + "/list?page=2 " + kSite + "/list");
    tab.links.clear();
    CHECK(holds(refused([&] { look(tab, policy, kSite + "/list?page=2", moves, nullptr, 1 << 20, 0.4); }), "did not finish"));
}

TEST(a_login_goes_to_the_person_and_only_their_word_goes_on) {
    FakeTab tab;
    tab.web = {{kSite + "/m", {"", "", 302, kSite + "/login", ""}}, {kSite + "/login", {kLogin}}};
    Moves moves;
    CHECK(holds(refused([&] { look(tab, person(), kSite + "/m", moves); }), "login_wall"));
    auto helper = std::make_unique<Helper>([&](int look) -> std::optional<std::string> {
        if (look < 3) return std::nullopt;
        tab.web[kSite + "/m"] = {"<p>For members</p>"};
        return "resume";
    });
    auto* asked = helper.get();
    AttendedBrowser helped(asks(person()), std::move(helper), tab.connect());
    moves.urls.clear();
    const auto seen = helped.capture(kSite + "/m", 1 << 20, 5, anywhere, &moves);
    CHECK_EQ(seen.body, std::string("<p>For members</p>"));
    CHECK_EQ(moves.yielded, 1 + 1);
    CHECK_EQ(join(moves.urls, " "), kSite + "/m " + kSite + "/login " + kSite + "/m");
    const auto& request = asked->requests.front();
    CHECK_EQ(request.str("reason"), std::string("login_wall"));
    CHECK_EQ(request.str("final_url"), kSite + "/login");
    CHECK_EQ(seen.evidence.find("assistance")->as_array()[0].str("action"), std::string("resume"));
    CHECK_EQ(seen.bytes_read, static_cast<long long>(kLogin.size() + 18));
    const auto ends = [&](std::function<std::optional<std::string>(int)> act, int attempts, double seconds, size_t noted, const std::string& how, const std::function<bool()>& cancelled = {}) {
        tab.web[kSite + "/m"] = {kLogin};
        AttendedBrowser browser(asks(person(), attempts, seconds), std::make_unique<Helper>(std::move(act)), tab.connect());
        try {
            browser.capture(kSite + "/m", 1 << 20, 5, anywhere, &moves, cancelled);
            CHECK(false);
        } catch (const CaptureRefused& e) {
            CHECK_EQ(e.helped.size(), noted);
            CHECK_EQ(e.helped.back().str("action"), how);
            CHECK(e.bytes_read >= static_cast<long long>(noted * kLogin.size()));
            return e.code();
        }
        return std::string();
    };
    CHECK_EQ(ends([](int) { return "decline"; }, 2, 5, 1, "decline"), std::string("login_wall"));
    CHECK_EQ(ends([](int) { return std::nullopt; }, 2, 0.05, 1, "timeout"), std::string("login_wall"));
    CHECK_EQ(ends([](int) { return "resume"; }, 2, 5, 2, "resume"), std::string("login_wall"));  // still there after both tries
    CHECK_EQ(ends([](int) -> std::optional<std::string> { throw std::runtime_error("no terminal"); }, 1, 5, 1, "assistance_failed"), std::string("source_session_unavailable"));
    bool waiting = false;
    CHECK_EQ(ends([&](int) { waiting = true; return std::nullopt; }, 1, 5, 1, "cancelled", [&] { return waiting; }), std::string("fetch_failed"));
    // A check that no rule lets the person be asked about is recorded as it is.
    tab.web[kSite + "/m"] = {"<div data-paywall=\"true\">x</div>"};
    CHECK(holds(refused([&] { look(tab, asks(person()), kSite + "/m", moves, std::make_unique<Helper>([](int) { return "resume"; })); }), "paywall"));
}

TEST(a_browser_that_does_not_prove_tor_reads_nothing) {
    FakeTab tab;
    const std::string probe = "https://check.torproject.org/api/ip";
    tab.web = {{kSite + "/a", {"<p>A</p>"}}, {probe, {"{\"IsTor\":true,\"IP\":\"185.220.101.4\"}", "application/json"}}};
    auto policy = person();
    policy.set("declared_route", "tor");
    policy.set("origins", json::Array{origin(kSite, {"/"}), origin("https://check.torproject.org", {"/api/ip"})});
    policy.set("tor_verification", fields({{"schema", "ghimera.browser-tor/1"}, {"proxy_url", "socks5://127.0.0.1:9150"}, {"probe_url", probe}, {"max_probe_bytes", 500},
                                          {"required_resolver_rule", "MAP * ~NOTFOUND, EXCLUDE 127.0.0.1"}}));
    Moves moves;
    const auto seen = look(tab, policy, kSite + "/a", moves);
    CHECK_EQ(seen.evidence.str("route_verification"), std::string("native_proxy_and_tor_probe"));
    CHECK_EQ(join(moves.urls, " "), probe + " " + kSite + "/a");
    const auto fails = [&] {
        tab.contacted.clear();
        const auto said = refused([&] { look(tab, policy, kSite + "/a", moves); });
        CHECK(std::find(tab.contacted.begin(), tab.contacted.end(), kSite + "/a") == tab.contacted.end());
        return said;
    };
    const auto good = tab.switches;
    for (const char* bad : {"--no-proxy-server", "--proxy-pac-url=http://x", "--proxy-server=socks5://127.0.0.1:9150", "--ignore-certificate-errors"}) {
        tab.switches.push_back(bad);
        CHECK(holds(fails(), "tor_unavailable"));
        CHECK(tab.contacted.empty());
        tab.switches = good;
    }
    tab.switches.pop_back();  // names would be looked up here
    CHECK(holds(fails(), "Tor alone"));
    tab.switches = good;
    tab.from_cache = true;
    CHECK(holds(fails(), "did not come over the network"));
    tab.from_cache = false;
    tab.web[probe].body = "{\"IsTor\":false,\"IP\":\"185.220.101.4\"}";
    CHECK(holds(fails(), "does not say that this is Tor"));
    tab.web[probe].body = "{\"IsTor\":true,\"IP\":\"10.0.0.1\"}";
    CHECK(holds(fails(), "does not say that this is Tor"));
}

TEST(the_example_browser_files_are_read_as_they_stand) {
    const auto root = std::filesystem::path(kFixtures).parent_path().parent_path().parent_path() / "examples";
    const auto own = toml_to_json(read_file(root / "native-sealed-browser.toml"));
    CHECK_EQ(browser::sealed_policy(*own.find("browser")).str("engine"), std::string("devtools"));
    CHECK(holds(refused([&] { open_sealed_browser(root / "native-sealed-browser.toml"); }), "not a program"));  // its paths are for the owner to fill in
    const auto dir = temp_dir();
    const auto text = replace_all(read_file(root / "native-attended-browser.toml"), "/srv/ghimera/assistance", dir + "/ask");
    write_file_atomic(dir + "/person.toml", text);
    const auto browser = open_attended_browser(dir + "/person.toml");
    CHECK(browser->guarded());
    const std::string wait = R"(
[[page_ready]]
url = "https://publisher.example/report"
element_id = "report-body"
timeout_seconds = 2.0
)";
    const auto load = [&](const std::string& config) {
        write_file_atomic(dir + "/ready.toml", text + config);
        return open_attended_browser(dir + "/ready.toml");
    };
    CHECK(load(wait)->guarded());
    CHECK_THROWS(load(wait + wait));
    CHECK_THROWS(load(wait + "unknown = true\n"));
    CHECK_THROWS(load(replace_all(wait, "publisher.example", "other.example")));
    CHECK_THROWS(load(replace_all(wait, "/report", "/report?token=test")));
    CHECK_THROWS(load(replace_all(wait, "report-body", "")));
    CHECK_THROWS(load(replace_all(wait, "2.0", "31.0")));
    CHECK_THROWS(load(replace_all(wait, "2.0", "0.0")));
    write_file_atomic(dir + "/none.toml", replace_all(text, "assistance_reasons = [\"login_wall\", \"challenge_not_solved\", \"paywall\"]\nmax_assistance_attempts = 2", "assistance_reasons = []\nmax_assistance_attempts = 0"));
    CHECK(holds(refused([&] { open_attended_browser(dir + "/none.toml"); }), "names none"));
}

// ── asking the person ──

namespace {
Value request_for_help(double deadline) {
    return record::read("BrowserAssistanceRequest", fields({{"schema", "ghimera.browser-assistance/1"}, {"capture_id", "c1"}, {"attempt", 1}, {"request_url", kSite + "/m"},
        {"final_url", "https://user:pw@site.test/login?token=secret#x"}, {"session_id", "desk"}, {"target_id", "TAB1"}, {"policy_digest", std::string(64, 'a')}, {"reason", "login_wall"},
        {"observed_dom_sha256", std::string(64, 'b')}, {"observed_dom_bytes", 5}, {"deadline_unix_seconds", deadline}}));
}
}  // namespace

TEST(a_person_answers_at_the_terminal_for_exactly_one_request) {
    int far = -1, near = -1;
    CHECK_EQ(::openpty(&far, &near, nullptr, nullptr, nullptr), 0);
    const auto table = fields({{"schema", "ghimera.terminal-assistance/1"}, {"max_response_bytes", 80}, {"max_response_attempts", 2}});
    const auto helper = terminal_assistant(table, near, near);
    const auto request = request_for_help(now_seconds() + 60);
    const auto digest = record::digest(request);
    helper->ask(request);
    std::string shown(4096, '\0');
    shown.resize(static_cast<size_t>(::read(far, shown.data(), shown.size())));
    CHECK(holds(shown, "\"source\": \"https://site.test/login\""));
    CHECK(!holds(shown, "secret") && !holds(shown, "pw@"));
    CHECK(holds(shown, "resume " + digest));
    CHECK(!helper->answer());
    const auto type = [&, far = far](const std::string& text) {
        CHECK_EQ(::write(far, text.data(), text.size()), static_cast<ssize_t>(text.size()));
        ::usleep(20000);
    };
    type("resume " + std::string(64, '0') + "\n");
    CHECK(!helper->answer());  // an answer to another request
    type("resume " + digest + "\n");
    CHECK_EQ(helper->answer().value_or(""), std::string("resume"));
    helper->ask(request);
    type("no\n");
    CHECK(!helper->answer());
    type("no\n");
    CHECK(holds(refused([&] { helper->answer(); }), "max_response_attempts"));
    helper->ask(request);
    type(std::string(90, 'x') + "\n");
    CHECK(holds(refused([&] { helper->answer(); }), "max_response_bytes"));
    CHECK(holds(refused([&] { terminal_assistant(table, ::open("/dev/null", O_RDONLY | O_CLOEXEC), near); }), "terminal"));
    ::close(far);
    ::close(near);
}

TEST(a_collector_without_a_terminal_asks_through_a_directory) {
    const auto dir = temp_dir() + "/ask";
    const auto helper = open_assistant(fields({{"schema", "ghimera.assistance-directory/1"}, {"directory", dir}}));
    const auto say = [&](std::vector<std::string> arguments, int expected = 0) {
        std::ostringstream out, err;
        arguments.insert(arguments.begin(), {"--dir", dir});
        CHECK_EQ(assistance_command(arguments, out, err), expected);
        return out.str() + err.str();
    };
    CHECK_EQ(say({}), std::string());
    const auto request = request_for_help(now_seconds() + 60);
    const auto digest = record::digest(request);
    helper->ask(request);
    CHECK(!helper->answer());
    const auto listed = json::parse(say({}));
    CHECK_EQ(listed.str("source"), std::string("https://site.test/login"));
    CHECK_EQ(listed.str("state"), std::string("waiting"));
    CHECK(holds(say({"--resume", std::string(64, '0')}, 2), "no such request"));
    CHECK(holds(say({"--resume", "../../etc/passwd"}, 2), "no such request"));
    CHECK_EQ(say({"--resume", digest}), std::string("resume sent\n"));
    CHECK_EQ(helper->answer().value_or(""), std::string("resume"));
    helper->ended(true);
    CHECK_EQ(say({}), std::string());
    // Too late for its page, an answer still ends the pause for the site: once, and only a "resume".
    const auto late = [&](const char* action) {
        const auto missed = request_for_help(now_seconds() - 1);
        helper->ask(missed);
        helper->ended(false);
        CHECK(!helper->cleared("site.test"));
        CHECK_EQ(json::parse(say({})).str("state"), std::string("missed"));
        say({action, record::digest(missed)});
        CHECK(!helper->cleared("other.test"));
        return helper->cleared("site.test");
    };
    CHECK(late("--resume"));
    CHECK(!helper->cleared("site.test"));
    CHECK(!late("--decline"));
    CHECK(say({"--resume"}, 2).find("--dir DIR") != std::string::npos);
}

// ── a run through the person's browser ──

TEST(a_watch_reads_through_the_persons_browser_and_its_log_can_be_checked) {
    Desk d;
    FakeTab tab;
    tab.web = {{kSite + "/a", {"", "", 302, kSite + "/b", ""}}, {kSite + "/b", {article("Seen", "In their own tab.")}}, {kSite + "/c", {"", "", 302, kSite + "/closed/c", ""}},
               {kSite + "/d", {"", "", 302, "https://files.test/d", ""}}};
    auto policy = person();
    policy.set("origins", json::Array{origin(kSite, {"/"}), origin("https://files.test", {"/"})});
    AttendedBrowser browser(policy, nullptr, tab.connect());
    d.options.attended = &browser;
    d.records.tables.set("human_browser", browser.policy());
    d.net.page("https://site.test/robots.txt", "User-agent: *\nDisallow: /closed/\n", "text/plain");
    const auto r = d.run("attended_browser = true\nseeds = [{ url = \"https://site.test/a\", kind = \"item\" }, { url = \"https://site.test/c\", kind = \"item\" }, { url = \"https://site.test/d\", kind = \"item\" }]\n");
    CHECK_EQ(r.items.size(), size_t(1));
    CHECK_EQ(r.items.front().str("title"), std::string("Seen"));
    const auto* record = r.items.front().find("provider_record");
    CHECK_EQ(record->find("http")->str("source"), std::string("attended_browser"));
    CHECK_EQ(record->find("attended_browser")->str("driver_version"), std::string("ghimera-devtools/1"));
    CHECK_EQ(record->find("attended_browser")->str("route"), std::string("direct"));
    CHECK(!why(r, "robots_disallowed").empty());
    CHECK(!why(r, "out_of_scope").empty());
    CHECK_EQ(join(tab.contacted, " "), kSite + "/a " + kSite + "/b " + kSite + "/c " + kSite + "/d");
    CHECK_EQ(d.net.count(kSite + "/a"), 0);
    CHECK(d.waits.size() >= 3);  // each move waited for its host's turn
    d.check_log();
    const auto log = d.log();
    CHECK_EQ(std::count_if(log.entries.begin(), log.entries.end(), [](const auto& row) { return row.has("browser_action"); }), 4L);
    std::string digest;
    for (const auto& row : log.entries) if (const auto* evidence = row.find("human_browser")) digest = sha256_hex(canonical_bytes(*evidence));
    CHECK_EQ(record->find("attended_browser")->str("evidence_sha256"), digest);  // the item names its row
    // The same log under other settings, or without a move, does not hold.
    auto config = *log.header.find("config");
    config.find("human_browser")->set("max_dom_bytes", 5000);
    CHECK(!refused([&] { browser::check_rows(config, log.rows()); }).empty());
    auto rows = log.rows();
    std::erase_if(rows, [](const auto* row) { return row->has("browser_action") && row->find("browser_action")->str("url") == kSite + "/b"; });
    CHECK(holds(refused([&] { browser::check_rows(*log.header.find("config"), rows); }), "without an entry"));
    std::ostringstream out, err;
    write_file_atomic(d.dir + "/records.toml", "schema = \"ghimera.records/1\"\n[journal]\nschema = \"chimera.run-journal-config/1\"\ndirectory = \"" + d.dir +
                                                   "/runs\"\nmax_record_bytes = 200000\nmax_journal_bytes = 10000000\nmax_summary_bytes = 1000000\nmax_records = 500\n");
    CHECK_EQ(records_command("run-log", {"--records", d.dir + "/records.toml", "--run-id", d.id}, out, err), 0);
}

TEST(a_wall_in_the_persons_browser_holds_the_site_until_they_say_it_is_dealt_with) {
    Desk d;
    FakeTab tab;
    tab.web = {{kSite + "/a", {kLogin}}};
    const auto dir = d.dir + "/ask";
    AttendedBrowser browser(asks(person(), 1, 0.05), open_assistant(fields({{"schema", "ghimera.assistance-directory/1"}, {"directory", dir}})), tab.connect());
    d.options.attended = &browser;
    d.records.tables.set("human_browser", browser.policy());
    const auto r = d.run("attended_browser = true\n" + kItem);
    CHECK(holds(why(r, "blocked"), "login_wall"));
    CHECK_EQ(r.items.size(), size_t(0));
    d.check_log();
    const auto entries = d.log().entries;
    CHECK(std::any_of(entries.begin(), entries.end(), [](const auto& row) { return row.find("human_assistance") && row.find("human_assistance")->size() == 1; }));
    tab.web[kSite + "/a"] = {article("For members", "Text.")};
    const auto contacts = tab.contacted.size();
    d.clock += 60;
    CHECK(holds(why(d.run("attended_browser = true\n" + kItem), "blocked"), "host held"));
    CHECK_EQ(tab.contacted.size(), contacts);
    std::ostringstream listed, out, err;
    CHECK_EQ(assistance_command({"--dir", dir}, listed, err), 0);
    CHECK_EQ(assistance_command({"--dir", dir, "--resume", json::parse(listed.str()).str("request_digest")}, out, err), 0);
    CHECK(holds(out.str(), "may ask site.test again"));
    d.clock += 60;
    CHECK_EQ(d.run("attended_browser = true\n" + kItem).items.size(), size_t(1));
}

TEST(a_file_from_the_persons_browser_is_an_item_like_any_other) {
    Desk d;
    FakeTab tab;
    tab.web = {{kSite + "/a", {kPdf, "application/pdf", 200, "", "attachment"}}};
    auto policy = person();
    policy.set("downloads", fields({{"schema", "ghimera.browser-downloads/1"}, {"adapter_revision", browser::kResponseStream}, {"max_file_bytes", 1000}, {"read_chunk_bytes", 100},
                                    {"navigation_content_types", json::Array{"application/pdf"}}}));
    AttendedBrowser browser(policy, nullptr, tab.connect());
    d.options.attended = &browser;
    d.records.tables.set("human_browser", browser.policy());
    const auto r = d.run("attended_browser = true\ncontent_types = [\"text/html\", \"application/pdf\"]\nseeds = [{ url = \"https://site.test/a\", kind = \"item\" }]\n");
    CHECK_EQ(why(r, "content_type_unwanted"), std::string());
    if (!r.items.empty()) {
        const auto* evidence = r.items.front().find("provider_record")->find("attended_browser");
        CHECK_EQ(evidence->str("acquisition"), std::string("browser_download"));
        CHECK_EQ(evidence->str("file_sha256"), sha256_hex(kPdf));
    } else CHECK_EQ(json::dump(r.receipt), std::string());
    d.check_log();
}

TEST(a_site_through_tor_needs_a_person_whose_browser_goes_through_tor) {
    Desk d;
    FakeTab tab;
    const std::string probe = "https://check.torproject.org/api/ip";
    tab.web = {{kSite + "/a", {article("Hidden", "Text.")}}, {probe, {"{\"IsTor\":true,\"IP\":\"185.220.101.4\"}", "application/json"}}};
    AttendedBrowser plain(person(), nullptr, tab.connect());
    d.options.attended = &plain;
    d.options.records = nullptr;
    d.options.tor_proxy = "socks5h://127.0.0.1:9050";
    const std::string site = "attended_browser = true\nroute = \"tor\"\n" + kItem, both = "\"site.test\", \"check.torproject.org\"";
    CHECK(holds(why(d.run(site), "tor_unavailable"), "declared_route"));
    CHECK(tab.contacted.empty());
    auto policy = person();
    policy.set("declared_route", "tor");
    policy.set("origins", json::Array{origin(kSite, {"/"}), origin("https://check.torproject.org", {"/api/ip"})});
    policy.set("tor_verification", fields({{"schema", "ghimera.browser-tor/1"}, {"proxy_url", "socks5://127.0.0.1:9150"}, {"probe_url", probe}, {"max_probe_bytes", 500},
                                          {"required_resolver_rule", "MAP * ~NOTFOUND, EXCLUDE 127.0.0.1"}}));
    AttendedBrowser tor(policy, nullptr, tab.connect());
    d.options.attended = &tor;
    CHECK(holds(why(d.run("attended_browser = true\n" + kItem), "tor_unavailable"), "does not say route"));
    CHECK(holds(why(d.run(site), "tor_unavailable"), "probe_url"));  // the site's hosts must name the probe too
    CHECK(tab.contacted.empty());
    const auto r = d.run(site, both);
    CHECK_EQ(r.items.size(), size_t(1));
    if (!r.items.empty()) CHECK_EQ(r.items.front().find("provider_record")->find("attended_browser")->str("route"), std::string("tor"));
    for (const auto& request : d.net.requests) CHECK_EQ(request.proxy, std::string("socks5h://127.0.0.1:9050"));  // robots.txt too
}

// ── the sealed browser ──

TEST(a_sealed_browser_gets_only_what_the_site_and_the_settings_allow) {
    const auto dir = temp_dir() + "/work";
    SealedBrowser browser(sealed(dir));
    Response page;
    page.url = page.final_url = kSite + "/a";
    page.status = 200;
    page.headers = {{"content-type", "text/html"}, {"content-security-policy", "default-src 'self'"}, {"set-cookie", "secret"}};
    std::vector<std::string> asked;
    const auto fetch = [&](const std::string& url, long long) -> std::optional<Response> {
        asked.push_back(url);
        Response r;
        r.url = r.final_url = url;
        r.status = 200;
        r.headers["content-type"] = "text/javascript";
        r.body = "file of " + url_split(url).path;
        const auto path = url_split(url).path;
        if (path == "/text.js") r.headers["content-type"] = "text/plain";
        if (path == "/none.js") return std::nullopt;
        const std::map<std::string, std::string> moved{{"/m1.js", "/m2.js"}, {"/m2.js", "/m3.js"}, {"/m3.js", "/m4.js"}, {"/out.js", "https://other.test/x.js"}, {"/ring.js", "/ring.js"}};
        if (const auto to = moved.find(path); to != moved.end()) {
            r.status = 302;
            r.body.clear();
            r.headers["location"] = to->second;
        }
        return r;
    };
    const auto scope = [](const std::string& url) { return starts_with(url, kSite + "/"); };
    const auto shows = [&](const std::string& body, double seconds = 8, const std::function<bool()>& cancelled = {}) {
        page.body = body;
        asked.clear();
        try { return record::unpack(browser.render(page, scope, fetch, 2, seconds, cancelled).str("html")); }
        catch (const GhimeraRefused& e) { return e.code() + ": " + e.detail(); }
        catch (const DevtoolsCancelled&) { return std::string("cancelled"); }
    };
    const auto file = [](const std::string& kind, const std::string& path) { return kind + " src=\"" + (starts_with(path, "http") ? path : kSite + path) + "\""; };
    CHECK(holds(shows(file("script", "/x.js") + file("fetch", "/y")), "[file of /x.js][file of /y]"));
    CHECK_EQ(asked.size(), size_t(2));
    CHECK(holds(shows(file("post", "/x") + file("image", "/x") + file("script", "https://other.test/x.js")), "[refused][refused][refused]"));
    CHECK(asked.empty());
    CHECK(holds(shows(file("script", "/text.js") + file("script", "/none.js")), "[refused][refused]"));
    CHECK(holds(shows(file("script", "/m2.js")), "[file of /m4.js]"));
    CHECK(holds(shows(file("script", "/m1.js")), "[refused]"));  // a third redirect, over max_redirects
    CHECK_EQ(join(asked, " "), kSite + "/m1.js " + kSite + "/m2.js " + kSite + "/m3.js");
    CHECK(holds(shows(file("script", "/out.js") + file("script", "/ring.js")), "[refused][refused]"));
    CHECK_EQ(asked.size(), size_t(2));
    CHECK(holds(shows(file("fetch", "/1") + file("fetch", "/2") + file("fetch", "/3") + file("fetch", "/4") + file("fetch", "/5")), "max_resources"));
    CHECK(holds(shows("MOVES"), "moved to another address"));
    CHECK(holds(shows("NOISY"), "max_diagnostic_bytes"));
    CHECK(holds(shows(std::string(10001, 'x')), "max_input_bytes"));
    CHECK(holds(shows(std::string(9960, 'x') + file("fetch", "/1")), "max_rendered_bytes"));
    CHECK_EQ(shows("x", 8, [] { return true; }), std::string("cancelled"));
    CHECK(std::filesystem::is_empty(dir));
    auto slow = sealed(dir);
    slow.set("ready_selector", "#never");
    SealedBrowser waiting(slow);
    page.body = "ENDLESS";
    CHECK(holds(refused([&] { waiting.render(page, scope, fetch, 2, 0.5); }), "not ready within"));
    CHECK(std::filesystem::is_empty(dir));
    auto small = sealed(dir);
    small.set("max_protocol_bytes", 20000);
    SealedBrowser little(small);
    page.body = std::string(9000, 'x');
    CHECK(holds(refused([&] { little.render(page, scope, fetch, 2, 5); }), "max_protocol_bytes"));
    SealedBrowser open(sealed(temp_dir() + "/shared"));
    CHECK(holds(refused([&] { open.render(page, scope, fetch, 2, 5); }), "share this machine's network"));
}

TEST(a_watch_renders_with_its_own_browser_and_no_worker) {
    Desk d;
    SealedBrowser browser(sealed(d.dir + "/work"));
    d.net.page(kSite + "/a", "<h1>Shell</h1><article>script src=\"https://site.test/app.js\" script src=\"https://site.test/closed/x.js\" script src=\"https://other.test/x.js\"</article>");
    d.net.page(kSite + "/app.js", "<p>What the script wrote.</p>", "text/javascript");
    d.net.page(kSite + "/robots.txt", "User-agent: *\nDisallow: /closed/\n", "text/plain");
    const auto site = "render_html = true\nextraction = { body = [\"body\"] }\n" + kItem;
    CHECK(!why(d.run(site), "extraction_failed").empty());  // neither a worker nor a browser
    d.options.browser = &browser;
    d.records.tables.set("browser", browser.policy());
    d.clock += 60;
    const auto r = d.run(site);
    CHECK_EQ(r.items.size(), size_t(1));
    CHECK(holds(r.items.front().str("text"), "What the script wrote."));
    const auto* render = r.items.front().find("provider_record")->find("render");
    CHECK_EQ(render->str("driver_revision"), std::string("ghimera-devtools/1"));
    CHECK_EQ(render->integer("resources"), int64_t(3));
    CHECK_EQ(render->integer("resources_refused"), int64_t(2));
    CHECK(!why(r, "robots_disallowed").empty());
    CHECK(!why(r, "browser_resource_out_of_scope").empty());
    CHECK_EQ(d.net.count(kSite + "/closed/x.js"), 0);
    d.check_log();
    const auto log = d.log();
    const auto row = std::find_if(log.entries.begin(), log.entries.end(), [](const auto& one) { return one.str("event") == "render"; });
    CHECK(row != log.entries.end() && row->find("rendered")->find("resources")->size() == 3);
    // A record that the log has no room for is named in it, and the run goes on.
    Desk small;
    small.options.browser = &browser;
    small.records.journal.max_record_bytes = 6000;
    small.net.page(kSite + "/a", article("Long", std::string(6000, 'x')));
    CHECK_EQ(small.run("render_html = true\n" + kItem).items.size(), size_t(1));
    const auto kept = small.log().entries;
    CHECK(std::any_of(kept.begin(), kept.end(), [](const auto& one) { return holds(one.str("detail"), "max_record_bytes"); }));
}

TEST(a_login_that_scripts_bring_stops_the_site_in_its_own_browser_too) {
    Desk d;
    SealedBrowser browser(sealed(d.dir + "/work"));
    d.options.browser = &browser;
    d.net.page(kSite + "/a", "<p>script src=\"https://site.test/app.js\"</p>");
    d.net.page(kSite + "/app.js", kLogin, "text/javascript");
    const auto r = d.run("render_html = true\n" + kItem);
    CHECK_EQ(r.items.size(), size_t(0));
    CHECK(holds(why(r, "blocked"), "login_wall"));
}

TEST(a_page_and_its_scripts_all_go_through_tor) {
    Desk d;
    SealedBrowser browser(sealed(d.dir + "/work"));
    d.options.browser = &browser;
    d.options.tor_proxy = "socks5h://127.0.0.1:9050";
    d.net.page(kSite + "/a", article("Tor", "script src=\"https://site.test/m.js\""));
    d.net.page(kSite + "/m.js", "", "text/javascript", 302);
    d.net.pages[kSite + "/m.js"].headers["location"] = "/n.js";
    d.net.page(kSite + "/n.js", "written", "text/javascript");
    const auto r = d.run("render_html = true\nroute = \"tor\"\n" + kItem);
    CHECK_EQ(r.items.size(), size_t(1));
    CHECK_EQ(d.net.count(kSite + "/n.js"), 1);
    CHECK_EQ(d.net.requests.size(), size_t(4));
    for (const auto& request : d.net.requests) CHECK_EQ(request.proxy, std::string("socks5h://127.0.0.1:9050"));
}

// ── the socket ──

TEST(the_browsers_socket_is_spoken_to_in_whole_messages) {
    const int listener = ::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    sockaddr_in here{};
    here.sin_family = AF_INET;
    here.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    socklen_t size = sizeof here;
    ::bind(listener, reinterpret_cast<sockaddr*>(&here), sizeof here);
    ::listen(listener, 2);
    ::getsockname(listener, reinterpret_cast<sockaddr*>(&here), &size);
    std::string heard;
    std::thread server([&] {
        for (const bool honest : {true, false}) {
            const int client = ::accept(listener, nullptr, nullptr);
            std::string request;
            char block[4096];
            while (!holds(request, "\r\n\r\n")) request.append(block, static_cast<size_t>(::recv(client, block, sizeof block, 0)));
            const auto start = request.find("Sec-WebSocket-Key: ") + 19;
            const auto text = request.substr(start, request.find("\r\n", start) - start) + (honest ? "258EAFA5-E914-47DA-95CA-C5AB0DC85B11" : "x");
            unsigned char digest[EVP_MAX_MD_SIZE];
            unsigned length = 0;
            EVP_Digest(text.data(), text.size(), digest, &length, EVP_sha1(), nullptr);
            std::string out = "HTTP/1.1 101 Switching Protocols\r\nSec-WebSocket-Accept: " + base64_encode(std::string(digest, digest + length)) + "\r\n\r\n";
            const std::string large(70000, 'z');
            out += std::string("\x01\x03one", 5) + std::string("\x89\x02hi", 4) + std::string("\x80\x03two", 5);  // a message in two parts around a ping
            out += std::string("\x81\x7f\0\0\0\0\0\x01\x11\x70", 10) + large + std::string("\x88\0", 2);
            ::send(client, out.data(), out.size(), MSG_NOSIGNAL);
            if (honest)
                while (heard.size() < 8 + 14) {  // the pong, then a message of its own
                    const auto n = ::recv(client, block, sizeof block, 0);
                    if (n <= 0) break;
                    heard.append(block, static_cast<size_t>(n));
                }
            ::close(client);
        }
    });
    const auto url = "ws://127.0.0.1:" + std::to_string(ntohs(here.sin_port)) + "/devtools/browser/x";
    {
        const auto wire = socket_wire(url, 5, 100000, {});
        CHECK_EQ(wire->receive(5).value_or(""), std::string("onetwo"));
        CHECK_EQ(wire->receive(5).value_or("").size(), size_t(70000));
        wire->send("whole message");
        CHECK(holds(refused([&] { wire->receive(5); }), "closed the connection"));
    }
    CHECK(holds(refused([&] { socket_wire(url, 5, 100000, {}); }), "no browser answers"));
    server.join();
    ::close(listener);
    const auto unmask = [](const std::string& frame) {
        std::string out;
        for (size_t i = 6; i < frame.size(); ++i) out += static_cast<char>(frame[i] ^ frame[2 + (i - 6) % 4]);
        return out;
    };
    CHECK_EQ(unmask(heard.substr(0, 8)), std::string("hi"));
    CHECK_EQ(unmask(heard.substr(8)), std::string("whole message"));
    CHECK(holds(refused([&] { socket_wire("ws://10.0.0.1:9222/x", 1, 1000, {}); }), "not on this machine"));
    CHECK(holds(refused([&] { socket_wire(url, 1, 1000, {}); }), "no browser answers"));
}
