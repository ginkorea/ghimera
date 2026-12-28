#include "publication_manifest.hpp"
#include "publication_codec.hpp"
#include "publication_policy.hpp"
#include "publication_queue.hpp"
#include "publication_worker.hpp"
#include <sstream>
#include <sys/file.h>
#include "private_store.hpp"
#include "state.hpp"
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
    m.installation_sha256 = sha256_hex("identity");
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

TEST(publication_codec_restores_precise_original_records) {
    using namespace publication;
    const std::vector<RowGroup> input{
        {sha256_hex("first"), 19, 2,
         R"({"i":9007199254740993,"n":null,"x":[0,0,1],"at":"2013-03-02T12:15:18.123456789+05:45"})"
         "\n"
         R"({ "i":-9223372036854775808,"x":[],"y":-0.00,"z":1.234567890123456789e-77 })"
         "\n"},
        {sha256_hex("second"), 20, 2,
         R"({"i":0,"n":"","x":[{"a":null},{},{}],"s":"Σ 서울"})"
         "\n"
         R"({"item_id":"port","version":9223372036854775807})"
         "\n"}};
    const auto bytes = input[0].jsonl.size() + input[1].jsonl.size();
    for (const std::string codec : {"jsonl-zstd", "parquet-zstd", "invalid"}) {
        if (!archive_supported(codec)) {
            CHECK_THROWS(encode_rows(codec, input));
            continue;
        }
        const auto data = encode_rows(codec, input);
        if (codec == "parquet-zstd") CHECK(data.starts_with("PAR1") && data.ends_with("PAR1"));
        auto copy = input;
        for (auto& group : copy)
            group.jsonl.clear();
        decode_rows(codec, data, bytes, copy);
        CHECK(input == copy);
        CHECK_THROWS(decode_rows(codec, data + "x", bytes, copy));
        CHECK_THROWS(decode_rows(codec, data.substr(0, data.size() - 1), bytes, copy));
        CHECK_THROWS(decode_rows(codec, data, bytes - 1, copy));
        CHECK_THROWS(decode_rows(codec, data, archive_max_bytes + 1, copy));
        copy = input;
        if (codec == "parquet-zstd") {
            std::swap(copy.front().delivery, copy.back().delivery);
            CHECK_THROWS(decode_rows(codec, data, bytes, copy));
        }
        copy[0].rows = archive_max_rows;
        CHECK_THROWS(encode_rows(codec, copy));
        copy = input;
        copy.back().jsonl.pop_back();
        CHECK_THROWS(encode_rows(codec, copy));
    }
}

TEST(publication_manifest_binds_producer_approval_and_content) {
    auto m = sample_manifest();
    auto bytes = m.bytes();
    auto other = publication::Manifest::parse(bytes);
    CHECK_EQ(m.id(), other.id());
    CHECK_EQ(bytes, other.bytes());
    CHECK_EQ(m.transferred(), 233);
    CHECK_EQ(publication::completion_key(91), "complete/00000000000000000091.json");
    ++other.sequence;
    CHECK_THROWS(other.bytes());
    other.previous_manifest_sha256 = sha256_hex(bytes);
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
    CHECK_THROWS(verify_stream(stream, 0, 1));
    write_file_atomic(stream / "producer.json", replace_all(m.owner(), m.installation_sha256, sha256_hex("foreign")));
    CHECK_THROWS(verify_stream(stream, 0, 1));
    write_file_atomic(stream / "producer.json", m.owner());
    CHECK_THROWS(verify_stream(stream, 1, 0, sha256_hex("fork")));
    CHECK_EQ(verify_stream(stream, 1, 0, sha256_hex(m.bytes())).integer("deliveries"), 0);
    CHECK_EQ(verify_stream(stream, 0, 0).integer("records"), 1);
    CHECK_THROWS(verify_stream(stream, 0, 2));
    auto unrelated = m;
    unrelated.sequence = 3;
    unrelated.previous_manifest_sha256 = sha256_hex(m.bytes());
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

TEST(publication_recovers_only_verified_legacy_artifact_lengths) {
    using namespace publication;
    using ai::fields;
    const std::filesystem::path spool(temp_dir());
    const std::string input = "{\"id\":1}\n";
    const auto hash = sha256_hex(input), key = "raw/forum_web/" + hash + ".bin.gz";
    make_dirs(spool / "raw/forum_web");
    write_file_atomic(spool / key, gzip_deterministic(input));
    auto local = [&](const Member& obj) { return spool / obj.name; };
    auto check = [&](const std::string& version, long long bytes, long long length, const std::string& digest) {
        auto m = sample_manifest();
        m.source = "forum_web";
        m.objects.clear();
        auto row = valid_item();
        row.set(
            "watch",
            fields(
                {{"watch_id", m.subject}, {"spec_sha256", m.revision}, {"run_id", "import"}, {"body_sha256", hash}}));
        auto* origin = row.find("provenance");
        origin->set("collector", kCollector);
        origin->set("version", version);
        auto* provider = row.find("provider_record");
        provider->set("raw", fields({{"sha256", hash}, {"key", key}, {"bytes", bytes}}));
        provider->set("artifact", fields({{"source_sha256", digest}, {"source_bytes", length}, {"locator", "file#1"}}));
        const auto payload = gzip_deterministic(item_line(row) + "\n");
        const auto batch = fields({{"key", "batch.items.jsonl.gz"},
                                   {"sha256", sha256_hex(payload)},
                                   {"bytes", payload.size()},
                                   {"items", 1}});
        write_file_atomic(spool / batch.str("key"), payload);
        inventory(m, batch, local);
        CHECK_EQ(verify(m, local).originals, 1);
        CHECK_EQ(m.objects.back().original_bytes, static_cast<long long>(input.size()));
        CHECK_EQ(read_file(spool / batch.str("key")), payload);
    };
    check("0.6.0", 0, input.size(), hash);
    check(kVersion, input.size(), input.size(), hash);
    CHECK_THROWS(check(kVersion, 0, input.size(), hash));
    CHECK_THROWS(check("0.6.0", 1, input.size(), hash));
    CHECK_THROWS(check("0.6.0", 0, input.size() - 1, hash));
    CHECK_THROWS(check("0.6.0", 0, input.size(), sha256_hex("other")));
    std::filesystem::remove_all(spool);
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
    CHECK_THROWS(check_disclosure("https://example.test/asset?%2573ig=private"));
    CHECK_THROWS(check_disclosure("https://example.test/asset?X-Goog-Credential=private"));
    CHECK_THROWS(check_disclosure("file:/tmp/private"));
    CHECK_THROWS(check_disclosure("/home/reader/private"));
    CHECK_THROWS(check_disclosure(ai::fields({{"apiKey", "private"}})));
    CHECK_THROWS(check_disclosure(json::parse(R"({"headers":[["Set-Cookie","private"]]})")));
    CHECK_THROWS(check_disclosure(json::parse(R"({"headers":[{"name":"X-Api-Key","value":"private"}]})")));
    check_disclosure("https://example.test/home/reader?issue=2%2B3");
    check_disclosure("Sales rose by 12% in the first quarter.");
    OriginalDisclosure scan;
    scan.accept("link to https://example.test/asset?X-Amz-");
    CHECK_THROWS(scan.accept("Signature=private"));
    CHECK_THROWS(OriginalDisclosure{}.accept(R"({"accessToken":"private"})"));
    CHECK_THROWS(OriginalDisclosure{}.accept("HTTP/1.1 200 OK\r\nSet-Cookie: private\r\n"));
    OriginalDisclosure{}.accept(std::string(66666, '\x92'));
    std::filesystem::remove_all(dir);
}

namespace {
namespace fs = std::filesystem;
using namespace publication;

struct Installation {
    fs::path root = temp_dir(), config = root / "service.json", state = root / "db", out = root / "out",
             remote = root / "receiver";
    Installation() {
        for (const auto& path : {state, out, remote}) {
            fs::create_directory(path);
            fs::permissions(path, fs::perms::owner_all);
        }
        write();
    }
    ~Installation() { fs::remove_all(root); }
    void write(std::string prefix = "active/", std::string subject = "harbour") const {
        using ai::fields;
        auto targets = json::Value::array(), grants = json::Value::array();
        targets.push(fields({{"id", "station"}, {"directory", remote.string()}, {"prefix", prefix}}));
        grants.push(fields({{"mode", "standing"},
                            {"id", "release"},
                            {"subject", subject},
                            {"source", "web_news"},
                            {"revision", sha256_hex("site")},
                            {"destination", "station"},
                            {"expires_at", "2034-04-01T00:00:00Z"},
                            {"originals", "required"}}));
        write_file_atomic(config, json::dump(fields({{"schema", "ghimera.publication-config/1"},
                                                     {"producer", "alpha"},
                                                     {"state", state.string()},
                                                     {"out", out.string()},
                                                     {"max_pending", 2},
                                                     {"destinations", targets},
                                                     {"grants", grants}})));
    }
    Policy provision() const {
        auto p = Policy::load(config);
        auto review = p.prepare();
        State db(state);
        Ledger(db).install(p);
        p.approve(review.str("review_sha256"));
        p.check_active();
        return p;
    }
};
}  // namespace

TEST(publication_archive_requires_separate_explicit_scope) {
    Installation files;
    const auto plain = files.provision();
    auto m = plain.select("standing", "web_news", "harbour", sha256_hex("site")).value();
    CHECK_THROWS(plain.authorize_archive(m));
    auto config = json::parse(read_private_file(files.config, 4096));
    auto update = [&](const std::string& name, const std::string& codec) {
        auto grants = json::Value::array();
        grants.push(name);
        config.set("archive", ai::fields({{"encoding", codec}, {"grants", grants}}));
        write_file_atomic(files.config, json::dump(config));
    };
    update("release", "unspecified");
    CHECK_THROWS(Policy::load(files.config));
    update("other", "jsonl-zstd");
    CHECK_THROWS(Policy::load(files.config));
    for (const std::string codec : {"jsonl-zstd", "parquet-zstd"}) {
        update("release", codec);
        if (!archive_supported(codec)) {
            CHECK_THROWS(Policy::load(files.config));
            continue;
        }
        auto policy = Policy::load(files.config);
        CHECK_THROWS(policy.authorize_archive(m));
        CHECK(!policy.archive->automatic);
        policy.approve(policy.review().str("review_sha256"));
        policy.authorize_archive(m);
        files.write();
        CHECK_THROWS(policy.authorize_archive(m));
        plain.authorize(m);
    }
}

TEST(publication_approvals_bind_the_revision_recipient_and_storage) {
    Installation files;
    auto p = Policy::load(files.config);
    CHECK_THROWS(p.check_storage());
    const auto review = p.prepare();
    CHECK_THROWS(p.check_active());
    CHECK_THROWS(p.approve(sha256_hex("blind")));
    p.approve(review.str("review_sha256"));
    p.check_active();
    const auto revision = sha256_hex("site");
    CHECK_THROWS(p.select("standing", "web_news", "harbour", sha256_hex("other")));
    CHECK(!p.select("request", "web_news", "req-1", revision));
    CHECK(!p.select("mission", "web_news", "harbour", revision));
    const auto m = p.select("standing", "web_news", "harbour", revision).value();
    CHECK_EQ(p.authorize(m).stream(p.producer), "active/portable/v1/alpha/station/");
    auto widened = m;
    widened.approval.media = true;
    CHECK_THROWS(p.authorize(widened));
    files.write("replacement/");
    CHECK_THROWS(p.authorize(m));
    auto changed = Policy::load(files.config);
    CHECK_THROWS(changed.approve(review.str("review_sha256")));
    CHECK_THROWS(changed.authorize(*changed.select("standing", "web_news", "harbour", revision)));
    files.write();
    fs::rename(files.remote, files.root / "detached");
    CHECK_THROWS(p.authorize(m));
    CHECK(!fs::exists(files.remote));
    fs::create_directory(files.remote, files.out);
    CHECK_THROWS(p.authorize(m));
    CHECK_THROWS(p.approve(review.str("review_sha256")));
    fs::rename(files.out, files.root / "old");
    CHECK_THROWS(p.check_storage());
    CHECK(!fs::exists(files.out));
    fs::create_directory(files.out, files.state);
    CHECK_THROWS(p.prepare());
    CHECK_THROWS(p.check_active());
}

TEST(publication_policy_refuses_ambiguous_and_unsafe_configurations) {
    Installation files;
    files.write("../secret/");
    CHECK_THROWS(Policy::load(files.config));
    files.write("new/", "");
    CHECK_THROWS(Policy::load(files.config));
    files.write();
    std::string original = read_file(files.config);
    for (auto n : {"0", "5", "true"}) {
        write_file_atomic(files.config, replace_all(original, "\"max_pending\":",
                                                    std::string("\"directory_workers\":") + n + ",\"max_pending\":"));
        CHECK_THROWS(Policy::load(files.config));
    }
    for (const auto* limit :
         {R"("max_pending":0)", R"("max_pending":3)", R"("max_bytes":1073741825)", R"("max_bytes":false)"}) {
        write_file_atomic(files.config,
                          replace_all(original, R"("directory":)", std::string(limit) + R"(,"directory":)"));
        CHECK_THROWS(Policy::load(files.config));
    }
    write_file_atomic(files.config, replace_all(original, files.remote.string(), files.state.string() + "/delivery"));
    CHECK_THROWS(Policy::load(files.config));
    write_file_atomic(files.config, replace_all(original, "\"standing\"", "\"request\""));
    CHECK_THROWS(Policy::load(files.config));
    write_file_atomic(files.config, replace_all(original, "2034-", "2001-"));
    auto p = Policy::load(files.config);
    auto review = p.prepare();
    CHECK_THROWS(p.approve(review.str("review_sha256")));
    CHECK_THROWS(p.select("standing", "web_news", "harbour", sha256_hex("site")));
    write_file_atomic(files.config, replace_all(original, "\"producer\":", R"("password":"unexpected","producer":)"));
    CHECK_THROWS(Policy::load(files.config));
}

TEST(publication_destination_limits_count_pending_bytes_and_release_capacity_on_verification) {
    Installation files;
    auto p = files.provision();
    State state(files.state);
    Ledger queue(state);
    auto first = sample_manifest();
    first.approval = p.grants.front().approval;
    first.installation_sha256 = sha256_hex(p.installation());
    auto next = first;
    next.objects[0].sha256 = sha256_hex("next entry");
    const auto id = queue.enqueue(first, p);
    const auto bytes = queue.pending().bytes;
    const auto original = read_file(files.config);
    write_file_atomic(files.config, replace_all(original, R"("directory":)",
                                                R"("max_bytes":)" + std::to_string(bytes + 10) + R"(,"directory":)"));
    const auto limited = Policy::load(files.config);
    limited.check_active();
    const auto held = queue.pending(limited.limits);
    CHECK(!held.full(limited.limits));
    CHECK(!held.full(limited.limits, "station", 10));
    CHECK(held.full(limited.limits, "station", 11));
    CHECK(!held.full(limited.limits, "other", 11));
    CHECK_EQ(queue.enqueue(first, limited), id);
    CHECK_THROWS(queue.enqueue(next, limited));
    CHECK_EQ(queue.pending().deliveries, 1);
    CHECK_EQ(queue.pending().bytes, bytes);
    CHECK_EQ(queue.ticket(id).manifest.sequence, 1);

    auto sending = queue.ticket(id);
    queue.begin(sending);
    queue.published(sending);
    queue.verified(sending);
    CHECK_EQ(queue.pending(limited.limits).usage("station").bytes, 0);
    // The next manifest also carries its predecessor. A too-small cap
    // cannot silently waive that cost, even on an empty queue.
    CHECK_THROWS(queue.enqueue(next, limited));
    CHECK_EQ(queue.pending().deliveries, 0);
    write_file_atomic(files.config, original);
    const auto admitted = queue.enqueue(next, p);
    CHECK_EQ(queue.ticket(admitted).manifest.sequence, 2);
}

TEST(publication_atomic_queue_admission_pressure_and_reconciliation) {
    Installation files;
    const auto p = Policy::load(files.config);
    const auto initial = p.prepare();
    auto m = sample_manifest();
    m.approval = p.grants.front().approval;
    m.installation_sha256 = sha256_hex(p.installation());
    auto second = m;
    second.objects[0].sha256 = sha256_hex("other");
    auto third = m;
    third.objects[0].sha256 = sha256_hex("later");
    std::string id;
    {
        State state(files.state);
        Ledger queue(state);
        CHECK(!queue.installed());
        queue.install(p);
        p.approve(initial.str("review_sha256"));
        CHECK(queue.installed());
        state.stage_delivery("spool", m.source, "[]", 1, "", "", "", false, m.approval.sha256);
        auto pending = state.pending_deliveries("spool", m.source).front();
        CHECK_EQ(pending.publication_pin, m.approval.sha256);
        pending.count = 1;
        state.prepare_delivery(pending.id, 1, now_seconds());
        auto settle = [&] {
            state.settle_delivery(pending, 1);
            id = queue.enqueue(m, p);
        };
        state.transaction(settle, false);
        CHECK_EQ(queue.pending().deliveries, 0);
        CHECK(state.has_pending_delivery("spool", m.source));
        state.transaction(settle);
        CHECK(!state.has_pending_delivery("spool", m.source));
        CHECK_EQ(queue.enqueue(m, p), id);
        CHECK_EQ(queue.pending().deliveries, 1);
        auto first = queue.ticket(id);
        CHECK_EQ(first.wire, m.bytes());
        CHECK_EQ(queue.pending().bytes, static_cast<long long>(first.wire.size()) + m.transferred());
        auto small = p;
        small.limits.bytes = queue.pending().bytes + 5;
        CHECK_THROWS(queue.enqueue(second, small));
        auto next = queue.enqueue(second, p);
        CHECK_EQ(queue.ticket(next).manifest.sequence, 2);
        CHECK_EQ(queue.ticket(next).manifest.previous_manifest_sha256, sha256_hex(first.wire));
        CHECK(queue.pending().full(p.limits));
        CHECK_THROWS(queue.enqueue(third, p));
        CHECK_EQ(queue.enqueue(m, p), id);
        CHECK_THROWS(queue.verified(first));
        queue.defer(first, "recipient_unavailable", now_seconds() + 60);
        CHECK(queue.due(2).empty());
        queue.defer(first, "recipient_unavailable", now_seconds() - 0.01);
        CHECK_EQ(queue.due(1).at(0), id);
        first = queue.ticket(id);
        queue.begin(first);
        CHECK_THROWS(queue.begin(first));
        queue.published(first);
        CHECK_EQ(queue.ticket(id).status, "published");
    }
    State reopened(files.state);
    Ledger ledger(reopened);
    CHECK_EQ(ledger.due(2).size(), 2U);
    auto t = ledger.ticket(id);
    ledger.defer(t, "missing_member");
    CHECK_EQ(ledger.due(2).size(), 1U);
    CHECK_EQ(ledger.status(p.limits).integer("pending"), 2);
    t = ledger.ticket(id);
    ledger.begin(t);
    ledger.published(t);
    ledger.verified(t);
    t = ledger.ticket(id);
    CHECK(t.verified_at > 0);
    CHECK_THROWS(ledger.begin(t));
    CHECK_EQ(ledger.enqueue(m, p), id);
    CHECK_EQ(ledger.pending().deliveries, 1);
    auto next_id = ledger.enqueue(third, p);
    CHECK_EQ(ledger.ticket(next_id).manifest.sequence, 3);
    ledger.defer(ledger.ticket(next_id), "offline", now_seconds() + 300);
    CHECK_EQ(ledger.due(8).size(), 1U);
    files.write("changed/");
    auto renamed = files.provision();
    m.approval = renamed.grants.front().approval;
    CHECK_THROWS(ledger.enqueue(m, renamed));
}

TEST(publication_checkpoint_stops_at_the_first_unresolved_receipt) {
    Installation files;
    const auto p = files.provision();
    State state(files.state);
    Ledger queue(state);
    queue.install(p);
    auto item = sample_manifest();
    item.approval = p.grants.front().approval;
    item.installation_sha256 = sha256_hex(p.installation());
    const auto key = sha256_hex(item.producer + "/" + item.destination);
    const auto first = queue.ticket(queue.enqueue(item, p));
    item.objects[0].sha256 = sha256_hex("next edition");
    const auto next = queue.ticket(queue.enqueue(item, p));
    queue.begin(next);
    queue.published(next);
    queue.verified(next);
    const auto pending = queue.checkpoints();
    CHECK_EQ(pending.find(key)->integer("admitted"), 2);
    CHECK_EQ(pending.find(key)->integer("through"), 0);
    CHECK(pending.find(key)->str("last_manifest_sha256").empty());
    queue.begin(first);
    queue.published(first);
    queue.verified(first);
    const auto settled = queue.checkpoints();
    CHECK_EQ(settled.find(key)->integer("through"), 2);
    CHECK_EQ(settled.find(key)->str("last_manifest_sha256"), sha256_hex(next.wire));
}

TEST(publication_worker_readback_is_idempotent_and_refuses_lost_or_damaged_receipts) {
    using ai::fields;
    Installation files;
    write_file_atomic(files.config, replace_all(read_file(files.config), "web_news", "forum_web"));
    auto p = files.provision();
    auto m = p.grants.front();
    m.installation_sha256 = sha256_hex(p.installation());
    m.subject = "harbour";
    const std::string original = "Synthetic report.";
    const auto hash = sha256_hex(original), key = "raw/forum_web/" + hash + ".html.gz";
    make_dirs(files.out / "raw/forum_web");
    write_file_atomic(files.out / key, gzip_deterministic(original));
    auto row = valid_item();
    row.set("watch",
            fields({{"watch_id", m.subject}, {"spec_sha256", m.revision}, {"run_id", "probe"}, {"body_sha256", hash}}));
    row.find("provider_record")->set("raw", fields({{"sha256", hash}, {"key", key}, {"bytes", original.size()}}));
    auto payload = gzip_deterministic(item_line(row) + "\n");
    auto batch = fields(
        {{"key", "one.items.jsonl.gz"}, {"sha256", sha256_hex(payload)}, {"bytes", payload.size()}, {"items", 1}});
    write_file_atomic(files.out / batch.str("key"), payload);
    inventory(m, batch, p.local(m));
    State state(p.state);
    Ledger queue(state);
    const auto id = queue.enqueue(m, p);
    std::atomic<bool> stop = false;
    std::ostringstream output;
    Descriptor lock(::open(files.state.c_str(), O_DIRECTORY | O_RDONLY));
    CHECK(lock && !::flock(lock.get(), LOCK_EX | LOCK_NB));
    CHECK_THROWS(work(p, "run", {}, stop, output));
    lock.reset();
    CHECK_EQ(work(p, "run", {}, stop, output), 0);
    const auto t = queue.ticket(id);
    CHECK_EQ(t.status, "verified");
    CHECK_EQ(t.attempts, 1);
    CHECK(t.published_at > 0);
    auto stream = files.remote / p.destinations.at(m.destination).stream(p.producer);
    auto completion = stream / completion_key(1);
    CHECK_EQ(read_file(completion), t.wire);
    auto stamp = fs::last_write_time(completion);
    fs::remove(files.out / key);
    CHECK_EQ(work(p, "reconcile", id, stop, output), 0);
    CHECK(stamp == fs::last_write_time(completion));
    CHECK_EQ(queue.ticket(id).attempts, 1);
    const auto member = published(stream)(t.manifest.objects.front());
    write_file_atomic(member, std::string(payload.size(), 'Y'));
    CHECK_EQ(work(p, "reconcile", id, stop, output), 1);
    CHECK_EQ(queue.ticket(id).status, "held");
    CHECK_EQ(work(p, "run", {}, stop, output), 0);
    CHECK_EQ(read_file(member), std::string(payload.size(), 'Y'));
    write_file_atomic(member, payload);
    CHECK_EQ(work(p, "reconcile", id, stop, output), 0);
    fs::remove(completion);
    CHECK_EQ(work(p, "reconcile", id, stop, output), 1);
    CHECK(!fs::exists(completion));
    write_file_atomic(completion, t.wire);
    CHECK_EQ(work(p, "reconcile", id, stop, output), 0);
    CHECK_EQ(queue.ticket(id).verified_at, t.verified_at);
    CHECK_EQ(queue.pending().deliveries, 0);
    fs::rename(stream / "objects", stream / "disconnected");
    fs::create_directory_symlink(stream / "disconnected", stream / "objects");
    CHECK_THROWS(check_receipt(p, t));
}
