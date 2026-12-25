// Reading what was fetched: zone names, files that are no page, every CSS selector, the second
// reader, fields found again after a redesign, copies, and the pictures of a page.
#include <algorithm>
#include <array>
#include <map>
#include <sstream>

#include "copies.hpp"
#include "dates.hpp"
#include "fetch.hpp"
#include "html.hpp"
#include "item.hpp"
#include "media.hpp"
#include "pace.hpp"
#include "pictures.hpp"
#include "policy.hpp"
#include "publisher.hpp"
#include "reading.hpp"
#include "runner.hpp"
#include "spec.hpp"
#include "state.hpp"
#include "testing.hpp"
#include "util.hpp"
#include "worker.hpp"

using namespace ghn;

std::string temp_dir();

namespace {

struct Pages : Transport {
    std::map<std::string, Response> held;
    std::vector<std::string> asked;
    Response get(const FetchRequest& req) override {
        asked.push_back(req.url);
        Response r;
        if (auto it = held.find(req.url); it != held.end()) r = it->second;
        else { r.status = 404; r.headers["content-type"] = "text/html"; }
        r.url = r.final_url = req.url;
        return r;
    }
    std::string impersonation(const std::string&) const override { return "none"; }
    void page(const std::string& path, const std::string& body, const std::string& type = "text/html; charset=utf-8") {
        Response r;
        r.status = 200;
        r.headers["content-type"] = type;
        r.body = body;
        held["https://site.test" + path] = r;
    }
    long count(const std::string& path) const { return std::count(asked.begin(), asked.end(), "https://site.test" + path); }
};

struct Desk {
    std::string dir = temp_dir();
    double clock = 1796808000.0;  // 2026-12-09T09:20:00Z
    State state{dir + "/state", true};
    Pacer pacer{state, 4, [this] { return clock; }, [this](double s) { clock += s; }, 11, 1e9};
    Decisions decisions;
    Pages net;
    RunnerOptions options;
    Desk() {
        decisions.load_toml("schema = \"ghimera.decisions/1\"\n[[decision]]\nid = \"test.read\"\nsources = [\"outlet_fetch\", \"web_news\"]\n"
                            "hosts = [\"site.test\"]\ndecision = \"collect\"\nrobots = \"obey\"\n");
        net.held["https://site.test/robots.txt"].status = 404;
        options.egress = "node";
        options.robots = std::make_shared<RobotsCache>();
    }
    RunResult run(const Spec& spec) {
        Runner runner(net, state, pacer, decisions, options);
        auto result = runner.run(spec, utc_stamp(clock));
        for (const auto& item : result.items) check_item(item);
        clock += 86400;
        return result;
    }
};

const std::string kList = "seeds = [{ url = \"https://site.test/\", kind = \"list\" }]\nfollow = ['/news/']\n";

Spec watch(const std::string& site, const std::string& top = "", const std::string& schema = "ghimera.watch/2") {
    return load_spec_toml("schema = \"" + schema + "\"\nwatch_id = \"read\"\ntitle = \"Read\"\nrecord_source = \"outlet_fetch\"\n"
                          "schedule = \"0 * * * *\"\n" + top + "[[sites]]\nsite_id = \"s\"\nhosts = [\"site.test\"]\n" + site);
}

std::string refusal(const std::function<void()>& load) {
    try { load(); } catch (const SpecError& e) { return e.what(); }
    return "";
}

std::string refused(const RunResult& r, const std::string& reason) {
    for (const auto& x : r.receipt.find("refusals")->as_array()) if (x.str("reason") == reason) return x.str("detail", "yes");
    return "";
}

std::string article(const std::string& title, const std::string& body) {
    return "<html><head><title>" + title + "</title></head><body><article>" + body + "</article></body></html>";
}

std::string repeated(const std::string& text, int times) {
    std::string out;
    for (int i = 0; i < times; ++i) out += text;
    return out;
}

const std::string kEnglish = repeated("The port authority published a report about maritime infrastructure. "
                                      "It describes terminal construction, shipping capacity and logistics investment. ", 8);
// The ids of what a selector picks, in page order.
std::string picked(const std::string& html, const std::string& selector) {
    CHECK_EQ(check_selector(selector), std::string(""));
    HtmlDoc doc(html);
    std::string out;
    for (const auto& hit : doc.select(selector)) out += (out.empty() ? "" : " ") + attr(hit.node, "id");
    return out;
}

}  // namespace

TEST(named_zones_in_mail_dates_are_read) {
    const auto iso = [](const std::string& text) { const auto d = parse_date(text, "Asia/Tokyo"); return d ? d->iso : ""; };
    CHECK_EQ(iso("Wed, 09 Dec 2026 09:50:30 EST"), std::string("2026-12-09T09:50:30-05:00"));
    const std::vector<std::pair<std::string, std::string>> zones{
        {"AST", "-04:00"}, {"ADT", "-03:00"}, {"EST", "-05:00"}, {"EDT", "-04:00"}, {"CST", "-06:00"}, {"CDT", "-05:00"},
        {"MST", "-07:00"}, {"MDT", "-06:00"}, {"PST", "-08:00"}, {"PDT", "-07:00"}, {"pst", "-08:00"}, {"gmt", "+00:00"}};
    for (const auto& [zone, offset] : zones) CHECK_EQ(iso("Wed, 09 Dec 2026 09:50 " + zone), "2026-12-09T09:50:00" + offset);
    CHECK_EQ(parse_date("Wed, 09 Dec 2026 09:50:30 EST", "Asia/Tokyo")->epoch, 1796827830.0);
    // A zone Python does not know is read in the site's own zone, as before.
    CHECK_EQ(iso("Wed, 09 Dec 2026 09:50:30 JST"), std::string("2026-12-09T09:50:30+09:00"));
    CHECK_EQ(iso("Wed, 09 Dec 2026 09:50:30 ESTONIA"), std::string("2026-12-09T09:50:30+09:00"));
    CHECK_EQ(iso("Wed, 09 Dec 2026 09:50:30 +0100"), std::string("2026-12-09T09:50:30+01:00"));
    CHECK_EQ(publisher_date("Wed, 09 Dec 2026 09:50:30 EST")->iso, std::string("2026-12-09T09:50:30-05:00"));
}

TEST(a_file_that_is_no_page_never_becomes_text) {
    Desk d;
    std::string noise;
    for (int i = 0; i < 4000; ++i) noise += static_cast<char>((i * 7919 + i / 3) % 256);
    const std::string docx = std::string("PK\x03\x04", 4) + noise + "word/document.xml" + noise;
    d.net.page("/", "<a href='/news/a.docx'>Notice of the port works</a><a href='/news/b'>b</a><a href='/news/c'>c</a><a href='/news/d'>d</a>");
    d.net.page("/news/a.docx", docx, "application/vnd.openxmlformats-officedocument.wordprocessingml.document");
    d.net.page("/news/b", noise, "application/octet-stream");
    d.net.page("/news/c", "\xD0\xCF\x11\xE0\xA1\xB1\x1A\xE1" + noise, "text/html");
    d.net.page("/news/d", article("Kept", "A page with one stray \x01 byte is still a page."), "application/octet-stream");
    auto r = d.run(watch(kList));
    CHECK_EQ(r.items.size(), size_t(1));
    CHECK_EQ(r.items.front().str("title"), std::string("Kept"));
    CHECK(refused(r, "binary_document").find("a Word document (.docx), not a page; document_config_sha256") != std::string::npos);
    r = d.run(watch(kList));
    CHECK(r.items.empty());
    CHECK_EQ(d.net.count("/news/a.docx"), 1L);  // remembered, not downloaded on every run
    d.net.page("/news/b", article("Now a page", "Words."));
    r = d.run(watch(kList + "revisit_after_seconds = [60]\n"));
    CHECK_EQ(r.items.size(), size_t(1));
    CHECK_EQ(r.items.front().integer("version"), int64_t(1));

    CHECK_EQ(binary_kind("  %PDF-1.7", "text/html"), std::string("a PDF"));
    CHECK_EQ(binary_kind(std::string("PK\x03\x04", 4) + "xl/workbook.xml", ""), std::string("an Excel workbook (.xlsx)"));
    CHECK_EQ(binary_kind("{\\rtf1 text}", "text/plain"), std::string("a rich text file (.rtf)"));
    CHECK_EQ(binary_kind(repeated("\x0E#A\x0F ", 50), "text/html; charset=iso-2022-kr"), std::string(""));

    // A publisher watch refuses it too, and finds copies as other watches do.
    Desk p;
    p.net.page("/news/a.docx", docx, "application/octet-stream");
    p.net.page("/news/1", article("Report", "<p>" + kEnglish + "</p>"));
    p.net.page("/news/2", article("Reprint", "<p>" + kEnglish + "</p>"));
    const auto item = [](const char* path) { return "{ url = \"https://site.test/news/" + std::string(path) + "\", kind = \"item\" }"; };
    r = p.run(load_spec_toml("schema = \"ghimera.watch/2\"\nwatch_id = \"p\"\ntitle = \"P\"\nrecord_source = \"web_news\"\nschedule = \"0 * * * *\"\n"
        "publisher_articles = true\n[duplicates]\ncopies = \"mark\"\n[[sites]]\nsite_id = \"p\"\nhosts = [\"site.test\"]\nterms_decision = \"test.read\"\n"
        "seeds = [" + item("a.docx") + ", " + item("1") + ", " + item("2") + "]\n"));
    CHECK(refused(r, "extraction_failed").find("a Word document (.docx)") != std::string::npos);
    CHECK_EQ(r.items.size(), size_t(2));
    CHECK_EQ(r.items.back().find("provider_record")->find("duplicates")->str("reason"), std::string("normalized_text"));
    for (const std::string& text : {std::string("\x82\xB1\x82\xF1\x82\xC9\x82\xBF\x82\xCD"), std::string("\x1B$B$3\x1B(B"),
                                    std::string("<html>a\x0B b\x01</html>"), std::string(), std::string("PKU news")})
        CHECK_EQ(binary_kind(text, "text/html"), std::string(""));
    CHECK_EQ(binary_kind(std::string("<\0p\0>\0", 6), "text/html; charset=UTF-16LE"), std::string(""));
}

TEST(every_css_selector_the_python_reader_takes) {
    // libxml2 before 2.10 drops the prefix of a tag like <o:p> and leaves a <p>.
    const bool prefixes = picked("<html><body><o:p id='o1'>w</o:p></body></html>", "o|p") == "o1";
    const std::string tag = prefixes ? "o:p" : "o-p";
    const std::string page = "<html lang='EN-us' id='h'><body id='b'><ul id='u'><li id='l1'>One</li><li id='l2' class='x y'><a id='a1' href='/1'>Two</a></li>"
        "<li id='l3'></li><li id='l4'>Four</li><li id='l5' lang='ja'>\xE4\xBA\x94 STRASSE</li></ul>"
        "<div id='d1'><p id='p1'>A</p><span id='s1'></span><p id='p2'>B</p></div><div id='d2'><span id='s2'><!--c--></span></div>"
        "<form id='f'><input id='i1' type='checkbox' checked><input id='i2' disabled><" + tag + " id='o1' o:kind='k'>w</" + tag + "></form></body></html>";
    const std::vector<std::pair<std::string, std::string>> cases{
        {"li:nth-child(2n+1)", "l1 l3 l5"}, {"li:nth-child(odd)", "l1 l3 l5"}, {"li:nth-child( even )", "l2 l4"}, {"li:nth-child(n+4)", "l4 l5"},
        {"li:nth-child(-n + 2)", "l1 l2"}, {"li:nth-child(3n)", "l3"}, {"li:nth-child(n)", "l1 l2 l3 l4 l5"}, {"li:nth-child(-2n+3)", "l1 l3"},
        {"li:nth-child(+2)", "l2"}, {"li:nth-last-child(1)", "l5"}, {"li:nth-last-child(-n+2)", "l4 l5"},
        {"p:last-of-type", "p2"}, {"p:first-of-type", "p1"}, {"span:only-of-type", "s1 s2"}, {"p:nth-of-type(2n)", "p2"}, {"p:nth-last-of-type(2)", "p1"},
        {"li:empty, span:empty", "l3 s1 s2"}, {"li:contains('four')", "l4"}, {"li:contains(stra\xC3\x9F" "e)", "l5"},
        {":is(p, li.x)", "l2 p1 p2"}, {":where(#p1, #l1)", "l1 p1"}, {"li:not(.x, :empty)", "l1 l4 l5"}, {"*:is(ul > li) a", "a1"},
        {"p:not(span + p)", "p1"}, {"p:is(div p ~ p)", "p2"}, {"li:has(a[href])", "l2"}, {"div:has(> span + p)", "d1"}, {"p:has(+ span)", "p1"},
        {"li:is(.x):not(#u > .z)", "l2"}, {":root", "h"}, {":scope > body", "b"}, {"li:lang(ja)", "l5"}, {"ul:lang(en)", "u"},
        {"a:link", "a1"}, {"a:hover", ""}, {"input:checked", "i1"}, {"input:disabled", "i2"}, {"input:enabled", "i1"},
        {"li[class!=x]", "l1 l2 l3 l4 l5"}, {"li[id!=l1]", "l2 l3 l4 l5"}, {"*|p", "p1 p2"}, {"o|p", "o1"}, {"[o|kind=k]", "o1"},
        // As they always were:
        {"li:nth-child(2)", "l2"}, {"li:not(.x)", "l1 l3 l4 l5"}, {"p + span", "s1"}, {"p ~ p", "p2"}, {"ul > li.y a", "a1"}, {"li:last-child", "l5"}};
    for (const auto& [selector, want] : cases) {
        if (selector == "o|p" && !prefixes) continue;
        const auto got = picked(page, selector);
        if (got != want) CHECK_EQ(selector + ": " + got, selector + ": " + want);
    }
    CHECK_EQ(css_to_xpath("div.a > p:nth-child(2), li:not(b.c)"),
             std::string("descendant-or-self::div[@class and contains(concat(' ', normalize-space(@class), ' '), ' a ')]/p[count(preceding-sibling::*) = 1]"
                         " | descendant-or-self::li[not(name() = 'b' and (@class and contains(concat(' ', normalize-space(@class), ' '), ' c ')))]"));
    for (const char* bad : {"p:nth-child(x)", "p:nth-child()", ":is()", ":has()", "*:last-of-type", "p::before", "p:contains(", "li:is(a", "p:nope", "p:nth-child(99999999999)"})
        CHECK(!check_selector(bad).empty());
}

namespace {

// The page the Python reader's own tests use.
const std::string kReport = R"html(<!doctype html><html lang="en"><head>
<title>Port infrastructure report</title><meta name="author" content="Research Office">
<meta property="article:published_time" content="2026-10-06">
<link rel="canonical" href="/reports/ports">
</head><body><nav>Unrelated navigation and advertising</nav>
<article id="story"><h1>Port infrastructure report</h1>
<p>The port authority published a report about infrastructure investment.
The document describes maritime transport and construction of a new terminal.</p>
<p>Analysts reviewed the evidence and the report contains original source links.</p>
<table><tr><th>Location</th><th>Capacity</th></tr><tr><td>Taiwan</td><td>42</td></tr></table>
<a href="appendix.pdf">Supporting appendix</a>
<a href="javascript:alert(1)">Not a document</a>
<script>EVIL SCRIPT TEXT</script></article><footer>COOKIE FOOTER</footer></body></html>)html";

Extraction rules(const std::string& lines) {
    return watch(kList + "[sites.extraction]\n" + lines).sites.front().extraction;
}

Extracted read_page(const std::string& html, const std::string& lines, const std::string& type = "text/html", const std::string& link = "") {
    return extract_item(html, type, "https://site.test/reports/ports", link, "", rules(lines));
}

bool has(const std::string& text, const std::string& part) { return text.find(part) != std::string::npos; }

}  // namespace

TEST(reading_settings_leave_other_recipes_alone) {
    const auto plain = watch(kList);
    const auto& site = plain.canonical_value.find("sites")->as_array().front();
    CHECK_EQ(site.find("extraction")->size(), size_t(13));
    CHECK(!plain.canonical_value.has("duplicates"));
    const std::vector<std::string> lines{"default_encoding = \"shift_jis\"\n", "generic_body = [\"main\"]\n", "excluded_tags = [\"aside\"]\n",
        "max_links = 5\n", "link_words = true\n", "max_input_bytes = 5000\n", "max_text_chars = 500\n", "record_reading = true\n",
        "all_date_forms = true\n", "title = [\"h1\"]\nrelocate_min_percent = 65\n", "selector_miss_limit = 3\n", "strong_reader = { when = \"always\" }\n"};
    for (const auto& line : lines) {
        CHECK(watch(kList + "[sites.extraction]\n" + line).digest != plain.digest);
        CHECK(has(refusal([&] { watch(kList + "[sites.extraction]\n" + line, "", "ghimera.watch/1"); }), "requires ghimera.watch/2"));
    }
    for (const auto& [line, why] : std::vector<std::pair<std::string, std::string>>{
             {"default_encoding = \"klingon\"\n", "names a text encoding"}, {"generic_body = []\n", "at least one selector"},
             {"excluded_tags = [\"body\"]\n", "holds the whole page"}, {"max_links = 10001\n", "outside 1..10000"},
             {"relocate_min_percent = 65\n", "needs a title, published, author or body selector"},
             {"strong_reader = { wen = \"always\" }\n", "strong_reader.wen"}, {"strong_reader = { threshold = 1.5 }\n", "above its bound"}})
        CHECK(has(refusal([&, &l = line] { watch(kList + "[sites.extraction]\n" + l); }), why));
    CHECK(has(refusal([] { watch(kList + "[sites.thread]\npost = \"li\"\nid = \".i\"\nbody = \".b\"\n[sites.extraction]\nlink_words = true\n"); }), "is for pages, not threads"));
    const std::string publisher = "schema = \"ghimera.watch/2\"\nwatch_id = \"p\"\ntitle = \"P\"\nrecord_source = \"web_news\"\nschedule = \"0 * * * *\"\n"
        "publisher_articles = true\n[[sites]]\nsite_id = \"p\"\nhosts = [\"site.test\"]\nterms_decision = \"test.read\"\n" + kList + "[sites.extraction]\n";
    CHECK_EQ(refusal([&] { load_spec_toml(publisher + "default_encoding = \"gbk\"\n"); }), std::string(""));
    CHECK(has(refusal([&] { load_spec_toml(publisher + "strong_reader = {}\n"); }), "is for ordinary watches"));
}

TEST(the_strong_reader_scores_clutter_away_and_keeps_structure) {
    const auto e = read_page(kReport, "strong_reader = { when = \"always\" }\n");
    CHECK_EQ(e.body, std::string("# Port infrastructure report\n\n"
        "The port authority published a report about infrastructure investment. The document describes maritime transport and construction of a new terminal.\n\n"
        "Analysts reviewed the evidence and the report contains original source links.\n\n"
        "| Location | Capacity |\n| --- | --- |\n| Taiwan | 42 |\n\nSupporting appendix Not a document"));
    CHECK_EQ(e.title, std::string("Port infrastructure report"));
    CHECK_EQ(e.author, std::string("Research Office"));
    CHECK(e.links == std::vector<std::string>{"https://site.test/reports/appendix.pdf"});
    const auto& r = e.reading;
    CHECK_EQ(r.str("reader"), std::string("strong"));
    CHECK_EQ(r.str("selection"), std::string("generic"));
    CHECK_EQ(r.str("source_sha256"), sha256_hex(kReport));
    CHECK_EQ(r.str("text_sha256"), sha256_hex(e.body));
    CHECK_EQ(r.str("rules_sha256"), rules("strong_reader = { when = \"always\" }\n").revision);
    CHECK_EQ(r.str("canonical_url"), std::string("https://site.test/reports/ports"));
    CHECK_EQ(r.str("declared_language"), std::string("en"));

    // Clutter in ordinary divs: link lists go, prose beside them stays.
    std::string links;
    for (int i = 0; i < 12; ++i) links += "<li><a href='/x/" + std::to_string(i) + "'>Item " + std::to_string(i) + "</a></li>";
    const std::string prose = "The harbour office said on Tuesday that dredging will begin in March and last for eleven weeks.";
    const std::string mixed = "<html><head><title>T</title></head><body><div class='top'><ul>" + links + "</ul></div><div><h2>Dredging</h2><p>" + prose +
        "</p><ol start='3'><li>First the <b>north</b> channel is cleared of silt<ul><li>with two barges working day and night</li></ul></li><li>Then the southern channel is widened</li></ol>"
        "<blockquote><p>We expect no delay to the ferries at all.</p></blockquote><p>Line one of the notice<br>line two of the notice</p></div></body></html>";
    const auto quick = read_page(mixed, "");
    CHECK(has(quick.body, "Item 7"));
    CHECK(quick.reading.is_null());
    const auto strong = read_page(mixed, "strong_reader = { when = \"always\" }\n");
    CHECK_EQ(strong.body, "## Dredging\n\n" + prose + "\n\n3. First the **north** channel is cleared of silt\n   - with two barges working day and night\n"
        "4. Then the southern channel is widened\n\n> We expect no delay to the ferries at all.\n\nLine one of the notice\nline two of the notice");
    CHECK(strong.reading.str("unpruned_sha256") != strong.reading.str("text_sha256"));
    CHECK(has(read_page(kReport, "strong_reader = { when = \"always\", keep_links = true }\n").body, "[Supporting appendix](https://site.test/reports/appendix.pdf)"));
    CHECK(has(read_page(mixed, "strong_reader = { when = \"always\", threshold = 0.0, threshold_type = \"fixed\" }\n").body, "Item 7"));

    // Chinese words are counted by the character, so a word minimum does not empty the page.
    const std::string zh = "<html><head><title>\xE6\xB8\xAF</title></head><body><article><p>\xE8\x87\xBA\xE7\x81\xA3\xE6\xB8\xAF\xE5\x8B\x99\xE5\x85\xAC\xE5\x8F\xB8\xE5\x85\xAC\xE5\xB8\x83\xE9\xAB\x98\xE9\x9B\x84\xE6\xB8\xAF</p><p>\xE5\x9B\x9E</p></article></body></html>";
    const auto counted = read_page(zh, "strong_reader = { when = \"always\", min_words = 5 }\n").body;
    CHECK_EQ(counted, std::string("\xE8\x87\xBA\xE7\x81\xA3\xE6\xB8\xAF\xE5\x8B\x99\xE5\x85\xAC\xE5\x8F\xB8\xE5\x85\xAC\xE5\xB8\x83\xE9\xAB\x98\xE9\x9B\x84\xE6\xB8\xAF"));
}

TEST(the_quick_reader_goes_first_and_thin_pages_go_on) {
    const std::string thin = "strong_reader = { min_text_chars = 120 }\n";
    const auto fine = read_page(kReport, thin);
    CHECK_EQ(fine.reading.str("reader"), std::string("quick"));
    CHECK_EQ(fine.body, read_page(kReport, "").body);
    CHECK_EQ(fine.reading.find("attempts")->size(), size_t(1));
    // The general reader stops at a teaser; the text stands elsewhere on the page.
    const std::string prose = "The harbour office said on Tuesday that dredging will begin in March and last for eleven weeks, with two barges at work.";
    const std::string teaser = "<html><head><title>T</title></head><body><article><p>Read on.</p></article><div class='story'><p>" + prose + "</p><a href='/more'>More</a></div></body></html>";
    CHECK_EQ(read_page(teaser, "").body, std::string("Read on."));
    const auto e = read_page(teaser, thin);
    CHECK(has(e.body, prose));
    CHECK_EQ(e.reading.str("reader"), std::string("strong"));
    CHECK_EQ(e.reading.find("attempts")->as_array().front().str("outcome"), std::string("thin"));
    CHECK(e.links == std::vector<std::string>{"https://site.test/more"});
    // A page without a title is not trusted to the quick reader either.
    const std::string untitled = "<html><body><article><p>" + prose + "</p></article><p>" + prose + " Again.</p></body></html>";
    CHECK_EQ(read_page(untitled, thin).reading.str("reader"), std::string("strong"));
    // What the site's own selectors find is what the page says, however short.
    CHECK_EQ(read_page(teaser, "body = [\"article\"]\n" + thin).body, std::string("Read on."));
    // Nothing anywhere: the quick reading stands and the record says so.
    const auto shell = read_page("<html><head><title>App</title></head><body><div id=app></div></body></html>", thin);
    CHECK_EQ(shell.body, std::string(""));
    CHECK_EQ(shell.reading.find("attempts")->as_array().back().str("outcome"), std::string("empty"));
}

TEST(a_slow_reading_stops_at_its_limit_and_keeps_the_plain_text) {
    std::string big = "<html><head><title>T</title></head><body><article>";
    for (int i = 0; i < 20000; ++i) big += "<div><p>Paragraph <b>number</b> " + std::to_string(i) + " of the long notice.</p></div>";
    const auto e = read_page(big + "</article></body></html>", "strong_reader = { when = \"always\", timeout_seconds = 0.001 }\nmax_text_chars = 5000\n");
    CHECK_EQ(e.reading.find("attempts")->as_array().back().str("outcome"), std::string("timeout"));
    CHECK_EQ(e.reading.str("reader"), std::string("quick"));
    CHECK_EQ(py_len(e.body), size_t(5000));
    CHECK(e.reading.integer("omitted_text_chars") > 500000);
}

TEST(limits_cut_a_page_and_say_how_much) {
    auto page = kReport + std::string(1000, ' ');
    const auto e = read_page(page, "max_input_bytes = 1100\n");
    CHECK_EQ(e.reading.integer("omitted_bytes"), static_cast<int64_t>(page.size()) - 1100);
    CHECK_EQ(e.reading.str("source_sha256"), sha256_hex(page));
    CHECK(has(e.body, "infrastructure investment"));
    std::string many = "<article><p>Links</p>";
    for (int i = 0; i < 9; ++i) many += "<a href='/n/" + std::to_string(i % 8) + "'><img src='/i.png' alt='Pier " + std::to_string(i % 8) + "'></a><a href='/w'>The <b>word</b></a>";
    const auto cut = read_page("<html><title>T</title>" + many + "</article></html>", "max_links = 3\nlink_words = true\n");
    CHECK_EQ(cut.links.size(), size_t(3));
    CHECK_EQ(cut.reading.integer("omitted_links"), int64_t(7));  // ten addresses in all: eight pages, one picture, one /w
    const auto& words = cut.reading.find("links")->as_array();
    CHECK_EQ(words[0].str("words"), std::string("Pier 0"));
    CHECK_EQ(words[2].str("words"), std::string("The word"));
    CHECK_EQ(words[2].str("url"), std::string("https://site.test/w"));
    CHECK(!read_page(kReport, "record_reading = true\n").reading.has("omitted_links"));
}

TEST(body_selectors_dropped_tags_and_encodings_are_the_owners_choice) {
    const std::string page = "<html><head><title>T</title></head><body><main>Main text</main><div class='c'>Chosen <aside>beside</aside> <form>Poll: yes or no</form></div></body></html>";
    CHECK_EQ(read_page(page, "").body, std::string("Main text"));
    CHECK_EQ(read_page(page, "generic_body = [\".nothing\", \"div.c\"]\n").body, std::string("Chosen\nbeside"));
    CHECK_EQ(read_page(page, "generic_body = [\"div.c\"]\nexcluded_tags = [\"aside\"]\n").body, std::string("Chosen Poll: yes or no"));
    CHECK(!has(read_page("<html><title>T</title><body>a<script>code</script></body></html>", "excluded_tags = []\n").body, "code"));

    const std::string sjis = "<html><title>\x93\xFA\x96\x7B</title><body>\x93\xFA\x96\x7B</body></html>";  // 日本
    CHECK_EQ(read_page(sjis, "default_encoding = \"shift_jis\"\n").body, std::string("\xE6\x97\xA5\xE6\x9C\xAC"));
    CHECK(read_page(sjis, "").body != std::string("\xE6\x97\xA5\xE6\x9C\xAC"));
    CHECK_EQ(read_page("<html><body>\xE6\x97\xA5</body></html>", "default_encoding = \"shift_jis\"\n", "text/html; charset=utf-8").body, std::string("\xE6\x97\xA5"));
    CHECK_EQ(read_page(sjis, "record_reading = true\n").reading.integer("undecodable_chars") > 0, true);
    // Lists are read in it too, so their link words are not lost.
    Desk d;
    d.net.page("/", "<a href='/news/1'>\x93\xFA\x96\x7B</a>", "text/html");
    d.net.page("/news/1", "<html><body>\x93\xFA\x96\x7B</body></html>", "text/html");
    const auto r = d.run(watch(kList + "[sites.extraction]\ndefault_encoding = \"shift_jis\"\n"));
    CHECK_EQ(r.items.front().str("title"), std::string("\xE6\x97\xA5\xE6\x9C\xAC"));
    CHECK_EQ(r.items.front().find("provider_record")->find("http")->str("charset"), std::string("shift_jis"));
    CHECK(!r.items.front().find("provider_record")->has("reading"));
}

TEST(dates_in_squared_and_circled_signs_are_read_when_asked) {
    const std::string page = "<html><title>T</title><body><time class='d'>\xE3\x8B\xBF" "8\xE5\xB9\xB4" "11\xE6\x9C\x88\xE2\x91\xA4\xE6\x97\xA5</time><p>x</p></body></html>";  // ㋿8年11月⑤日
    const std::string lines = "timezone = \"Asia/Tokyo\"\npublished = [\".d\"]\n";
    CHECK(!read_page(page, lines).published);
    const auto e = read_page(page, lines + "all_date_forms = true\n");
    CHECK_EQ(e.published ? e.published->iso : "", std::string("2026-11-05T00:00:00+09:00"));
}

TEST(nfkc_is_pythons) {
    // The digest is unicodedata.normalize("NFKC", c) of every code point up to U+31FFF, joined by newlines (Unicode 17).
    std::string all;
    for (uint32_t cp = 1; cp < 0x32000; ++cp)
        if (cp < 0xD800 || cp > 0xDFFF) all += (all.empty() ? "" : "\n") + utf8_encode(cp);
    CHECK_EQ(sha256_hex(utf8_nfkc(all)), std::string("eb1c0939602331ac4b0736815a744fd4e6c3f53faba4208e16bd1bcd738c27b7"));
    CHECK_EQ(utf8_nfkc("e\xCC\xA3\xCC\x82"), std::string("\xE1\xBB\x87"));  // marks put in order, then joined
}

TEST(a_field_is_found_again_after_a_redesign) {
    Desk d;
    const auto page = [](int n, const std::string& id, const std::string& heading) {
        auto html = replace_all(replace_all(kReport, "id=\"story\"", "id=\"" + id + "\""), "Taiwan", "Taiwan " + std::to_string(n));
        return replace_all(html, "<h1>", "<h1 class=\"" + heading + "\">");
    };
    d.net.page("/", "<a href='/news/1'>One</a>");
    d.net.page("/news/1", page(1, "story", "head"));
    const std::string base = kList + "[sites.extraction]\nbody = [\"#story\"]\ntitle = [\"h1.head\"]\n";
    const auto spec = watch(base + "relocate_min_percent = 65\n");
    auto r = d.run(spec);
    const auto first = r.items.front().str("text");
    CHECK_EQ(r.items.front().find("provider_record")->find("reading")->str("selection"), std::string("profile"));
    d.net.page("/", "<a href='/news/2'>Two</a>");
    d.net.page("/news/2", page(1, "renamed", "title"));
    r = d.run(spec);
    const auto& reading = *r.items.front().find("provider_record")->find("reading");
    CHECK_EQ(reading.str("selection"), std::string("relocated"));
    CHECK_EQ(reading.find("fields")->str("title"), std::string("relocated"));
    CHECK_EQ(r.items.front().str("text"), first);
    CHECK_EQ(r.receipt.find("refusals")->size(), size_t(0));
    // Without the setting the field is missed and the general reader is used.
    d.net.page("/", "<a href='/news/3'>Three</a>");
    d.net.page("/news/3", page(3, "renamed", "title"));
    r = d.run(watch(base + "record_reading = true\n"));
    CHECK_EQ(r.items.front().find("provider_record")->find("reading")->find("fields")->str("body"), std::string("missing"));
    // Nothing alike is nothing found.
    d.net.page("/", "<a href='/news/4'>Four</a>");
    d.net.page("/news/4", "<html><title>Other</title><body><p>Short</p></body></html>");
    r = d.run(spec);
    CHECK_EQ(r.items.front().find("provider_record")->find("reading")->find("fields")->str("body"), std::string("missing"));
    CHECK_EQ(r.items.front().str("text"), std::string("Short"));
}

TEST(similarity_follows_difflib) {
    HtmlDoc a("<html><body><div class='post main'><p id='x' class='lead'>Private Industry Bricklayer</p><span>s</span></div></body></html>");
    HtmlDoc b("<html><body><section><div class='post'><p id='x' class='lede'>industry brick</p><b>s</b></div></section></body></html>");
    const auto pa = fingerprint(a.select("p").front().node), pb = fingerprint(b.select("p").front().node);
    CHECK_EQ(similarity(pa, pa), 100.0);
    // The same terms worked out with Python's difflib.SequenceMatcher.
    CHECK_EQ(static_cast<int>(similarity(pa, pb) * 100 + 0.5), 7248);
}

TEST(a_site_whose_selectors_keep_missing_is_read_by_the_general_reader) {
    Desk d;
    const auto spec = watch(kList + "[sites.extraction]\nbody = [\".old\"]\nauthor = [\".by\"]\nselector_miss_limit = 3\n");
    const auto& site = spec.sites.front();
    const auto day = [&](int n, const std::string& body) {
        d.net.page("/", "<a href='/news/" + std::to_string(n) + "'>n</a>");
        d.net.page("/news/" + std::to_string(n), article("N" + std::to_string(n), body));
        return d.run(spec);
    };
    const std::string good = "<p class='old'>Kept part</p><p class='by'>Kim</p><p>Other</p>";
    CHECK_EQ(day(1, good).items.front().str("text"), std::string("Kept part"));
    day(2, "<p>New layout</p>");
    CHECK_EQ(selector_health(d.state, "read", site).misses, 1);
    day(3, good);
    CHECK_EQ(selector_health(d.state, "read", site).misses, 0);
    day(4, "<p>New layout</p>");
    day(5, "<p class='old'>No author here</p>");  // an author counts too
    auto r = day(6, "<p>New layout</p>");
    CHECK(has(refused(r, "selectors_set_aside"), "3 pages in a row"));
    r = day(7, good);
    CHECK_EQ(r.items.front().str("text"), std::string("Kept part\nKim\nOther"));
    CHECK(r.items.front().find("provider_record")->find("reading")->find("selectors_set_aside")->as_bool());
    CHECK_EQ(refused(r, "selectors_set_aside"), std::string(""));  // said once
    reset_selector_health(d.state, "read", site);
    CHECK_EQ(day(8, good).items.front().str("text"), std::string("Kept part"));
    // New selectors start afresh by themselves.
    save_selector_health(d.state, "read", site, SelectorHealth{9, 9, true, {"body"}, ""});
    CHECK(!selector_health(d.state, "read", watch(kList + "[sites.extraction]\nbody = [\".new\"]\nselector_miss_limit = 3\n").sites.front()).set_aside);
}

namespace {

const std::string kCopies = "[duplicates]\ntracking_parameters = [\"fbclid\"]\ntracking_prefixes = [\"utm_\"]\ncopies = \"mark\"\n";

const std::string kChinese = repeated("港口管理機關發布海運與港口建設報告，說明貨運能力與物流投資。", 20);

SamePage same(const std::string& more = "") { return *watch(kList, kCopies + more).duplicates; }

struct Shelf {
    SamePage rules;
    std::string dir = temp_dir();
    State state{dir + "/state", true};
    CopyIndex index{state, "w", rules};
    int n = 0;
    explicit Shelf(SamePage r = same()) : rules(std::move(r)) {}
    void add(const std::string& text, const std::string& language = "en", const std::string& title = "report") {
        const auto key = "k" + std::to_string(++n);
        index.put({key, "item." + key, "https://site.test/" + key, sha256_hex(text), text_print(title, text, language, rules), 0});
    }
    std::string match(const std::string& text, const std::string& language = "en", const std::string& bytes = "", const std::string& title = "report") {
        const auto found = index.match("new", sha256_hex(bytes.empty() ? text + "." : bytes), text_print(title, text, language, rules));
        return found ? found->reason + " " + found->main.key : "";
    }
};

const json::Value* duplicates(const json::Value& item) { return item.find("provider_record")->find("duplicates"); }

}  // namespace

TEST(tracking_links_are_one_address) {
    const auto rules = same();
    CHECK_EQ(without_tracking("https://site.test/r?utm_source=x&id=1&fbclid=y#part", rules), std::string("https://site.test/r?id=1#part"));
    CHECK_EQ(without_tracking("https://site.test/r?UTM_Source=x", rules), std::string("https://site.test/r"));
    for (const char* kept : {"https://site.test/r?id=2", "https://site.test/r?b=%7E&a=&&c", "https://site.test/r", "https://site.test/r?q=utm_x"})
        CHECK_EQ(without_tracking(kept, rules), std::string(kept));  // nothing else is rewritten, so known items keep their ids

    const auto one = [](const std::string& top) {
        Desk d;
        d.net.page("/", "<a href='/news/1?utm_source=a'>One</a><a href='/news/1?utm_source=b'>One</a><a href='/news/1?id=2'>Two</a>");
        for (const char* q : {"?utm_source=a", "?utm_source=b", "?id=2"}) d.net.page(std::string("/news/1") + q, article(q, std::string("Text ") + q));
        const auto spec = watch(kList, top);
        const auto first = d.run(spec).items.size();
        d.net.page("/", "<a href='/news/1?utm_source=c'>One</a>");
        return std::pair{first, d.run(spec).items.size()};
    };
    CHECK(one("") == (std::pair<size_t, size_t>{3, 0}));
    CHECK(one("[duplicates]\ntracking_prefixes = [\"utm_\"]\n") == (std::pair<size_t, size_t>{2, 0}));
}

TEST(near_copies_are_found_as_python_finds_them) {
    // The same numbers as ghimera.content_dedup.simhash gives.
    const auto rules = same();
    CHECK_EQ(text_print("", kEnglish, "en", rules).simhash, uint64_t{14342210071798253738ULL});
    CHECK_EQ(text_print("", kChinese, "zh", rules).simhash, uint64_t{15917630418422387227ULL});
    Shelf s;
    s.add(kEnglish);
    CHECK_EQ(s.match("different extraction " + kEnglish + kEnglish, "en", kEnglish), std::string("content_sha256 k1"));
    auto upper = kEnglish;
    for (char& c : upper) if (c >= 'a' && c <= 'z') c = static_cast<char>(c - 32);
    CHECK_EQ(s.match("  " + upper + "\n"), std::string("normalized_text k1"));
    auto edited = kEnglish;
    edited.replace(edited.find("authority"), 9, "agency");
    CHECK_EQ(s.match(edited), std::string("simhash k1"));
    CHECK_EQ(s.match(edited, "zh"), std::string(""));
    CHECK_EQ(s.match(repeated("A completely different report about agricultural yields and crop disease. ", 20)), std::string(""));
    s.add(kChinese, "zh");
    CHECK_EQ(s.match("港口主管機關" + kChinese.substr(18), "zh"), std::string("simhash k2"));
    // A changed number is another report, however alike the words.
    s.add(kEnglish + " Shipping capacity: 42.");
    CHECK_EQ(s.match(kEnglish + " Shipping capacity: 43."), std::string(""));
    // Short texts: only the same words under the same title.
    s.add("Read the PDF.", "en", "Notice of 3 March");
    CHECK_EQ(s.match("Read the PDF.", "en", "", "Notice of 4 April"), std::string(""));
    CHECK_EQ(s.match("read the  pdf.", "en", "", "Notice of 3 March"), std::string("normalized_text k4"));
    CHECK_EQ(s.match("Read the PDF!", "en", "", "Notice of 3 March"), std::string(""));
}

TEST(the_copy_index_is_bounded_and_survives_a_restart) {
    Shelf s(same("max_index_documents = 2\n"));
    s.add(kEnglish);
    s.add(kChinese, "zh");
    s.add("Third " + kEnglish + kEnglish);
    CHECK_EQ(s.match(kEnglish), std::string(""));  // the oldest left
    const CopyIndex again(s.state, "w", s.rules);
    CHECK(again.match("new", "", text_print("", kChinese, "zh", s.rules)).has_value());
    const auto other = same("shingle_chars = 4\n");
    const CopyIndex changed(s.state, "w", other);  // prints made under other rules cannot be compared
    CHECK(!changed.match("new", "", text_print("", kChinese, "zh", other)).has_value());
}

TEST(one_main_copy_is_kept_and_the_others_are_named) {
    for (const bool hold : {false, true}) {
        Desk d;
        const auto spec = watch(kList + "[sites.extraction]\nlanguage = \"en\"\n", hold ? replace_all(kCopies, "mark", "hold") : kCopies);
        auto edited = kEnglish;
        edited.replace(edited.find("authority"), 9, "agency");
        d.net.page("/", "<a href='/news/1'>a</a><a href='/news/2'>b</a><a href='/news/3'>c</a>");
        d.net.page("/news/1", article("Report", kEnglish));
        d.net.page("/news/2", article("Report again", edited));
        d.net.page("/news/3", article("Report", kEnglish + " Capacity: 42."));
        auto r = d.run(spec);
        CHECK_EQ(r.items.size(), size_t(hold ? 2 : 3));
        const auto& main = r.items.front();
        CHECK_EQ(duplicates(main)->str("role"), std::string("main"));
        CHECK_EQ(duplicates(main)->find("copies")->as_array().front().str("url"), std::string("https://site.test/news/2"));
        CHECK(duplicates(r.items.back()) == nullptr);
        if (!hold) {
            const auto& copy = *duplicates(r.items[1]);
            CHECK_EQ(copy.str("role"), std::string("copy"));
            CHECK_EQ(copy.str("reason"), std::string("simhash"));
            CHECK_EQ(copy.find("main")->str("item_id"), main.str("item_id"));
        }
        // A later run still knows the main copy, and a held copy is not read again.
        d.net.page("/", "<a href='/news/2'>b</a><a href='/news/4'>d</a>");
        d.net.page("/news/4", article("Reprint", kEnglish));
        r = d.run(spec);
        CHECK_EQ(r.items.size(), size_t(hold ? 0 : 1));
        CHECK_EQ(d.net.count("/news/2"), 1L);
        CHECK_EQ(CopyIndex::copies_of(d.state, "read", "s:https://site.test/news/1").size(), size_t(2));
        // A copy that becomes its own report is delivered as one.
        d.net.page("/news/2", article("New report", repeated("A completely different report about agricultural yields and crop disease. ", 20)));
        d.net.page("/", "");
        r = d.run(watch(kList + "revisit_after_seconds = [60]\n[sites.extraction]\nlanguage = \"en\"\n", hold ? replace_all(kCopies, "mark", "hold") : kCopies));
        CHECK_EQ(r.items.size(), size_t(1));
        CHECK(duplicates(r.items.front()) == nullptr);
    }
    // Without the setting every page is an item and nothing is said.
    Desk d;
    d.net.page("/", "<a href='/news/1'>a</a><a href='/news/2'>b</a>");
    d.net.page("/news/1", article("Report", kEnglish));
    d.net.page("/news/2", article("Report", kEnglish));
    const auto r = d.run(watch(kList));
    CHECK_EQ(r.items.size(), size_t(2));
    CHECK(duplicates(r.items.back()) == nullptr);
    for (const char* bad : {"[duplicates]\n", "[duplicates]\ntracking_parameters = [\"ID\"]\n", "[duplicates]\ntracking_prefixes = [\"\"]\n",
                            "[duplicates]\ncopies = \"mark\"\nmax_hamming_distance = 9\n", "[duplicates]\ntracking_prefixes = [\"a\"]\nshingle_chars = 5\n"})
        CHECK(!refusal([&] { watch(kList, bad); }).empty());
    CHECK(has(refusal([] { watch(kList, kCopies, "ghimera.watch/1"); }), "requires ghimera.watch/2"));
}

namespace {

PictureRules picture_rules(const std::string& lines) {
    return *watch(kList + "[sites.media]\ncapture = true\n[sites.media.pictures]\n" + lines).sites.front().media.pictures;
}

std::vector<MediaPosition> pictures(const std::string& html, const std::string& lines = "") {
    MediaRecipe recipe;
    recipe.capture = true;
    recipe.pictures = picture_rules(lines);
    HtmlDoc doc("<html><body>" + html + "</body></html>");
    return find_media(doc, "https://site.test/start", recipe);
}

std::string names(const std::vector<MediaPosition>& found) {
    std::string out;
    for (const auto& one : found) out += (out.empty() ? "" : " ") + one.url.substr(one.url.rfind('/') + 1);
    return out;
}

bool said(const json::Value& about, const std::string& why) {
    const auto* omitted = about.find("omitted");
    return omitted && std::any_of(omitted->as_array().begin(), omitted->as_array().end(), [&](const auto& one) { return one.as_string() == why; });
}

}  // namespace

TEST(pages_that_name_one_address_of_their_own_are_copies_when_asked) {
    const auto page = [](const std::string& number, const std::string& canonical) {
        return "<html><title>Report " + number + "</title><link rel='canonical' href='" + canonical + "'><article>" + number + " " +
               repeated("Text number " + number + " on another matter entirely. ", 10) + "</article></html>";
    };
    const std::string asked = "[duplicates]\ncopies = \"mark\"\ncanonical_link = true\n";
    for (const bool on : {true, false}) {
        Desk d;
        d.net.page("/", "<a href='/news/1?from=a'>a</a><a href='/news/1?from=b'>b</a><a href='/news/1'>c</a><a href='/news/2'>d</a><a href='/news/3'>e</a>");
        d.net.page("/news/1?from=a", page("one", "/news/1"));
        d.net.page("/news/1?from=b", page("two", "https://site.test/news/1"));
        d.net.page("/news/1", page("three", "/news/1"));
        d.net.page("/news/2", page("four", "https://elsewhere.test/news/1"));  // another host's word counts for nothing
        d.net.page("/news/3", page("five", "/news/3"));
        const auto r = d.run(watch(kList, on ? asked : "[duplicates]\ncopies = \"mark\"\n"));
        CHECK_EQ(r.items.size(), size_t(5));
        std::string said;
        for (const auto& item : r.items) said += duplicates(item) ? duplicates(item)->str("role") + " " + duplicates(item)->str("reason") + "|" : "-|";
        CHECK_EQ(said, std::string(on ? "main |copy canonical_link|copy canonical_link|-|-|" : "-|-|-|-|-|"));
    }
    CHECK(refusal([&] { watch(kList, "[duplicates]\ntracking_prefixes = [\"utm_\"]\ncanonical_link = true\n"); }).find("canonical_link") != std::string::npos);
}

TEST(srcset_is_read_as_browsers_read_it) {
    const std::vector<std::pair<std::string, std::string>> cases{
        {"/small.png, /large.png 2x", "/small.png 1x|/large.png 2x|"}, {"/part,a.png 1.5x", "/part,a.png 1.5x|"}, {"/a.png 900w 400h", "/a.png 900w|"},
        {"/bad.png 1x 2x, /valid.png 2x", "/valid.png 2x|"}, {"/bad.png 400h, /valid.png 800w", "/valid.png 800w|"},
        {"/bad.png custom(1, 2), /valid.png 1e0x", "/valid.png 1x|"}, {"/bad.png -1x, /valid.png .5x", "/valid.png 0.5x|"},
        {"/bad.png 1e999x, /valid.png 1x", "/valid.png 1x|"}, {"", ""}, {" , ,", ""}};
    for (const auto& [value, want] : cases) {
        std::ostringstream got;
        for (const auto& v : parse_srcset(value, picture_rules("")))
            if (v.width) got << v.url << " " << *v.width << "w|"; else got << v.url << " " << *v.density << "x|";
        CHECK_EQ(got.str(), want);
    }
}

TEST(the_best_declared_picture_is_taken_with_its_caption) {
    const std::string page = "<figure><img src='/fallback.png' srcset='/other.png 3000w' data-srcset='/small.png 800w, /chart,detail.png 1200w, /huge.png 8000w' "
        "sizes='50vw'><figcaption>組織 <b>chart</b> 港口</figcaption></figure><img alt='port diagram' srcset='/low.png .5x, /high.png 2x, /huge.png 5x'>";
    const auto found = pictures(page);
    CHECK_EQ(names(found), std::string("chart,detail.png high.png"));
    const auto& about = found.front().about;
    CHECK_EQ(about.str("caption"), std::string("組織 chart 港口"));
    CHECK_EQ(about.str("attribute"), std::string("data-srcset"));
    CHECK_EQ(about.integer("srcset_width"), int64_t(1200));
    CHECK_EQ(about.str("sizes"), std::string("50vw"));
    // Before: the small default, and nothing for a picture that has a srcset alone.
    MediaRecipe plain;
    plain.capture = true;
    HtmlDoc doc("<html><body>" + page + "</body></html>");
    CHECK_EQ(names(find_media(doc, "https://site.test/start", plain)), std::string("fallback.png"));

    const std::string art = "<picture><source type='image/tiff' srcset='/unsupported.tiff 2x'><source media='(min-width: 800px)' type='image/png' "
        "srcset='/wide.png 800w, /wide-large.png 1600w'><source media='(max-width: 799px)' srcset='/narrow.png 2x'><img src='/fallback.png'></picture>";
    const auto all = pictures(art);
    CHECK_EQ(names(all), std::string("wide-large.png narrow.png fallback.png"));
    CHECK_EQ(all[0].about.str("media"), std::string("(min-width: 800px)"));
    CHECK_EQ(all[0].about.integer("picture_source"), int64_t(1));
    CHECK(said(all[0].about, "picture_type_or_media"));
    CHECK_EQ(names(pictures(art, "picture_media = \"unconditional_only\"\n")), std::string("fallback.png"));
    CHECK_EQ(names(pictures(art, "best_size = false\n")), std::string("fallback.png"));
    CHECK_EQ(names(pictures("<img data-original='/lazy.png' src='/blank.gif'>", "url_attributes = [\"data-original\", \"src\"]\n")), std::string("lazy.png"));

    for (const auto& [attributes, lines, why] : std::vector<std::array<std::string, 3>>{
             {"srcset='/a.png 100w, /b.png 200w'", "max_variants = 1\n", "variant_count"}, {"srcset='/a.png 100w, /b.png 2x'", "", "mixed_descriptors"},
             {"srcset='data:image/png;base64,YQ== 1x, /a.png 9x'", "", "no_size_within_limits"},
             {"srcset='/a-long-name.png 100w'", "max_attribute_chars = 12\n", "attribute_chars"}}) {
        const auto kept = pictures("<img src='/chart.png' " + attributes + ">", lines);
        CHECK_EQ(names(kept), std::string("chart.png"));
        CHECK(said(kept.front().about, why));
    }
    const auto capped = pictures("<picture><source srcset='/a.png 2x'><source srcset='/b.png 2x'><img src='/chart.png'></picture>", "max_picture_sources = 1\n");
    CHECK_EQ(names(capped), std::string("chart.png"));
    CHECK(said(capped.front().about, "picture_source_count"));
}

TEST(logos_icons_and_page_furniture_are_left_out) {
    const std::string page = "<header><img src='/top.png'></header><nav><img src='/nav.png'></nav><article><img src='/site-logo.png'><img class='Icon small' src='/i.png'>"
        "<img src='/dot.png' width='16' height='16'><img src='/hidden.png' aria-hidden='true'><img src='/line.png' role='presentation'>"
        "<img src='/map.png' alt='Harbour MAP' width='900'><img src='/crowd.png' alt='People'><a href='/full/map-large.jpg'>map</a><a href='/full/x.jpg'>logo</a></article>"
        "<footer><img src='/foot.png'></footer>";
    const std::string skip = "skip_words = [\"logo\", \"icon\"]\nmin_width = 100\n";
    CHECK_EQ(names(pictures(page, skip)), std::string("map.png crowd.png map-large.jpg"));
    CHECK_EQ(names(pictures(page, skip + "wanted_words = [\"map\"]\n")), std::string("map.png map-large.jpg"));
    CHECK(has(refusal([] { watch(kList + "[sites.media]\npictures = {}\n"); }), "requires capture = true"));
    CHECK(has(refusal([] { picture_rules("skip_words = [\" \"]\n"); }), "empty word"));
    CHECK(has(refusal([] { picture_rules("srcset_attributes = []\n"); }), "at least one"));

    Desk d;
    d.net.page("/", "<a href='/news/1'>a</a>");
    d.net.page("/news/1", article("Report", "<p>Text</p>" + page));
    const auto r = d.run(watch(kList + "[sites.media]\ncapture = true\n[sites.media.pictures]\n" + skip));
    const auto& listed = r.items.front().find("provider_record")->find("pictures")->as_array();
    CHECK_EQ(listed.size(), size_t(2));
    CHECK_EQ(listed[0].str("caption"), std::string("Harbour MAP"));
    CHECK_EQ(listed[0].integer("declared_width"), int64_t(900));
}

TEST(the_language_is_told_here_and_only_the_rest_is_asked_of_the_worker) {
    const auto rules = kList + "[sites.extraction]\ndetect_language = {}\n";
    const std::string japanese = "港湾事務所は、桟橋の修理が終わったため、来週からフェリーの運航を再開すると発表した。";
    const std::string open = "Toyota Corolla Hybrid Geneva Lugano Basel Zurich";
    const auto pages = [&](Desk& d) {
        d.net.page("/", "<a href='/news/1'>1</a><a href='/news/2'>2</a>");
        d.net.page("/news/1", "<html lang='en'><title>A</title><article>" + japanese + "</article></html>");
        d.net.page("/news/2", article("B", open));
    };
    const auto told = [](const json::Value& item) { return item.str("language") + " " + item.find("watch")->str("language_source"); };
    Desk plain;
    pages(plain);
    auto items = plain.run(watch(kList)).items;
    CHECK_EQ(told(items[0]) + told(items[1]), std::string(" undetermined undetermined"));
    CHECK(!items[0].find("provider_record")->has("language_check"));

    Worker worker({"python3", std::string(GHN_FIXTURES) + "/language_worker.py"}, 20);
    Desk d;
    pages(d);
    d.options.worker = &worker;
    const auto r = d.run(watch(rules));
    items = r.items;
    CHECK_EQ(told(items[0]), std::string("ja detected"));
    const auto& check = *items[0].find("provider_record")->find("language_check");
    CHECK_EQ(check.str("declared"), std::string("en"));
    CHECK_EQ(check.str("settled_by"), std::string("script"));
    CHECK(check.find("disagrees")->as_bool());
    CHECK_EQ(told(items[1]), std::string("ms detected"));
    CHECK_EQ(items[1].find("provider_record")->find("language_check")->str("settled_by"), std::string("worker"));
    CHECK_EQ(r.receipt.find("worker_calls")->find("detect_language")->integer("answered"), 1);  // only the second

    Desk narrow;  // the worker's answer is none of the candidates
    pages(narrow);
    narrow.options.worker = &worker;
    CHECK_EQ(told(narrow.run(watch(kList + "[sites.extraction]\ndetect_language = { languages = [\"ja\", \"en\"] }\n")).items[1]), std::string(" undetermined"));

    Desk all;  // --detect-languages, for recipes with no rules of their own
    pages(all);
    all.options.detect_language.emplace();
    CHECK_EQ(told(all.run(watch(kList)).items[0]), std::string("ja detected"));

    Desk named;  // the recipe's own word stays, and is checked
    pages(named);
    const auto kept = named.run(watch(kList + "[sites.extraction]\nlanguage = \"ko\"\ndetect_language = {}\n")).items[0];
    CHECK_EQ(told(kept), std::string("ko declared"));
    CHECK(kept.find("provider_record")->find("language_check")->find("disagrees")->as_bool());
}

TEST(language_rules_are_checked_and_leave_other_recipes_alone) {
    const auto why = [](const std::string& rules, const std::string& schema = "ghimera.watch/2") {
        return refusal([&] { watch(kList + "[sites.extraction]\ndetect_language = " + rules + "\n", "", schema); });
    };
    CHECK(why("{ languages = [\"ja\"] }").find("at least two") != std::string::npos);
    CHECK(why("{ languages = [\"ja\", \"xx\"] }").find("out of zh ja") != std::string::npos);
    CHECK(why("{ languages = [\"ja\", \"ja\"] }").find("once") != std::string::npos);
    CHECK(why("{ min_chars = 50, max_chars = 40 }").find("min_chars") != std::string::npos);
    CHECK(why("{ min_confidence = 1.5 }").find("min_confidence") != std::string::npos);
    CHECK(why("{ certainty = 1 }").find("certainty") != std::string::npos);
    CHECK(why("{}", "ghimera.watch/1").find("ghimera.watch/2") != std::string::npos);
    CHECK_EQ(why("{ languages = [\"ja\", \"en\"], min_chars = 30, max_chars = 8000, min_confidence = 0.5, min_margin = 0.1 }"), std::string(""));
    CHECK(!watch(kList).canonical_value.find("sites")->as_array().front().find("extraction")->has("detect_language"));
}
