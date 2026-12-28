#include "runner_fixture.hpp"
#include "artifact_cache.hpp"
#include "testing.hpp"
#include "profiles.hpp"
using namespace ghn;
namespace {
const std::string url = "https://files.example.test/input";
const std::string target = "https://files.example.test/port";
struct Files : runner_fixture::Harness {
    Files() {
        decisions.load_toml(R"(
schema="ghimera.decisions/1"
[[decision]]
id="files"
sources=["web_news"]
hosts=["files.example.test"]
decision="collect"
robots="api_terms"
)");
    }
    std::shared_ptr<artifacts::InputCache> cache = std::make_shared<artifacts::InputCache>();
    decltype(RunnerOptions::stage_items) stage;
    RunResult read(const std::string& config, const std::string& data, const std::string& etag = "") {
        net.page(url, data, "application/octet-stream");
        if (!etag.empty()) net.pages[url].headers["etag"] = etag;
        auto spec = load_spec_toml(R"(
schema="ghimera.watch/2"
watch_id="files"
title="Files"
record_source="web_news"
schedule="0 * * * *"
[[sites]]
site_id="files"
hosts=["files.example.test"]
max_pages_per_run=32
[[sites.seeds]]
url="https://files.example.test/input"
kind="artifact"
[sites.seeds.artifact]
retain_original=true
deliver_original=true
)" + config);
        RunnerOptions options;
        options.egress = "test-node";
        options.robots = robots;
        options.artifact_inputs = cache;
        options.stage_items = stage;
        return Runner(net, state, pacer, decisions, options).run(spec, utc_stamp(clock));
    }
};
bool refused(const RunResult& result, const std::string& reason) {
    for (auto& r : result.receipt.find("refusals")->as_array())
        if (r.str("reason") == reason) return true;
    return false;
}
std::string record(int id, int ref = 0) {
    std::string body = ref ? "" : "Harbour";
    std::string link = ref ? "WARC-Refers-To: <" + std::to_string(ref) + ">\r\n" : "";
    return "WARC/1.1\r\nWARC-Date: 2020-01-01T00:00:00Z\r\nWARC-Record-ID: <" + std::to_string(id) +
           ">\r\nWARC-Target-URI: " + target + "\r\nWARC-Type: " + (ref ? "revisit" : "resource") + "\r\n" + link +
           "Content-Type: text/plain\r\nContent-Length: " + std::to_string(body.size()) + "\r\n\r\n" + body +
           "\r\n\r\n";
}
const std::string archive = "format='warc'\ntarget='" + target + "'";
}  // namespace
TEST(artifact_revisits_resolve_forward_and_retain_distinct_observations) {
    Files f;
    auto body = record(3, 2) + record(2, 1) + record(1);
    auto r = f.read(archive, body);
    CHECK_EQ(r.items.size(), 3U);
    for (auto& item : r.items)
        CHECK_EQ(item.str("text"), "Harbour");
    CHECK_EQ(f.read(archive, body + record(4, 3)).items.size(), 1U);
    CHECK(refused(f.read(archive, record(5, 6) + record(6, 5)), "archive_unresolved_revisit"));
    CHECK(refused(f.read(archive, record(9, 8)), "archive_unresolved_revisit"));
    CHECK(refused(f.read(archive, record(1) + "WARC/1.1"), "archive_incomplete_header"));
    for (int n = 5; n <= 20; ++n)
        body += record(n, n == 5 ? 3 : n - 1);
    CHECK(refused(f.read(archive, body), "archive_revisit_depth"));
}
TEST(artifact_index_checks_identity_range_digest_and_grant) {
    Files f;
    auto cfg = "format='cdx'\ntarget='" + target + "'\nmembers=['file.warc']";
    auto body = record(1);
    auto size = std::to_string(body.size());
    auto line = " CDX b a k S V g\n20200101000000 " + target + " ";
    auto row = line + "- " + size + " 0 file.warc\n";
    auto path = "https://files.example.test/file.warc";
    f.net.page(path, body, "application/octet-stream");
    CHECK(refused(f.read(cfg, row), "artifact_range_mismatch"));
    auto& response = f.net.pages[path];
    response.status = 206;
    response.headers["content-range"] = "bytes 0-" + std::to_string(body.size() - 1) + "/" + size;
    CHECK(
        refused(f.read(cfg, line + sha256_hex("different") + " " + size + " 0 file.warc"), "archive_digest_mismatch"));
    auto changed = row;
    changed.replace(changed.find("2020"), 4, "2021");
    CHECK(refused(f.read(cfg, changed), "archive_index_mismatch"));
    CHECK(refused(f.read(cfg, line + "- " + size + " 0 unapproved.warc"), "artifact_member_refused"));
    CHECK_EQ(f.net.count("https://files.example.test/unapproved.warc"), 0);
    CHECK_EQ(f.read(cfg, row).items.size(), 1U);
}
TEST(artifact_index_joins_forward_revisits_across_files_once) {
    for (const auto& format : {"cdx", "cdxj"}) {
        Files f;
        auto cfg = std::string("format='") + format + "'\ntarget='" + target + "'\nmembers=['ref.warc','source.warc']";
        auto member = [&](std::string name, std::string body) {
            auto path = "https://files.example.test/" + name;
            auto length = std::to_string(body.size());
            f.net.page(path, body, "application/octet-stream");
            auto& response = f.net.pages[path];
            response.status = 206;
            response.headers["content-range"] = "bytes 0-" + std::to_string(body.size() - 1) + "/" + length;
            if (std::string(format) == "cdx") return "20200101000000 " + target + " - " + length + " 0 " + name + "\n";
            return "port 20200101000000 {\"url\":\"" + target + "\",\"filename\":\"" + name +
                   "\",\"offset\":0,\"length\":" + length + "}\n";
        };
        auto ref = member("ref.warc", record(2, 1)), original = member("source.warc", record(1));
        const std::string header = std::string(format) == "cdx" ? " CDX b a k S V g\n" : "";
        auto result = f.read(cfg, header + ref + ref + original);
        CHECK_EQ(result.items.size(), 2U);
        CHECK_EQ(f.net.count("https://files.example.test/ref.warc"), 1);
        if (result.items.size() == 2) {
            auto info = result.items.back().find("provider_record")->find("artifact");
            CHECK_EQ(info->str("refers_to"), "<1>");
            CHECK_EQ(info->str("ref_source_sha256"), sha256_hex(record(1)));
            CHECK_EQ(info->str("source_sha256"), sha256_hex(record(2, 1)));
            CHECK_EQ(result.items.back().str("text"), "Harbour");
        }
        CHECK(refused(f.read(cfg, header + ref), "archive_unresolved_revisit"));
    }
}
TEST(artifact_release_conflicts_checksums_and_stable_keys) {
    Files f;
    auto config = "format='export'\nmembers=['rows.csv']";
    std::string body = "id,value\nA,x\nA,x\n";
    auto manifest =
        R"({"release":"a","parts":[{"path":"rows.csv","format":"csv","sha256":")" + sha256_hex(body) + R"("}]})";
    auto path = "https://files.example.test/rows.csv";
    f.net.page(path, body, "text/csv");
    CHECK_EQ(f.read(config, manifest).items.size(), 2U);
    CHECK(refused(f.read(config, manifest + " "), "export_release_changed"));
    f.net.page(path, body + "B,y\n", "text/csv");
    CHECK(refused(f.read(config, manifest), "export_checksum_mismatch"));
    CHECK_EQ(f.read("format='csv'", body).items.size(), 1U);
    CHECK_EQ(f.read("format='csv'", body + "B,y\n").items.size(), 1U);
    CHECK(refused(f.read("format='csv'", body + "A,z\n"), "export_conflicting_key"));
    CHECK_EQ(f.read("format='jsonl'", "{\"id\":\"X\",\"data\":[1,2]}\n").items.size(), 1U);
}
TEST(artifact_windows_use_physical_lines_and_pin_the_whole_file) {
    Files f;
    std::string body = "{\"id\":1}\n\n{\"id\":3}\n{\"id\":4}\n";
    auto cfg = "format='jsonl'\nsource_sha256='" + sha256_hex(body) + "'\nfirst_line=2\nlast_line=3";
    CHECK_THROWS(f.read("format='jsonl'\nfirst_line=3\nlast_line=4", body));
    CHECK_THROWS(f.read(cfg + "\nmax_objects=1", body));
    CHECK(refused(f.read(cfg, body + " "), "export_checksum_mismatch"));
    auto r = f.read(cfg, body);
    CHECK_EQ(r.items.size(), 1U);
    if (!r.items.empty()) CHECK_EQ(r.items[0].str("title"), "file#3");
    CHECK(refused(f.read(cfg + "0", body), "export_window_incomplete"));
}
TEST(artifact_incomplete_or_encrypted_media_never_claim_recovery) {
    Files f;
    auto cfg = "format='hls'\nmembers=['a.m4s']";
    CHECK(refused(f.read(cfg, "#EXTM3U\n#EXT-X-KEY:METHOD=AES-128\n"), "media_encrypted"));
    auto missing = f.read(cfg, "#EXTM3U\n#EXTINF:2,\na.m4s\n#EXT-X-ENDLIST\n");
    CHECK(missing.items.empty());
    CHECK(refused(missing, "artifact_unavailable"));
    CHECK(refused(f.read("format='srt'", "1\n00:00:10,000 --> 00:00:00,001\nA\n"), "track_invalid_interval"));
    auto descriptor = "format='media'\nmembers=['a.vtt']";
    auto r = f.read(descriptor,
                    R"({"id":"port","renditions":[],"tracks":[{"id":"caption","path":"a.vtt","format":"vtt"}]})");
    CHECK(refused(r, "artifact_unavailable"));
    for (auto [list, status] : {std::pair{",\"tracks\":[]", "absent"}, std::pair{"", "unknown"}}) {
        auto out = f.read(descriptor, std::string(R"({"id":"port","renditions":[])") + list + "}");
        CHECK_EQ(out.items.size(), 1U);
        if (!out.items.empty()) CHECK_EQ(out.items[0].find("provider_record")->find("artifact")->str("tracks"), status);
    }
}
TEST(artifact_reused_remote_ranges_need_one_strong_version) {
    Files f;
    const auto config = "format='hls'\nmembers=['parts.mp4']";
    const auto playlist = "#EXTM3U\n#EXTINF:1,\n#EXT-X-BYTERANGE:3@0\nparts.mp4\n"
                          "#EXTINF:1,\n#EXT-X-BYTERANGE:3@0\nparts.mp4\n#EXT-X-ENDLIST\n";
    const auto member = "https://files.example.test/parts.mp4";
    f.net.page(member, "abc", "video/mp4");
    auto& response = f.net.pages[member];
    response.status = 206;
    response.headers["content-range"] = "bytes 0-2/3";
    for (auto tag : {"", "W/\"previous\""}) {
        response.headers["etag"] = tag;
        CHECK(refused(f.read(config, playlist), "media_range_validator_required"));
    }
    response.headers["etag"] = "\"trusted\"";
    CHECK_EQ(f.read(config, playlist).items.size(), 3U);
}

TEST(artifact_policy_rejects_unapproved_transfers_before_reading) {
    Files f;
    CHECK_THROWS(f.read("format='media'\nmembers=['../bad']", ""));
    CHECK_THROWS(f.read("format='xlsx'\ninclude_notes=true", ""));
    CHECK_THROWS(f.read("format='video'\nsha256='wrong'\nsize=100", ""));
    CHECK(f.net.calls.empty());
    CHECK(refused(f.read("format='xlsx'", "PK"), "document_unsafe_container"));
    CHECK(refused(f.read("format='jsonl'\nmax_bytes=1024", std::string(2000, 'x')), "artifact_byte_limit"));
}

TEST(artifact_batch_rollback_includes_item_and_staged_output) {
    Files f;
    auto& state = f.state;
    auto write = [&] {
        state.control_set("batch", "row", "kept");
        state.stage_delivery("test", "web_news", "[]", 1, "", "", "", false);
    };
    state.transaction(
        [&] {
            state.transaction(write, false);
            CHECK(!state.control_get("batch", "row"));
            CHECK(!state.has_pending_delivery("test", "web_news"));
            state.transaction(write);
            CHECK(state.has_pending_delivery("test", "web_news"));
        },
        false);
    CHECK(!state.control_get("batch", "row"));
    CHECK(!state.has_pending_delivery("test", "web_news"));
    state.transaction([&] {
        CHECK_THROWS(state.transaction([&] {
            write();
            throw std::runtime_error("fixture interruption");
        }));
        CHECK(!state.control_get("batch", "row"));
        CHECK(!state.has_pending_delivery("test", "web_news"));
        state.transaction(write);
    });
    CHECK(state.has_pending_delivery("test", "web_news"));
    CHECK(state.control_get("batch", "row").has_value());
}

TEST(artifact_bulk_commits_verified_prefix_and_resumes_without_duplicates) {
    Files f;
    const std::string cfg = "format='jsonl'";
    std::string input;
    for (int i = 0; i < 70; ++i)
        input += "{\"id\":" + std::to_string(i) + "}\n";
    auto malformed = f.read(cfg, input + "{");
    CHECK_EQ(malformed.items.size(), 60U);
    CHECK(refused(malformed, "artifact_item_limit"));
    auto rest = f.read(cfg, input + "{");
    CHECK_EQ(rest.items.size(), 10U);
    CHECK(refused(rest, "artifact_invalid_json"));
    CHECK_EQ(f.read(cfg, input + "{\"id\":71}\n").items.size(), 1U);
}
TEST(artifact_validated_windows_preserve_bytes_locations_and_fresh_limits) {
    Files f;
    f.net.revalidate.insert(url);
    std::string rows = "\xef\xbb\xbf";
    for (int i = 1; i <= 520; ++i)
        rows += i == 256 ? "\n" : "{\"id\":" + std::to_string(i) + "}\r\n";
    const auto body = gzip_deterministic(rows.substr(0, 123)) + gzip_deterministic(rows.substr(123));
    auto pin = "format='jsonl'\nrevalidate_pinned=true\nsource_sha256='" + sha256_hex(body) + "'\n";
    const auto first = pin + "first_line=1\nlast_line=2";
    const auto last = pin + "first_line=512\nlast_line=520";
    CHECK_THROWS(f.read("format='jsonl'\nrevalidate_pinned=true", body));
    CHECK_THROWS(f.read(first + "\nlocal_sha256={input='" + sha256_hex(body) + "'}", body));
    CHECK_EQ(f.read(first, body, "\"one\"").items.size(), 2U);
    CHECK(refused(f.read(last + "\nmax_expanded_bytes=1024", body, "\"one\""), "artifact_expansion_limit"));
    auto result = f.read(last, body, "\"one\"");
    CHECK_EQ(result.items.size(), 9U);
    CHECK_EQ(result.raw.size(), 1U);
    if (result.raw.size()) CHECK_EQ(body, result.raw.front().body);
    if (result.items.size()) {
        const auto& item = result.items.front();
        CHECK_EQ(item.str("text"), "{\"id\":512}");
        CHECK_EQ(item.find("watch")->integer("http_status"), 304);
        const auto* raw = item.find("provider_record")->find("raw");
        CHECK_EQ(raw->integer("bytes"), static_cast<long long>(body.size()));
        CHECK_EQ(raw->str("sha256"), sha256_hex(body));
        const auto* a = item.find("provider_record")->find("artifact");
        CHECK_EQ(a->str("source_sha256"), sha256_hex(body));
        CHECK_EQ(a->integer("row"), 512);
        CHECK(!a->str("validated_from").empty());
    }
    CHECK_EQ(f.net.count(url), 3);
    CHECK(refused(f.read(pin + "first_line=520\nlast_line=521", body, "\"one\""), "export_window_incomplete"));
    CHECK(refused(f.read(first, body + "!", "\"two\""), "export_checksum_mismatch"));
    auto third = f.read(pin + "first_line=3\nlast_line=3", body, "\"one\"");
    CHECK_EQ(third.items.size(), 1U);
    if (third.items.size()) CHECK_EQ(third.items[0].find("watch")->integer("http_status"), 200);
}

TEST(artifact_cache_ignores_ambiguous_validators_and_never_evicts_a_live_reader) {
    Response r;
    for (auto weak : {"", "tag", "W/\"one\"", "\"a b\"", "\"one\", \"two\"", "\"bad\r\nheader\""}) {
        r.headers["etag"] = weak;
        CHECK(!artifacts::reusable_validator(r));
    }
    r.headers["etag"] = "\"one\"";
    CHECK(artifacts::reusable_validator(r));
    for (auto header : {"vary", "content-range", "set-cookie", "content-encoding", "cache-control"}) {
        r.headers[header] = "NO-store";
        CHECK(!artifacts::reusable_validator(r));
        r.headers.erase(header);
    }
    r.header_list = {{"ETag", "\"one\""}, {"etag", "\"one\""}};
    CHECK(!artifacts::reusable_validator(r));
    artifacts::InputCache cache;
    auto held = std::make_shared<artifacts::PinnedInput>();
    held->expanded.assign(5 * 1024 * 1024, 's');
    cache.store("a", held);
    auto newer = std::make_shared<artifacts::PinnedInput>(*held);
    cache.store("b", newer);
    CHECK(cache.find("a") == held);
    CHECK(!cache.find("b"));
    held.reset();
    cache.store("b", newer);
    CHECK(!cache.find("a"));
    CHECK(cache.find("b") == newer);
    cache.discard("b");
    CHECK(!cache.find("b"));
}

TEST(artifact_revalidation_requires_a_fresh_manifest_and_rejects_in_place_reordering) {
    Files f;
    const std::string a = "https://files.example.test/a", b = "https://files.example.test/b";
    for (auto path : {a, b}) {
        f.net.page(path, std::string("id\n") + path.back() + "\n", "text/csv");
        f.net.pages[path].headers["etag"] = "\"one\"";
        f.net.revalidate.insert(path);
    }
    auto part = [&](const std::string& path) {
        auto result = json::Value::object();
        result.set("path", path.substr(path.size() - 1));
        result.set("format", "csv");
        result.set("sha256", sha256_hex(f.net.pages[path].body));
        return json::dump(result);
    };
    auto manifest = [&](std::string v, std::string x, std::string y) {
        return "{\"release\":\"" + v + "\",\"parts\":[" + part(x) + "," + part(y) + "]}";
    };
    const auto cfg = "format='export'\nmembers=['a','b']\nrevalidate_pinned=true";
    CHECK_EQ(f.read(cfg, manifest("1", a, b)).items.size(), 3U);
    CHECK(refused(f.read(cfg, manifest("1", b, a)), "export_release_changed"));
    auto next = f.read(cfg, manifest("2", b, a));
    CHECK_EQ(next.items.size(), 3U);
    if (next.items.size() == 3) {
        CHECK_EQ(next.items[0].find("watch")->integer("http_status"), 200);
        CHECK_EQ(next.items[1].find("watch")->integer("http_status"), 304);
        CHECK_EQ(next.items[2].find("watch")->integer("http_status"), 304);
    }
    CHECK_EQ(f.net.count(url), 3);
    CHECK_EQ(f.net.count(a), 2);
    CHECK_EQ(f.net.count(b), 2);
}
TEST(artifact_group_stages_once_and_does_not_report_rolled_back_rows) {
    Files f;
    const std::string body = R"({"id":"a"}
{"id":"b"}
{"id":"c"}
)";
    const auto cfg = "format='jsonl'";
    int groups = 0;
    f.stage = [&](const json::Value& first, const json::Array& rest, const RawBody& raw) {
        CHECK_EQ(first.str("title"), "file#1");
        CHECK_EQ(rest.size(), 2U);
        CHECK_EQ(raw.body, body);
        f.state.stage_delivery("test", "web_news", json::dump(json::Array{first, rest[0], rest[1]}), 3, raw.sha256,
                               raw.content_type, raw.body, false);
        if (++groups == 1) throw std::runtime_error("synthetic rollback");
    };
    auto failed = f.read(cfg, body);
    CHECK(refused(failed, "site_failed"));
    CHECK(failed.items.empty());
    CHECK(!f.state.has_pending_delivery("test", "web_news"));
    auto applied = f.read(cfg, body);
    CHECK_EQ(applied.items.size(), 3U);
    for (const auto& row : applied.items)
        CHECK_EQ(row.integer("version"), 1);
    CHECK_EQ(f.state.pending_deliveries("test", "web_news").size(), 1U);
    CHECK_EQ(f.state.pending_delivery_items("test", "web_news"), 3);
    CHECK(f.read(cfg, body).items.empty());
    CHECK_EQ(groups, 2);
}
