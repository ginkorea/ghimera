// ghimera-native question: whole runs through the collector's own runner, on made-up pages.
#include <atomic>
#include <filesystem>
#include <map>
#include <sstream>

#include "credentials.hpp"
#include "fake_service.hpp"
#include "fetch.hpp"
#include "json.hpp"
#include "made_documents.hpp"
#include "pdfium.hpp"
#include "question.hpp"
#include "raster.hpp"
#include "record_shapes.hpp"
#include "record_json.hpp"
#include "testing.hpp"
#include "util.hpp"

using namespace ghn;
using namespace ghn::ai;

std::string temp_dir();

namespace {

const std::string kSite = "https://news.test/";

struct Web : Transport {
    std::map<std::string, Response> pages;
    std::vector<std::string> asked;
    std::mutex mu;
    Response get(const FetchRequest& request) override {
        std::lock_guard lock(mu);
        asked.push_back(request.url);
        Response r;
        if (const auto found = pages.find(request.url); found != pages.end()) r = found->second;
        else { r.status = 404; r.headers["content-type"] = "text/html"; }
        r.url = request.url;
        if (r.final_url.empty()) r.final_url = request.url;
        return r;
    }
    std::string impersonation(const std::string&) const override { return "none"; }
    void page(const std::string& name, const std::string& body, int status = 200, const std::string& type = "text/html; charset=utf-8", const std::string& moved = "") {
        Response r;
        r.status = status;
        r.headers["content-type"] = type;
        r.body = body;
        r.final_url = moved;
        pages[kSite + name] = r;
    }
    long count(const std::string& name) const { return std::count(asked.begin(), asked.end(), kSite + name); }
};

std::string article(const std::string& title, const std::string& text, const std::string& links = "") {
    return "<html lang='en'><head><title>" + title + "</title></head><body><nav><a href='/about'>About ports</a></nav><article><h1>" + title + "</h1><p>" + text + "</p>" + links +
           "<img src='/ports.png' alt='ports'></article></body></html>";
}

std::string recipe(const std::string& more = "", const std::string& scoring = "") {
    const std::string server = "approved_addresses = [\"127.0.0.1\"]\nallow_plaintext = true\nallow_plaintext_credentials = false\nauthorization = \"none\"\nrevision = \"r1\"\n"
                               "timeout_seconds = 5.0\nmax_request_bytes = 100000\nmax_response_bytes = 100000\nmax_header_bytes = 8192\nrequire_usage = false\nmax_input_chars = 20000\n";
    std::string text = "schema = \"chimera.config/1\"\ngrade_interval = 50\ngrade_threshold = 0.9\nsaturation_window = 50\nsaturation_min_new = 1\nmax_links_per_page = 20\n"
                       "min_link_score = 0.05\nuser_agent = \"unused\"\n" + more + "\n[models]\nschema = \"chimera.model-bindings/1\"\n";
    for (const std::string role : {"planner", "analyst", "reviewer", "judge"})
        text += "[models." + role + "]\nschema = \"chimera.model-service/1\"\nendpoint = \"http://127.0.0.1:9/v1/chat/completions\"\nmodel_id = \"" + role + "\"\nserved_model = \"" + role + "\"\n" + server +
                "max_output_tokens = 500\ntemperature = 0.0\ntop_p = 1.0\nresponse_format = \"json_object\"\n[models." + role + ".context]\nschema = \"chimera.evidence-context/1\"\n"
                "max_documents = 5\nmax_chars = 3000\nwindow_chars = 1000\nmax_windows_per_document = 3\noverlap_chars = 0\n";
    if (scoring.empty()) return text;
    text += "[scoring]\nreference_source = \"intent\"\nwindow_chars = 200\noverlap_chars = 0\nmax_windows = 3\nmax_links = 5\nmax_reference_chunks = 1\nmax_anchor_chars = 50\nkeyword_weight = 0.5\n" + scoring;
    for (const std::string encoder : {"encoder", "query_encoder"})
        text += "[scoring." + encoder + "]\nschema = \"chimera.embedding-service/1\"\nendpoint = \"http://127.0.0.1:9/v1/embeddings\"\nmodel_id = \"e\"\nserved_model = \"e\"\n" + server +
                "dimensions = 2\nrequest_dimensions = false\nmax_batch_texts = 4\nmax_text_chars = 500\ntext_prefix = \"" + (encoder == "encoder" ? "passage: " : "query: ") + "\"\n";
    return text;
}

struct Desk {
    std::string dir = temp_dir();
    Web net;
    FakeWire wire;
    std::vector<std::string> arguments;
    std::function<bool()> cancelled = [] { return false; };
    std::function<json::Value(const std::string&)> reads = [](const std::string&) { return json::Value(); };  // changes to the judge's reply for a prompt
    std::string said;
    std::atomic<double> clock = 1796808000.0;

    explicit Desk(const std::string& toml) {
        write_file_atomic(dir + "/recipe.toml", toml);
        write_file_atomic(dir + "/decisions.toml", "schema = \"ghimera.decisions/1\"\n[[decision]]\nid = \"t\"\nsources = [\"web_news\"]\nhosts = [\"news.test\"]\ndecision = \"collect\"\nrobots = \"obey\"\n");
        arguments = {dir + "/recipe.toml", "--question", "What is new at the ports?", "--start", kSite, "--decisions", dir + "/decisions.toml", "--out", dir + "/run"};
        net.page("robots.txt", "User-agent: *\nDisallow: /private\n", 200, "text/plain");
        wire.answer = [this](const FakeWire::Call& call) {
            const auto request = json::parse(call.request.body);
            if (ends_with(call.policy.endpoint, "/embeddings")) {
                json::Array data;
                for (const auto& text : request.find("input")->as_array())
                    data.push_back(fields({{"object", "embedding"}, {"index", data.size()}, {"embedding", json::Array{text.as_string().find("ports") != std::string::npos ? 1.0 : 0.1, 0.5}}}));
                return FakeWire::json(json::dump(fields({{"object", "list"}, {"model", "e"}, {"data", data}})));
            }
            auto reply = fields({{"decision", "accept"}, {"kind", "news"}, {"publisher", "unknown"}, {"language", "en"}, {"reason", "it is about ports"}, {"relevance", "direct"}});
            const auto changes = reads(request.find("messages")->as_array().back().str("content"));
            if (changes.is_object()) for (const auto& [name, value] : changes.members()) reply.set(name, value);
            return FakeWire::json(json::dump(fields({{"id", "x"}, {"model", request.str("model")},
                {"choices", json::Array{fields({{"index", 0}, {"message", fields({{"role", "assistant"}, {"content", json::dump(reply)}})}, {"finish_reason", "stop"}})}}})));
        };
    }
    int run() {
        std::ostringstream out;
        const int code = question_command(arguments, out, cancelled, {&net, &wire, [this](double seconds) { clock += seconds; }, [this] { return clock.load(); }});
        said = out.str();
        return code;
    }
    json::Value file(const std::string& name) const { return json::parse(read_file(dir + "/run/" + name)); }
    json::Array rows() const {
        json::Array out;
        std::istringstream lines(read_file(dir + "/run/ledger.jsonl"));
        for (std::string line; std::getline(lines, line);) out.push_back(json::parse(line));
        return out;
    }
    std::string refusal_of(const std::string& name) const {
        for (const auto& row : rows()) if (row.str("event") == "refusal" && row.str("url") == kSite + name) return row.str("reason") + " (" + row.str("detail") + ")";
        return "";
    }
    bool says(const std::string& words) const { return said.find(words) != std::string::npos; }
};

}  // namespace

TEST(a_question_is_followed_through_a_site_within_its_rules) {
    Desk d(recipe());
    d.net.page("", article("Harbour news", "All about the ports.", "<a href='/new-ports'>New ports</a> <a href='/private/ports'>Hidden ports</a> <a href='/gone-ports'>Old ports</a>"
        " <a href='/shut-ports'>Shut ports</a> <a href='/tail-ports'>Tail ports</a> <a href='/ports.pdf'>Ports report</a> <a href='https://elsewhere.test/ports'>Other ports</a> <a href='/moved-ports'>Moved ports</a>"));
    d.net.page("new-ports", article("New ports", "Two ports open in May.", "<a href='/deep-ports'>Deep ports</a>"));
    d.net.page("shut-ports", "<html><title>Just a moment...</title><div id='challenge-form'>Verify you are human</div></html>", 403);
    d.net.page("ports.pdf", "%PDF-1.4 ...", 200, "application/pdf");
    d.net.page("moved-ports", article("Elsewhere", "Not here."), 200, "text/html", "https://elsewhere.test/ports");
    d.reads = [](const std::string& prompt) { return prompt.find("Two ports open") == std::string::npos ? json::Value() : fields({{"relevance", "unrelated"}, {"contribution", "Two ports open."}}); };
    CHECK_EQ(d.run(), 0);
    CHECK(d.says("2 pages kept"));
    CHECK(d.says("no links were left to follow"));
    CHECK(d.says("unrelated  New ports"));  // kept all the same
    CHECK(starts_with(d.refusal_of("private/ports"), "robots_disallowed"));
    CHECK(starts_with(d.refusal_of("gone-ports"), "fetch_failed"));
    CHECK(starts_with(d.refusal_of("shut-ports"), "challenge_not_solved"));
    CHECK(starts_with(d.refusal_of("ports.pdf"), "content_type_unwanted"));
    CHECK(starts_with(d.refusal_of("moved-ports"), "out_of_scope"));
    CHECK(d.refusal_of("deep-ports").find("exceeds max_depth=1") != std::string::npos);
    CHECK_EQ(d.net.count("shut-ports"), 1L);
    CHECK_EQ(d.net.count("tail-ports"), 0L);  // the site is left alone after it blocked
    CHECK_EQ(d.net.count("private/ports"), 0L);
    CHECK_EQ(d.net.count("ports.png"), 0L);   // a picture is no link
    CHECK_EQ(d.net.count("about"), 0L);       // nor is the site's menu
    CHECK(std::none_of(d.net.asked.begin(), d.net.asked.end(), [](const auto& url) { return url.find("elsewhere") != std::string::npos; }));

    const auto receipt = d.file("receipt.json");
    CHECK_EQ(receipt.str("stop_reason"), std::string("frontier_empty"));
    CHECK_EQ(receipt.integer("accepted_documents"), 2LL);
    CHECK_EQ(receipt.integer("fetches"), 6LL);
    CHECK_EQ(receipt.integer("judge_calls"), 2LL);
    const auto rows = d.rows();
    CHECK_EQ(rows.front().str("event"), std::string("fetch"));
    CHECK_EQ(rows.back().str("event"), std::string("stop"));
    const auto page = d.file("pages/" + sha256_hex(d.net.pages[kSite + "new-ports"].body) + ".json");
    CHECK_EQ(page.str("title"), std::string("New ports"));
    CHECK(page.str("text").find("Two ports open in May.") != std::string::npos);
    CHECK_EQ(page.find("parse")->str("text_sha256"), sha256_hex(page.str("text")));
    CHECK_EQ(page.find("verdict")->str("relevance"), std::string("unrelated"));
    CHECK(!std::filesystem::exists(d.dir + "/run/work"));

    CHECK_EQ(d.run(), 2);
    CHECK(d.says("has ended already"));
}

TEST(a_questions_recipe_says_which_languages_a_page_may_be_in_and_how_sure_that_must_be) {
    const std::string told = "\n[extraction]\nlanguages = [\"en\", \"ja\"]\nlanguage_max_chars = 8000\nlanguage_min_chars = 30\nlanguage_min_confidence = 0.5\nlanguage_min_margin = 0.1\n";
    Desk d(recipe() + told);
    d.net.page("", article("\xe6\xb8\xaf ports", "\xe6\xb8\xaf\xe6\xb9\xbe\xe4\xba\x8b\xe5\x8b\x99\xe6\x89\x80\xe3\x81\xaf\xe6\x9d\xa5\xe9\x80\xb1\xe3\x81\x8b\xe3\x82\x89\xe3\x83\x95\xe3\x82\xa7\xe3\x83\xaa\xe3\x83\xbc\xe3\x81\xae\xe9\x81\x8b\xe8\x88\xaa\xe3\x82\x92\xe5\x86\x8d\xe9\x96\x8b\xe3\x81\x99\xe3\x82\x8b\xe3\x81\xa8\xe7\x99\xba\xe8\xa1\xa8\xe3\x81\x97\xe3\x81\x9f\xe3\x80\x82"));
    d.run();
    const auto page = d.file("pages/" + sha256_hex(d.net.pages[kSite].body) + ".json");
    CHECK_EQ(page.str("language"), std::string("ja"));
    const auto& parse = *page.find("parse");
    CHECK_EQ(parse.str("declared_language"), std::string("en"));
    CHECK(parse.find("language_hint_disagrees")->as_bool());
    CHECK(parse.find("language_confidence")->as_number() > 0.9);
    CHECK(parse.integer("language_sample_chars") > 30);
    Desk unknown(recipe() + "\n[extraction]\nlanguages = [\"en\", \"xx\"]\n");
    CHECK(unknown.run() != 0);
}

TEST(a_question_that_was_stopped_goes_on_without_paying_for_its_vectors_again) {
    Desk d(recipe("[research]\nmax_depth = 3\nmax_pages_per_round = 2\nsaturation_rounds = 1\n[execution]\nschema = \"ghimera.execution/1\"\nactive_sources = 1\nextraction_workers = 1\n"
                  "scoring_workers = 1\njudge_workers = 1\nsemantic_workers = 1\nvisual_workers = 1\n",
                  "schema = \"ghimera.scoring/3\"\n[scoring.run_encoding_recovery]\nschema = \"ghimera.run-encoding-recovery/1\"\nmax_result_bytes = 100000\nunknown_policy = \"hold\"\n"));
    d.net.page("", article("Harbour news", "All about the ports.", "<a href='/ports1'>ports one</a><a href='/ports2'>ports two</a>"));
    d.net.page("ports1", article("One", "The ports, first.", "<a href='/ports3'>ports three</a>"));
    d.net.page("ports2", article("Two", "The ports, second."));
    d.net.page("ports3", article("Three", "The ports, third."));
    // The machine goes down after a page's vectors have come and before the judge has read it.
    std::atomic<bool> down = false;
    int vectors = 0;
    const auto answer = d.wire.answer;
    d.wire.answer = [&](const FakeWire::Call& call) {
        if (ends_with(call.policy.endpoint, "/embeddings") && ++vectors == 4) down = true;
        return answer(call);
    };
    d.cancelled = [&] { return down.load(); };
    CHECK_EQ(d.run(), 0);
    CHECK(d.says("goes on from here"));
    CHECK(!std::filesystem::exists(d.dir + "/run/receipt.json"));
    const auto before = d.file("state.json").find("pages")->size();
    CHECK(before >= 1 && before < 4);
    const auto log = d.dir + "/run/ledger.jsonl";
    write_file_atomic(log, read_file(log) + "{\"sequence\": 99, \"ev");  // a power cut in the middle of a line

    auto other = d.arguments;
    std::swap(d.arguments[2], other[2]);
    d.arguments[2] = "Another question?";
    CHECK_EQ(d.run(), 2);
    CHECK(d.says("another question"));
    d.arguments = other;
    d.arguments[2] = "What is new at the ports?";

    down = false;
    d.cancelled = [] { return false; };
    CHECK_EQ(d.run(), 0);
    CHECK(d.says("Going on with the run"));
    CHECK(d.says("4 pages kept"));
    long long replays = 0, intents = 0, i = 0;
    std::map<std::string, int> asked;
    for (const auto& row : d.rows()) {
        CHECK_EQ(row.integer("sequence"), i++);
        replays += row.has("run_encoding_replay");
        if (const auto* intent = row.find("run_encoding_intent")) { ++intents; ++asked[intent->str("request_sha256")]; }
    }
    CHECK(replays >= 1);
    CHECK_EQ(intents, static_cast<long long>(vectors));
    for (const auto& [_, times] : asked) CHECK_EQ(times, 1);
    CHECK_EQ(d.file("receipt.json").integer("encoding_calls"), intents);
}

TEST(rounds_that_bring_nothing_new_end_a_question) {
    Desk d(recipe("[research]\nmax_depth = 9\nmax_pages_per_round = 2\nsaturation_rounds = 2\n"));
    const auto same = article("Ports", "The ports again.", "<a href='/ports1'>ports</a><a href='/ports2'>ports</a><a href='/ports3'>ports</a><a href='/ports4'>ports</a><a href='/ports5'>ports</a><a href='/ports6'>ports</a>");
    d.net.page("", article("Start", "All ports.", "<a href='/ports1'>ports</a>"));
    for (const char* name : {"ports1", "ports2", "ports3", "ports4", "ports5", "ports6"}) d.net.page(name, same);
    CHECK_EQ(d.run(), 0);
    CHECK(d.says("nothing new was turning up"));
    CHECK_EQ(d.file("receipt.json").integer("fetches"), 6LL);
}

TEST(a_question_that_cannot_start_says_why_and_asks_nothing) {
    const auto why = [](const std::string& toml, const std::function<void(Desk&)>& change = {}) {
        Desk d(toml);
        if (change) change(d);
        CHECK_EQ(d.run(), 2);
        CHECK(d.net.asked.empty() && d.wire.calls.empty());
        return d.said;
    };
    const auto has = [](const std::string& text, const std::string& part) { return text.find(part) != std::string::npos; };
    CHECK(has(why(recipe("page_budget = 5")), "page_budget"));
    CHECK(has(why(replace_all(recipe(), "grade_interval = 50\n", "")), "grade_interval"));
    CHECK(has(why("schema = \"chimera.config/1\"\ngrade_interval = 1\ngrade_threshold = 1.0\nsaturation_window = 1\nsaturation_min_new = 1\nmax_links_per_page = 1\nmin_link_score = 0.0\n"), "models"));
    CHECK(has(why(replace_all(recipe(), "authorization = \"none\"", "authorization = \"bearer\"")), "models."));
    const auto one_model = replace_all(recipe(), "model_id = \"reviewer\"", "model_id = \"analyst\"");
    CHECK(has(why(one_model), "models.reviewer"));
    CHECK_EQ(Desk(replace_all(one_model, "[models]", "[research]\nrequire_distinct_reviewer = false\n[models]")).run(), 0);
    CHECK(has(why(recipe(), [](Desk& d) { d.arguments.erase(d.arguments.begin() + 5, d.arguments.begin() + 7); }), "--decisions FILE"));
    CHECK(has(why(recipe(), [](Desk& d) { d.arguments.insert(d.arguments.end(), {"--host", "10.0.0.1"}); }), "10.0.0.1"));
    CHECK(has(why(recipe(), [](Desk& d) { d.arguments.insert(d.arguments.end(), {"--references", "x.json"}); }), "--references"));
    CHECK(has(why(recipe(), [](Desk& d) { d.arguments.push_back("--proxy"); }), "unknown option --proxy"));
    // A site no decision covers is not asked for anything either.
    Desk d(recipe());
    write_file_atomic(d.dir + "/decisions.toml", "schema = \"ghimera.decisions/1\"\n");
    CHECK_EQ(d.run(), 0);
    CHECK(d.net.asked.empty() && d.wire.calls.empty());
    CHECK(starts_with(d.refusal_of(""), "out_of_scope (terms_undecided"));
    CHECK_EQ(d.file("receipt.json").integer("fetches"), 0LL);
}

TEST(the_example_recipe_works_as_it_stands) {
    Desk d(read_file(std::string(GHN_FIXTURES) + "/../../../examples/native-question.toml"));
    d.net.page("", article("Harbour news", "All about the ports.", "<a href='/ports1'>ports one</a>"));
    d.net.page("ports1", article("One", "The ports, first."));
    const auto answer = d.wire.answer;
    d.wire.answer = [&](const FakeWire::Call& call) {
        if (!ends_with(call.policy.endpoint, "/embeddings")) return answer(call);
        json::Array data;
        for (size_t i = 0; i < json::parse(call.request.body).find("input")->size(); ++i) {
            json::Array vector(1024, 0.0);
            vector[0] = 1.0;
            vector[1 + i % 3] = 0.2;
            data.push_back(fields({{"object", "embedding"}, {"index", i}, {"embedding", vector}}));
        }
        return FakeWire::json(json::dump(fields({{"object", "list"}, {"model", "your-encoder"}, {"data", data}})));
    };
    CHECK_EQ(d.run(), 0);
    CHECK(d.says("2 pages kept"));
    const auto rows = d.rows();
    CHECK_EQ(std::count_if(rows.begin(), rows.end(), [](const auto& row) { return row.has("judgment_context"); }), 2L);
}

TEST(a_recipe_says_where_a_site_holds_its_text_and_whose_robots_rules_were_decided_on) {
    const std::string http = "[http.robots]\nmode = \"recorded_override\"\nproduct_token = \"Chimera\"\n[http.robots.decision]\ndecision_id = \"D-9\"\ndecided_by = \"the operator\"\nreason = \"public notices\"\nallowed_hosts = [\"HOST\"]\n"
                             "[extraction]\n[[extraction.profiles]]\nhost = \"news.test\"\nprofile_id = \"ports\"\nbody = \"div.story\"\ntitle = \"p.head\"\n";
    const auto page = "<html lang='en'><body><p class='head'>The real title</p><div>menu menu</div><div class='story'>What the ports said to ports and ships.</div></body></html>";
    for (const std::string host : {"news.test", "other.test"}) {
        Desk d(recipe(replace_all(http, "HOST", host)));
        d.net.page("", article("Start", "All about ports.", "<a href='/private/ports'>ports in private</a>"));
        d.net.page("private/ports", page);
        d.run();
        CHECK_EQ(d.net.count("private/ports"), host == "news.test" ? 1L : 0L);
        if (host != "news.test") continue;
        json::Array notes;
        for (const auto& row : d.rows()) if (row.str("event") == "policy") notes.push_back(row.str("reason"));
        CHECK(!notes.empty() && notes.back().as_string() == "robots_override:D-9:the operator:public notices");
        const auto kept = d.file("pages/" + sha256_hex(page) + ".json");
        CHECK_EQ(kept.str("title") + "|" + kept.str("text"), "The real title|What the ports said to ports and ships.");
    }
}

TEST(a_question_brings_its_session_from_a_file_and_says_what_it_lacks) {
    ::setenv("GHN_TEST_SESSION", "secret-1", 1);
    const std::shared_ptr<void> undo(nullptr, [](void*) { ::unsetenv("GHN_TEST_SESSION"), bind_credentials({}); });
    Desk d(recipe("[[source_sessions]]\nschema = \"chimera.source-session/1\"\nsession_id = \"members\"\norigin = \"https://news.test\"\npath_prefixes = [\"/in\"]\nheader_names = [\"authorization\"]\nallow_http = false\n"));
    d.net.page("", article("Ports today", "What is new at the ports today is told here at some length.", "<a href='/in/ports'>ports for members</a>"));
    d.net.page("in/ports", article("Ports inside", "What members read about the ports is told here at some length."));
    CHECK_EQ(d.run(), 2);
    CHECK(d.says("members"));
    write_file_atomic(d.dir + "/credentials.json", R"({"schema": "chimera.command-credentials/1", "completions": [], "sources": [{"session_id": "members", "headers": [{"name": "authorization", "environment_variable": "GHN_TEST_SESSION"}]}]})");
    d.arguments.insert(d.arguments.end(), {"--credentials", d.dir + "/credentials.json"});
    CHECK_EQ(d.run(), 0);
    long long with = 0;
    for (const auto& row : d.rows()) {
        CHECK(json::dump(row).find("secret-1") == std::string::npos);
        with += record::given(row, "source_session") && row.str("url") == kSite + "in/ports";
    }
    CHECK_EQ(with, 1LL);
    d.arguments[8] = d.dir + "/second";
    write_file_atomic(d.dir + "/assistance.toml", "[human_assistance]\nschema = \"ghimera.terminal-assistance/1\"\nmax_response_bytes = 100\nmax_response_attempts = 2\n");
    d.arguments.insert(d.arguments.end(), {"--assistance", d.dir + "/assistance.toml"});
    CHECK_EQ(d.run(), 2);
    CHECK(d.says("needs [human_browser]"));
}

namespace {
std::string table(const std::string& name, const std::string& body) {  // a recipe's table and the tables in it
    std::string out = "[" + name + "]\n";
    std::istringstream lines(body);
    for (std::string line; std::getline(lines, line);) out += (starts_with(line, "[") && !starts_with(line, "[[") ? "[" + name + "." + line.substr(1) : line) + "\n";
    return out;
}
}  // namespace

TEST(a_question_reads_documents_scanned_pages_and_files_of_ones_own) {
    if (skipped(kBwrap, "bubblewrap") || skipped(kPdfium, "PDFium")) return;
    const auto own = temp_dir();
    const auto mine = pdf({at(50, 700, "My own notes on the ports.")});
    write_file_atomic(own + "/notes.pdf", mine);
    const std::string renderer = "schema = \"ghimera.page-render/1\"\nworker_python = \"/unused\"\nwork_directory = \"/unused\"\nrenderer_package_version = \"ghimera-native/1\"\nimage_package_version = \"ghimera-native/1\"\nscale = 1.0\n"
        "max_input_bytes = 1000000\nmax_pages = 5\nmax_pixels_per_page = 1000000\nmax_image_bytes = 1000000\nmax_total_image_bytes = 3000000\nmax_workers = 1\ntimeout_seconds = 20.0\ncleanup_timeout_seconds = 1.0\nmax_output_bytes = 5000000\nmax_diagnostic_bytes = 1000\n";
    auto role = recipe();
    role = role.substr(role.find("[models.judge]\n") + 15);
    const auto model = [&](const std::string& name, const std::string& id) {
        auto text = "[" + name + "]\n" + role;
        for (const auto& [from, to] : {std::pair<std::string, std::string>{"\"judge\"", "\"" + id + "\""}, {"\"judge\"", "\"" + id + "\""}, {"[models.judge.context]", "[" + name + ".context]"}}) text.replace(text.find(from), from.size(), to);
        return text;
    };
    const std::string scans = "schema = \"ghimera.pdf-transcription/1\"\nmode = \"native_refused\"\nlanguage_hint = \"en\"\nmax_document_text_chars = 1000\n[pages]\nschema = \"ghimera.page-transcription/1\"\nlanguages = [\"en\"]\nmax_lines = 10\n"
        "max_text_chars = 500\nmax_uncertain_regions = 2\nmax_concurrent_pages = 1\n[pages.renderer]\n" + renderer + model("pages.transcriber", "scribe") + model("pages.reviewer", "proof");
    Desk d(recipe() + table("pdf_transcription", scans) + "[local_inputs]\nschema = \"ghimera.local-inputs/1\"\nallowed_roots = [\"" + own + "\"]\nmax_input_bytes = 100000\n");
    const auto judge = d.wire.answer;
    d.wire.answer = [&](const FakeWire::Call& call) {
        const auto request = json::parse(call.request.body);
        if (request.str("model") != "scribe" && request.str("model") != "proof") return judge(call);
        const auto prompt = request.find("messages")->as_array()[0].find("content")->as_array()[0].str("text");
        const auto asked = json::parse(prompt.substr(prompt.rfind('\n', prompt.size() - 2) + 1));
        auto reply = fields({{"image_sha256", asked.str("image_sha256")}});
        if (request.str("model") == "scribe") { reply.set("lines", json::Array{"A scanned page about ports"}); reply.set("uncertain_regions", json::Array{}); }
        else { reply.set("proposal_sha256", asked.str("proposal_sha256")); reply.set("accepted_line_indices", json::Array{0}); reply.set("uncertain_line_indices", json::Array{}); reply.set("omitted_regions", json::Array{}); }
        return FakeWire::json(json::dump(fields({{"id", "x"}, {"model", request.str("model")}, {"choices", json::Array{fields({{"index", 0}, {"message", fields({{"role", "assistant"}, {"content", json::dump(reply)}})}, {"finish_reason", "stop"}})}}})));
    };
    d.net.page("", article("Ports today", "What is new at the ports today is told here at some length.", "<a href='/plan.pdf'>ports plan</a> <a href='/scan.pdf'>ports scan</a>"));
    d.net.page("plan.pdf", pdf({at(50, 700, "Ports plan", 20) + at(50, 660, "Dredging starts in May, see https://news.test/more for ports.")}), 200, "application/pdf");
    d.net.page("scan.pdf", pdf({"10 10 100 100 re f"}), 200, "application/pdf");
    d.net.page("more", article("More on ports", "There is more to say about the ports than fits on one page."));
    write_file_atomic(d.dir + "/documents.toml", "schema = \"ghimera.native-documents/1\"\nbubblewrap = \"" + kBwrap + "\"\nwork_directory = \"" + temp_dir() + "/helpers\"\npdfium_library = \"" + kPdfium + "\"\n");
    write_file_atomic(d.dir + "/mine.toml", "schema = \"ghimera.local-documents/1\"\n[[document]]\npath = \"" + own + "/notes.pdf\"\nsha256 = \"" + sha256_hex(mine) + "\"\ncontent_type = \"application/pdf\"\n");
    d.arguments.insert(d.arguments.end(), {"--depth", "3", "--local-documents", d.dir + "/mine.toml"});
    CHECK_EQ(d.run(), 2);
    CHECK(d.says("needs --documents FILE"));
    d.arguments.insert(d.arguments.end(), {"--documents", d.dir + "/documents.toml"});
    CHECK_EQ(d.run(), 0);
    std::map<std::string, json::Value> kept;
    for (const auto& entry : std::filesystem::directory_iterator(d.dir + "/run/pages"))
        if (entry.path().extension() == ".json") { auto one = json::parse(read_file(entry.path().string())); kept[one.str("url")] = one; }
    CHECK_EQ(kept.size(), 5u);
    CHECK_EQ(kept[kSite + "plan.pdf"].str("text"), std::string("## Ports plan\n\nDredging starts in May, see https://news.test/more for ports."));
    CHECK_EQ(kept[kSite + "plan.pdf"].str("parsed_as"), std::string("document_parse"));
    CHECK(kept.contains(kSite + "more"));  // a link that only the PDF has
    const auto& scan = kept[kSite + "scan.pdf"];
    CHECK_EQ(scan.str("text"), std::string("A scanned page about ports"));
    CHECK_EQ(scan.find("about")->find("extracted")->find("pdf_transcription")->str("source_sha256"), scan.str("sha256"));
    CHECK_EQ(kept["urn:ghimera:local:" + sha256_hex(mine)].str("text"), std::string("My own notes on the ports."));
    long long opened = 0;
    for (const auto& row : d.rows()) {
        CHECK(json::dump(row).find(own) == std::string::npos);  // the file's place is never written down
        opened += row.str("event") == "local_input" && row.find("local_input")->str("sha256") == sha256_hex(mine);
    }
    CHECK_EQ(opened, 1);
}

TEST(a_question_that_was_stopped_keeps_what_was_read_in_pictures) {
    if (skipped(kBwrap, "bubblewrap") || skipped(kPdfium, "PDFium") || skipped(kTesseract, "Tesseract")) return;
    Desk d(recipe() + "[visuals]\nschema = \"ghimera.visual/1\"\nmax_candidates_per_page = 10\nmax_images_per_page = 3\nmax_image_bytes = 1000000\nmax_pixels = 1000000\nmin_width = 20\nmin_height = 20\nmax_ocr_chars = 1000\nmax_ocr_spans = 100\n"
           "min_word_confidence = 30.0\nexcluded_tokens = [\"logo\"]\ncandidate_terms = [\"chart\"]\nallowed_hosts = [\"cdn.test\"]\nimage_types = [\"image/png\"]\ntesseract = \"" + kTesseract + "\"\ntessdata_directory = \"" + kTessdata + "\"\nlanguages = [\"eng\"]\n"
           "fallback_languages = [\"eng\"]\nworker_python = \"/unused\"\nwork_directory = \"/unused\"\nmax_workers = 1\ntimeout_seconds = 20.0\ncleanup_timeout_seconds = 1.0\nmax_output_bytes = 1000000\nmax_diagnostic_bytes = 1000\npage_segmentation = 11\ncpu_threads = 1\n");
    const docs::Pdfium library(kPdfium);
    const auto chart = docs::png(docs::Pdf(library, pdf({at(60, 700, "PORT CAPACITY 42", 40)})).draw(0, 1, 10000000));
    d.net.page("", article("Ports today", "What is new at the ports today is told here at some length.", "<img src='/chart.png' alt='Port chart'><img src='https://cdn.test/chart.png'><a href='/next'>ports next</a>"));
    d.net.page("next", article("Ports next", "What comes next at the ports is told here at some length too."));
    d.net.page("moved.png", chart, 200, "image/png");
    d.net.page("chart.png", "", 302, "image/png");
    d.net.pages[kSite + "chart.png"].headers["location"] = "/moved.png";
    write_file_atomic(d.dir + "/documents.toml", "schema = \"ghimera.native-documents/1\"\nbubblewrap = \"" + kBwrap + "\"\nwork_directory = \"" + temp_dir() + "/helpers\"\npdfium_library = \"" + kPdfium + "\"\ntesseract_library = \"" + kTesseract +
                      "\"\ntessdata_directory = \"" + kTessdata + "\"\ntesseract_languages = [\"eng\"]\n");
    d.arguments.insert(d.arguments.end(), {"--documents", d.dir + "/documents.toml"});
    d.cancelled = [&] { return d.net.count("next") > 0; };
    CHECK_EQ(d.run(), 0);
    CHECK(d.says("Stopped."));
    d.cancelled = [] { return false; };
    CHECK_EQ(d.run(), 0);
    const auto page = d.file("pages/" + sha256_hex(d.net.pages[kSite].body) + ".json");
    const auto& pictures = page.find("about")->find("images")->as_array();
    CHECK_EQ(pictures.size(), 1u);
    const auto& picture = pictures[0];
    CHECK_EQ(picture.str("final_url") + " " + picture.str("sha256"), kSite + "moved.png " + sha256_hex(chart));
    CHECK_EQ(d.net.count("moved.png"), 1);
    // No decision covers the other host, so its picture was not asked for.
    CHECK(std::none_of(d.net.asked.begin(), d.net.asked.end(), [](const auto& url) { return starts_with(url, "https://cdn.test/chart"); }));
    bool told = false;
    for (const auto& row : d.rows()) told |= row.str("reason") == "visual_refused:no_image_retained" && row.str("url") == "https://cdn.test/chart.png";
    CHECK(told);
}
