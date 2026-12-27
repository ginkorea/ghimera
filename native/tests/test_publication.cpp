#include "publication_manifest.hpp"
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
