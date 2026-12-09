// Core pieces: JSON (Python-compatible), text, hashing, URLs, regex, cron, specs, dates, policy,
// pace, items, HTML. Expected values marked "Python" were computed with Ghimera 0.4.20.
#include <unistd.h>

#include <cstdlib>

#include "dates.hpp"
#include "fetch.hpp"
#include "html.hpp"
#include "item.hpp"
#include "json.hpp"
#include "pace.hpp"
#include "policy.hpp"
#include "rx.hpp"
#include "schedule.hpp"
#include "spec.hpp"
#include "state.hpp"
#include "testing.hpp"
#include "url.hpp"
#include "util.hpp"

using namespace ghn;

std::string temp_dir() {
    char tmpl[] = "/tmp/ghn-test-XXXXXX";
    char* d = mkdtemp(tmpl);
    return d ? d : "";
}

static const std::string kFix = GHN_FIXTURES;

TEST(json_floats_print_as_python_repr) {
    CHECK_EQ(json::python_float(4.0), std::string("4.0"));
    CHECK_EQ(json::python_float(0.1), std::string("0.1"));
    CHECK_EQ(json::python_float(1800.0), std::string("1800.0"));
    CHECK_EQ(json::python_float(1e16), std::string("1e+16"));
    CHECK_EQ(json::python_float(1.5e-05), std::string("1.5e-05"));
    CHECK_EQ(json::python_float(0.0001), std::string("0.0001"));
    CHECK_EQ(json::python_float(123456789.5), std::string("123456789.5"));
    CHECK_EQ(json::python_float(-2.5), std::string("-2.5"));
}

TEST(json_dump_sorts_keys_and_keeps_utf8) {
    json::Value v = json::Value::object();
    v.set("b", 1);
    v.set("a", "日本\n\"q\"\x01");
    json::DumpOptions o;
    o.sort_keys = true;
    CHECK_EQ(json::dump(v, o), std::string("{\"a\":\"日本\\n\\\"q\\\"\\u0001\",\"b\":1}"));
    CHECK_EQ(json::dump(v), std::string("{\"b\":1,\"a\":\"日本\\n\\\"q\\\"\\u0001\"}"));
    json::Value back = json::parse("{\"x\":[1,2.5,true,null,\"\\ud83d\\ude00\"]}");
    CHECK_EQ(back.find("x")->as_array()[4].as_string(), std::string("😀"));
    CHECK(back.find("x")->as_array()[1].as_number() == 2.5);
    CHECK_THROWS(json::parse("{\"x\":1,}"));
}

TEST(text_splits_on_python_whitespace) {
    CHECK_EQ(collapse("  a\u3000b\t\nc  "), std::string("a b c"));
    auto lines = py_splitlines("a\r\nb\x1c" "c\u2028d");
    CHECK_EQ(lines.size(), size_t(4));
    CHECK_EQ(py_strip("\u3000x\u3000"), std::string("x"));
    CHECK_EQ(nfkc_lite("令和８年１１月"), std::string("令和8年11月"));
}

TEST(gzip_is_deterministic_and_round_trips) {
    std::string gz = gzip_deterministic("hello\n");
    CHECK_EQ(gz.substr(0, 3), std::string("\x1f\x8b\x08", 3));
    CHECK_EQ(gz.substr(4, 4), std::string("\0\0\0\0", 4));  // mtime 0
    CHECK_EQ(static_cast<int>(static_cast<unsigned char>(gz[9])), 255);  // OS unknown, as Python writes
    CHECK_EQ(gunzip(gz), std::string("hello\n"));
    CHECK_EQ(gzip_deterministic("hello\n"), gz);
    CHECK_EQ(sha256_hex("abc"), std::string("ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad"));
}

TEST(utc_iso_matches_python_isoformat) {
    CHECK_EQ(utc_iso(1796000000.0), std::string("2026-11-30T00:53:20Z"));
    CHECK_EQ(utc_iso(1796000000.5), std::string("2026-11-30T00:53:20.500000Z"));
    CHECK_EQ(utc_iso(parse_instant("2026-12-09T18:17:20+09:00").value()), std::string("2026-12-09T09:17:20Z"));
    CHECK(!parse_instant("2026-12-09T18:17:20").has_value());
}

TEST(urls_split_join_and_canonicalize_as_python) {
    CHECK_EQ(canonical_url("HTTPS://Example.ORG:443/a?x=1#f"), std::string("https://example.org/a?x=1"));
    CHECK_EQ(canonical_url("http://example.org:80"), std::string("http://example.org/"));
    CHECK_EQ(canonical_url("https://example.org:8443/p"), std::string("https://example.org:8443/p"));
    CHECK_EQ(url_join("https://mevius.5ch.io/army/subback.html", "/test/read.cgi/army/"),
             std::string("https://mevius.5ch.io/test/read.cgi/army/"));
    CHECK_EQ(url_join("https://mevius.5ch.io/test/read.cgi/army/", "1700000001/l50"),
             std::string("https://mevius.5ch.io/test/read.cgi/army/1700000001/l50"));
    CHECK_EQ(url_join("https://a.org/x/y/z", "../q"), std::string("https://a.org/x/q"));
    CHECK_EQ(url_join("https://a.org/x", "//b.org/p"), std::string("https://b.org/p"));
    CHECK_EQ(url_join("https://a.org/x?y=1", "?z=2"), std::string("https://a.org/x?z=2"));
    CHECK_EQ(url_defrag("https://a.org/x#1"), std::string("https://a.org/x"));
}

TEST(regex_reads_python_patterns) {
    Regex re("/bbs/(?P<id>Gossiping/M\\.\\d+\\.A\\.[0-9A-F]{3})\\.html$");
    auto m = re.search("https://www.ptt.cc/bbs/Gossiping/M.1798000000.A.ABC.html");
    CHECK(m.has_value());
    CHECK_EQ(m->named("id").value_or(""), std::string("Gossiping/M.1798000000.A.ABC"));
    CHECK(Regex("a\\Z").search("xa").has_value());
    CHECK(!Regex("a\\Z").search("xa\n").has_value());  // Python's \Z is the absolute end
    CHECK_EQ(Regex("\\b(?:\\d{1,3}\\.){3}\\d{1,3}\\b").sub("[ip]", "from 1.2.3.4 (TW)"), std::string("from [ip] (TW)"));
    CHECK_EQ(Regex("(\\w+)@(\\w+)").sub("\\2 at \\1", "me@host"), std::string("host at me"));
    CHECK_THROWS(Regex("(unclosed"));
}

TEST(cron_fires_like_the_python_schedule) {
    double t = parse_instant("2026-12-09T09:23:20Z").value();
    Cron c = Cron::parse("*/10 * * * *");
    CHECK_EQ(utc_iso(c.next_after(t)), std::string("2026-12-09T09:30:00Z"));
    Cron daily = Cron::parse("30 6 * * *");
    CHECK_EQ(utc_iso(daily.next_after(t, "Asia/Tokyo")), std::string("2026-12-09T21:30:00Z"));
    CHECK_THROWS(Cron::parse("61 * * * *"));
    CHECK_THROWS(Cron::parse("* * * *"));
}

TEST(spec_digest_is_the_python_digest) {
    Spec s = load_spec_file(kFix + "/ptt_v1.toml");
    CHECK_EQ(s.digest, std::string("e660f34bc8bb75c03fcb27904ee47c6663a34d3f55915cd1f596f363ff732607"));  // Python
    CHECK_EQ(s.sites.size(), size_t(1));
    CHECK(!s.sites[0].conversation.has_value());
    Spec v2 = load_spec_file(kFix + "/fivech_v2.toml");
    CHECK(v2.sites[0].conversation.has_value());
    CHECK_EQ(v2.sites[0].conversation->dialect, std::string("5ch"));
    CHECK_EQ(v2.sites[0].conversation->max_posts, 1000);
}

TEST(spec_refuses_what_the_python_core_refuses) {
    std::string base = read_file(kFix + "/ptt_v1.toml");
    load_spec_toml(base);
    CHECK_THROWS(load_spec_toml(base + "\nunknown_field = 1\n"));
    CHECK_THROWS(load_spec_toml(replace_all(base, "cookie_reason = \"PTT's own age gate for Gossiping (a click-through, not a bot check)\"", "")));
    CHECK_THROWS(load_spec_toml(replace_all(base, "[3600, 21600]", "[3600, 600]")));
    CHECK_THROWS(load_spec_toml(replace_all(base, "follow = ['^https://www\\.ptt\\.cc/bbs/Gossiping/M\\.\\d+\\.A\\.[0-9A-F]{3}\\.html$']", "")));
    CHECK_THROWS(load_spec_toml(base + "[sites.conversation]\ndialect = \"ptt\"\n"));  // a /2 field under /1
    CHECK_THROWS(load_spec_toml(replace_all(base, "(?P<id>", "(?P<key>")));
    CHECK_THROWS(load_spec_toml(replace_all(base, "\"*/10 * * * *\"", "\"*/10 * * *\"")));
    CHECK_THROWS(load_spec_toml(replace_all(base, "Asia/Taipei", "Asia/Nowhere")));
    CHECK_THROWS(load_spec_toml(replace_all(base, "hourly_cap = 600", "hourly_cap = 0")));
    CHECK_THROWS(load_spec_toml(replace_all(base, "#main-content", "#main-content[")));
    CHECK_THROWS(load_spec_toml(replace_all(base, "min_delay_seconds = 3.0", "min_delay_seconds = 8.0")));
}

TEST(dates_read_as_publishers_write_them) {
    CHECK_EQ(parse_date("2026-12-09T18:17:20.52+09:00", "Asia/Tokyo")->iso, std::string("2026-12-09T18:17:20+09:00"));
    CHECK_EQ(parse_date("Thu Dec 31 23:50:00 2026", "Asia/Taipei")->iso, std::string("2026-12-31T23:50:00+08:00"));
    CHECK_EQ(parse_date("中華民國115年11月6日", "Asia/Taipei")->iso, std::string("2026-11-06T00:00:00+08:00"));
    CHECK_EQ(parse_date("令和８年１１月５日", "Asia/Tokyo")->iso, std::string("2026-11-05T00:00:00+09:00"));
    CHECK_EQ(parse_date("115.11.07", "Asia/Taipei")->precision, std::string("day"));
    CHECK_EQ(parse_date("Wed, 09 Dec 2026 09:50:30 GMT")->iso, std::string("2026-12-09T09:50:30+00:00"));
    CHECK(!parse_date("2026-02-30").has_value());
    CHECK(!parse_date("1850-01-01").has_value());
    CHECK_EQ(date_in_url("https://x.org/2026/12/09/a.html")->iso, std::string("2026-12-09T00:00:00+00:00"));
}

TEST(robots_longest_match_allow_wins_and_content_signal) {
    std::string txt = "User-agent: *\nContent-Signal: search=yes,ai-train=no\nDisallow: /private\nAllow: /private/ok\n"
                      "\nUser-agent: ghimera\nDisallow: /g$\n";
    RobotsRules any = RobotsRules::parse(txt, "other");
    CHECK(!any.allowed("https://a.org/private/x"));
    CHECK(any.allowed("https://a.org/private/ok/1"));
    CHECK(any.allowed("https://a.org/robots.txt"));
    CHECK_EQ(any.content_signal(), std::string("search=yes,ai-train=no"));
    RobotsRules me = RobotsRules::parse(txt, "ghimera");
    CHECK(me.allowed("https://a.org/private/x"));  // its own group, not *
    CHECK(!me.allowed("https://a.org/g"));
    CHECK(me.allowed("https://a.org/g/h"));
    CHECK(!RobotsRules::deny_all().allowed("https://a.org/"));
    CHECK(RobotsRules::parse("User-agent: *\nDisallow:\n").allowed("https://a.org/x"));
    CHECK(RobotsRules::parse("User-agent: *\nDisallow: /a\nAllow: /a\n").allowed("https://a.org/a/b"));  // allow wins a tie
    CHECK(!RobotsRules::parse("User-agent: *\nDisallow: /*.pdf$\n").allowed("https://a.org/a/b.pdf"));
    CHECK(RobotsRules::parse("User-agent: *\nDisallow: /*.pdf$\n").allowed("https://a.org/a/b.pdf?x=1"));
}

TEST(decisions_gate_every_fetch) {
    Decisions d;
    d.load_file(kFix + "/decisions.toml");
    Gate g = d.gate("forum_web", "mevius.5ch.io");
    CHECK(g.ok);
    CHECK(g.robots_override);  // default robots under the recorded owner decision: rude mode
    CHECK_EQ(g.override_label, std::string("robots_override:2026-11-07-watch-rude-mode:owner"));
    Gate p = d.gate("ptt", "www.ptt.cc");
    CHECK(p.ok && !p.robots_override);  // an explicit "obey" wins over rude mode
    CHECK_EQ(d.gate("ptt", "news.example.org").code, std::string("terms_undecided"));
    CHECK_EQ(d.gate("forum_web", "blocked.example.org").code, std::string("terms_refused"));
    CHECK_EQ(d.gate("forum_web", "mevius.5ch.io", "test.ptt").code, std::string("terms_undecided"));
    CHECK_EQ(d.gate("mnd_pla_activity", "mevius.5ch.io").code, std::string("terms_undecided"));
    CHECK(!d.gate("forum_web", "5ch.io.evil.org").ok);
    Decisions bad;
    CHECK_THROWS(bad.load_toml("schema = \"ghimera.decisions/1\"\n[[decision]]\nid=\"x\"\nsources=[\"a\"]\nhosts=[\"h.org\"]\ndecision=\"maybe\"\n"));
}

TEST(pace_caps_cools_persists_and_defers) {
    std::string dir = temp_dir();
    double clock = 1000.0;
    std::vector<double> slept;
    {
        State state(dir + "/s", true);
        Pacer pacer(state, 2, [&] { return clock; }, [&](double s) { slept.push_back(s); clock += s; }, 7, 300.0);
        Pace pace;
        pace.min_delay = 2;
        pace.max_delay = 3;
        pace.hourly_cap = 2;
        { Pacer::Slot a(pacer, "h.org", pace); }
        { Pacer::Slot b(pacer, "h.org", pace); }  // waits the jittered gap
        CHECK_EQ(slept.size(), size_t(1));
        CHECK(slept[0] >= 2.0 && slept[0] <= 3.0);
        CHECK_THROWS(Pacer::Slot c(pacer, "h.org", pace));  // hourly cap
        { Pacer::Slot other(pacer, "other.org", pace); }   // another host is not held by h.org
        CHECK_EQ(slept.size(), size_t(1));
        CHECK(pacer.throttled("t.org", pace, 0, "120") == 120.0);  // Retry-After longer than the backoff
        CHECK(pacer.throttled("t2.org", pace, 1, "") == 120.0);    // backoff doubles per attempt
        CHECK(pacer.throttled("t3.org", pace, 0, "5") == 60.0);     // never shortens the backoff
        CHECK(pacer.throttled("u.org", pace, 0, "4000") == 4000.0);
    }
    {
        State state(dir + "/s", false);  // a restart: the Retry-After deadline survived
        Pacer pacer(state, 2, [&] { return clock; }, [&](double s) { clock += s; }, 7, 300.0);
        Pace pace;
        pace.hourly_cap = 100;
        bool deferred = false;
        try {
            Pacer::Slot s(pacer, "u.org", pace);
        } catch (const HostUnavailable& e) {
            deferred = starts_with(e.reason(), "deferred");
        }
        CHECK(deferred);
        pacer.blocked("b.org", pace, "http_403", 403);
        CHECK_EQ(pacer.available("b.org"), std::string("http_403"));
        CHECK_THROWS(Pacer::Slot blocked(pacer, "b.org", pace));
    }
    double base = parse_instant("2026-12-09T10:00:00Z").value();
    CHECK(retry_after_seconds("Wed, 09 Dec 2026 10:00:00 GMT", base - 1400) == 1400.0);
    CHECK(retry_after_seconds("soon", 0) < 0);
    CHECK(retry_after_seconds("30", 0) == 30.0);
}

json::Value valid_item() {
    json::Value it = json::Value::object();
    it.set("schema", kItemSchema);
    it.set("record_source", "forum_web");
    it.set("item_id", "forum_web.fivech.x");
    it.set("version", 1);
    it.set("url", "https://mevius.5ch.io/test/read.cgi/army/1700000001/");
    it.set("title", "t");
    it.set("text", "x");
    it.set("language", "ja");
    it.set("published_at", "2026-12-09T18:17:20+09:00");
    json::Value p = json::Value::object();
    p.set("collector", "ghimera-native");
    p.set("version", "0.5.0");
    p.set("fetched_at", "2026-12-09T09:19:05Z");
    p.set("user_agent", "impersonate:chrome145");
    p.set("rate", 0.5);
    p.set("robots", "robots_override:2026-11-07-watch-rude-mode:owner");
    p.set("terms_decision_id", "test.5ch");
    it.set("provenance", p);
    it.set("provider_record", json::Value::object());
    return it;
}

bool refused_with(const json::Value& v, const std::string& code) {
    try {
        check_item(v);
    } catch (const ItemRefused& e) {
        return e.code() == code;
    }
    return false;
}

TEST(items_are_checked_strictly) {
    json::Value ok = valid_item();
    check_item(ok);
    json::Value a = ok;
    a.set("surprise", 1);
    CHECK(refused_with(a, "unknown_field"));
    json::Value b = ok;
    b.find("provenance")->erase("terms_decision_id");
    CHECK(refused_with(b, "missing_field"));
    json::Value c = ok;
    c.find("provenance")->set("robots", "robots_override:x:Owner Person");
    CHECK(refused_with(c, "invalid_item"));
    json::Value d = ok;
    d.set("text", "");
    d.set("title", "");
    d.set("url", "");
    CHECK(refused_with(d, "empty_item"));
    json::Value e = ok;
    json::Value author = json::Value::object();
    author.set("id", "abc");
    e.set("author", author);
    CHECK(refused_with(e, "missing_field"));  // an account id names its site (author.scope)
    json::Value f = ok;
    f.set("schema", "taipan.external-item/1");
    CHECK(refused_with(f, "wrong_schema"));
    json::Value g = ok;
    g.set("record_source", "nowhere");
    CHECK(refused_with(g, "invalid_item"));
    json::Value h = ok;
    h.find("provenance")->set("user_agent", "bot (me@example.org)");
    CHECK(refused_with(h, "invalid_item"));
    json::Value k = ok;
    k.find("provenance")->set("fetched_at", "2026-12-09T09:19:05");
    CHECK(refused_with(k, "invalid_item"));
    json::Value m = ok;
    json::Value refs = json::Value::array();
    json::Value r0 = json::Value::object();
    r0.set("ordinal", 0);
    r0.set("kind", "image");
    r0.set("kind_index", 0);
    r0.set("url", "https://i.imgur.com/a.jpg");
    r0.set("outcome", "stored");
    r0.set("sha256", sha256_hex("x"));
    refs.push(r0);
    m.set("media_refs", refs);
    check_item(m);
    json::Value m2 = m;
    m2.find("media_refs")->as_array()[0].set("outcome", "withheld_uspi");
    CHECK(refused_with(m2, "invalid_item"));  // a withheld position keeps neither hash nor URL
    json::Value m3 = m;
    m3.find("media_refs")->as_array()[0].set("outcome", "maybe");
    CHECK(refused_with(m3, "invalid_item"));
    std::string line = item_line(ok);
    CHECK(starts_with(line, "{\"schema\":\"taipan.external-item/2\",\"record_source\":\"forum_web\",\"item_id\""));
}

TEST(html_selectors_text_barriers_and_feeds) {
    CHECK_EQ(check_selector("div.post > span.x, #main-content"), std::string(""));
    CHECK(!check_selector("div[").empty());
    CHECK(!check_selector("xpath://div[").empty());
    HtmlDoc doc("<html><body><div class='a b'><p>one <b>two</b></p><script>no</script><p>three</p></div>"
                "<ul><li>x</li><li class='last'>y</li></ul><a href='/rel#f'>L</a></body></html>");
    CHECK_EQ(doc.read({"div.b"}), std::string("one two\nthree"));
    CHECK_EQ(doc.read({"li:last-child"}), std::string("y"));
    CHECK_EQ(doc.read({"ul > li.last"}), std::string("y"));
    CHECK_EQ(doc.read({"xpath://li[1]/text()"}), std::string("x"));
    auto links = anchors(doc, "https://a.org/dir/page");
    CHECK_EQ(links.size(), size_t(1));
    CHECK_EQ(links[0].first, std::string("https://a.org/rel"));
    CHECK_EQ(html_barrier("text/html", "<div class=\"cf-turnstile\"></div>"), std::string("challenge_not_solved"));
    CHECK_EQ(html_barrier("text/plain", "cf-turnstile"), std::string(""));
    auto feed = feed_entries("<?xml version=\"1.0\"?><rss><channel><item><title><![CDATA[T1]]></title><link>https://a.org/1</link>"
                             "<pubDate>Wed, 09 Dec 2026 09:50:30 GMT</pubDate></item></channel></rss>");
    CHECK_EQ(feed.size(), size_t(1));
    CHECK_EQ(std::get<1>(feed[0]), std::string("T1"));
    CHECK_THROWS(feed_entries("<!DOCTYPE x [<!ENTITY e \"boom\">]><rss/>"));
    auto atom = feed_entries("<feed xmlns=\"http://www.w3.org/2005/Atom\"><entry><title>A</title><link rel=\"alternate\" "
                             "href=\"https://www.ptt.cc/bbs/X/M.1.A.ABC.html\"/><published>2026-12-09T00:00:00Z</published></entry></feed>");
    CHECK_EQ(std::get<0>(atom.at(0)), std::string("https://www.ptt.cc/bbs/X/M.1.A.ABC.html"));
}

TEST(shift_jis_decodes_as_cp932_with_the_jis_forms) {
    // 0x8160 (wave dash) reads as U+301C as Python's shift_jis does; 0x8757 (Roman IV, an NEC
    // character Python's strict codec turns into U+FFFD) is kept.
    std::string text = decode_body("\x81\x60\x87\x57", "text/html; charset=Shift_JIS");
    CHECK_EQ(text, std::string("\u301C\u2163"));
    CHECK_EQ(decode_body("\x81\x60", "text/html; charset=windows-31j"), std::string("\uFF5E"));
    CHECK_EQ(decode_body("<meta charset=\"big5\">\xa4\xa4", ""), std::string("<meta charset=\"big5\">中"));
    CHECK_EQ(decode_body("ok\xff", "text/html"), std::string("ok\uFFFD"));
}

TEST(public_address_guard) {
    CHECK(is_public_address("8.8.8.8"));
    CHECK(!is_public_address("10.1.2.3"));
    CHECK(!is_public_address("127.0.0.1"));
    CHECK(!is_public_address("169.254.1.1"));
    CHECK(!is_public_address("100.64.0.1"));
    CHECK(!is_public_address("192.168.0.1"));
    CHECK(!is_public_address("172.20.0.1"));
    CHECK(is_public_address("172.32.0.1"));
    CHECK(!is_public_address("::1"));
    CHECK(!is_public_address("fe80::1"));
    CHECK(!is_public_address("::ffff:10.0.0.1"));
    CHECK(is_public_address("2606:4700::1111"));
    CHECK_THROWS(resolve_public("localhost", 80));
}
