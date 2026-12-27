#include "publication_manifest.hpp"
#include "item.hpp"
#include "media.hpp"
#include "publication_evidence.hpp"
#include "record_json.hpp"
#include "testing.hpp"
#include "util.hpp"

using namespace ghn;

namespace {
publication::Manifest sample_manifest() {
    publication::Manifest m;
    m.producer = "alpha";
    m.destination = "station";
    m.mode = "standing";
    m.source = "web_news";
    m.subject = "harbour";
    m.revision = sha256_hex("site");
    m.approval = {"release", sha256_hex("terms"), "2034-04-01T00:00:00Z", "required", false, false};
    m.format = "ghimera.external-item/2";
    m.records = 1;
    m.sequence = 1;
    m.objects = {{"items", "feed/edition.items.jsonl.gz", sha256_hex("edition"), 123, {}, 0},
                 {"raw", "raw/article.gz", sha256_hex("gzip"), 110, sha256_hex("original"), 1000}};
    return m;
}
}  // namespace

TEST(publication_manifest_binds_producer_approval_and_content) {
    auto m = sample_manifest();
    auto bytes = m.bytes();
    auto other = publication::Manifest::parse(bytes);
    CHECK_EQ(m.id(), other.id());
    CHECK_EQ(bytes, other.bytes());
    CHECK_EQ(m.transferred(), 233);
    CHECK_EQ(publication::completion_key(91), "complete/00000000000000000091.json");
    ++other.sequence;
    CHECK_EQ(m.id(), other.id());
    CHECK(other.bytes() != bytes);
    other.producer = "beta";
    CHECK(other.id() != m.id());
    other = m;
    other.approval.id = "reapproved";
    CHECK(other.id() != m.id());
    other = m;
    other.objects.back().original_sha256 = sha256_hex("changed");
    CHECK(other.id() != m.id());
    CHECK_THROWS(publication::Manifest::parse(replace_all(bytes, "alpha", "bravo")));
    CHECK_THROWS(publication::Manifest::parse(replace_all(bytes, "publication/1", "publication/2")));
    CHECK_THROWS(publication::Manifest::parse(replace_all(bytes, "objects/", "other/")));
    CHECK_THROWS(publication::Manifest::parse(replace_all(bytes, "\"records\":1", "\"records\":1,\"records\":1")));
}

TEST(publication_manifest_refuses_ambiguous_or_unauthorized_members) {
    auto m = sample_manifest();
    m.approval.originals = "digest";
    CHECK_THROWS(m.bytes());
    m.approval.originals = "available";
    m.objects.back().role = "media";
    CHECK_THROWS(m.bytes());
    m = sample_manifest();
    m.objects.push_back(m.objects.back());
    CHECK_THROWS(m.bytes());
    m = sample_manifest();
    for (const auto& path : {"../raw", "root/../name", "/root", "a//b", "a/./b", "a%2Fb", "x?y", ""}) {
        m.objects.front().name = path;
        CHECK_THROWS(m.bytes());
    }
    m = sample_manifest();
    m.format = "ghimera.external-item/3";
    CHECK_THROWS(m.bytes());
    m = sample_manifest();
    m.subject = "../alpha";
    CHECK_THROWS(m.bytes());
    CHECK_THROWS(publication::completion_key(0));
}

std::string temp_dir();
json::Value valid_item();

TEST(publication_verifies_a_complete_stream_without_local_state_or_original_host) {
    namespace fs = std::filesystem;
    using namespace publication;
    using ai::fields;
    const fs::path base(temp_dir());
    const auto spool = base / "private";
    const auto stream = base / "external" / "alpha" / "station";
    make_dirs((spool / "raw/forum_web").string());
    const std::string original(131072, 'x');
    const auto hash = sha256_hex(original), key = "raw/forum_web/" + hash + ".html.gz";
    write_file_atomic(spool / key, gzip_deterministic(original));
    auto m = sample_manifest();
    m.source = "forum_web";
    m.objects.clear();
    auto row = valid_item();
    row.set("watch",
            fields({{"watch_id", m.subject}, {"spec_sha256", m.revision}, {"run_id", "probe"}, {"body_sha256", hash}}));
    row.find("provider_record")->set("raw", fields({{"sha256", hash}, {"key", key}, {"bytes", original.size()}}));
    auto payload = gzip_deterministic(item_line(row) + "\n");
    const auto batch = fields(
        {{"key", "one.items.jsonl.gz"}, {"sha256", sha256_hex(payload)}, {"bytes", payload.size()}, {"items", 1}});
    write_file_atomic(spool / batch.str("key"), payload);
    auto local = [&](const Member& obj) { return spool / obj.name; };
    inventory(m, batch, local);
    CHECK_EQ(m.objects.size(), 2U);
    CHECK_EQ(verify(m, local).originals, 1);
    auto destination = published(stream);
    for (const auto& part : m.objects) {
        make_dirs(destination(part).parent_path());
        fs::copy_file(local(part), destination(part));
    }
    fs::rename(spool, base / "disconnected");
    make_dirs(stream / "complete");
    write_file_atomic(stream / completion_key(1), m.bytes());
    CHECK_EQ(verify_stream(stream, 0, 0).integer("records"), 1);
    CHECK_THROWS(verify_stream(stream, 0, 2));
    auto unrelated = m;
    unrelated.sequence = 3;
    write_file_atomic(stream / completion_key(3), unrelated.bytes());
    CHECK_THROWS(verify_stream(stream, 0, 0));
    CHECK_EQ(verify_stream(stream, 0, 1).integer("deliveries"), 1);
    unrelated.sequence = 2;
    write_file_atomic(stream / completion_key(2), unrelated.bytes());
    CHECK_THROWS(verify_stream(stream, 0, 2));
    m.objects.pop_back();
    CHECK_THROWS(verify(m, destination));
    m = Manifest::parse(read_file(stream / completion_key(1)));
    const auto path = destination(m.objects.back());
    auto body = read_file(path);
    body[body.size() / 2] ^= 1;
    write_file_atomic(path, body);
    CHECK_THROWS(verify_stream(stream, 0, 1));
    fs::remove(path);
    CHECK_THROWS(verify_stream(stream, 0, 1));
    fs::create_symlink(base / "disconnected" / key, path);
    CHECK_THROWS(verify_stream(stream, 0, 1));
    fs::remove_all(base);
}

TEST(publication_gzip_bounds_and_sensitive_fields_are_enforced) {
    using namespace publication;
    const auto dir = temp_dir(), path = dir + "/object";
    const auto first = gzip_deterministic("first");
    write_file_atomic(path, first);
    auto discard = [](auto) {};
    CHECK_THROWS(read_gzip(path, first.size(), 4, discard));
    CHECK_EQ(read_gzip(path, first.size(), 5, discard), sha256_hex(first));
    write_file_atomic(path, first + first);
    CHECK_THROWS(read_gzip(path, 2 * first.size(), 10, discard));
    write_file_atomic(path, first.substr(0, first.size() - 1));
    CHECK_THROWS(read_gzip(path, first.size() - 1, 5, discard));
    CHECK_THROWS(check_disclosure(ai::fields({{"nested", ai::fields({{"Authorization", "private"}})}})));
    CHECK_THROWS(check_disclosure("https://example.test/asset?X-Amz-Signature=private"));
    CHECK_THROWS(check_disclosure("https://user:pass@example.test/"));
    std::filesystem::remove_all(dir);
}
