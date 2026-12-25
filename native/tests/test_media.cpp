#include <fstream>

#include "fetch.hpp"
#include "item.hpp"
#include "media.hpp"
#include "sink.hpp"
#include "state.hpp"
#include "testing.hpp"
#include "util.hpp"

using namespace ghn;

std::string temp_dir();
json::Value valid_item();

namespace {

class MediaFixture {
public:
    const std::string dir = temp_dir();
    const std::string url = "https://media.example.test/attachment";
    DirectoryStore store{dir + "/out"};
    State state{dir + "/state", true};

    void record(const std::string& body) {
        make_dirs(dir + "/origin/bodies");
        write_file_atomic(dir + "/origin/bodies/body", body);
        index();
    }

    void index() {
        auto line = json::Value::object();
        line.set("url", url);
        line.set("status", 200);
        line.set("body", "body");
        auto headers = json::Value::object();
        headers.set("content-type", "text/html");
        line.set("headers", headers);
        write_file_atomic(dir + "/origin/index.jsonl", json::dump(line) + "\n");
    }

    Response read(std::FILE* file, long long max_bytes) {
        ++queries;
        ReplayTransport source(dir + "/origin");
        FetchRequest request;
        request.url = url;
        request.output = file;
        request.max_bytes = max_bytes;
        return source.get(request);
    }

    int queries = 0;
};

std::string be32(uint32_t v) {
    std::string bytes(4, '\0');
    for (size_t j = 0; j < 4; ++j) bytes[3 - j] = static_cast<char>(v >> (8 * j));
    return bytes;
}

std::string box(std::string_view type, const std::string& data) {
    return be32(static_cast<uint32_t>(data.size() + 8)) + std::string(type) + data;
}

}  // namespace

TEST(media_streams_a_bounded_preview_and_preserves_recorded_truncation) {
    MediaFixture f;
    const std::string original(262144, 'x');
    f.record(original);
    ReplayTransport origin(f.dir + "/origin");
    RecordingTransport recording(origin, f.dir + "/recorded");
    auto spool = anonymous_file(f.dir);
    FetchRequest request;
    request.url = f.url;
    request.output = spool.get();
    request.max_bytes = 125000;
    auto reply = recording.get(request);
    CHECK(reply.truncated);
    CHECK_EQ(reply.body.size(), size_t(4096));
    CHECK_EQ(reply.bytes, uint64_t(125000));
    CHECK_EQ(sha256_file(spool.get(), reply.bytes), sha256_hex(original.substr(0, 125000)));
    ReplayTransport replay(f.dir + "/recorded");
    request.max_bytes = 262144;
    reply = replay.get(request);
    CHECK(reply.truncated);
    CHECK_EQ(reply.bytes, uint64_t(125000));
    request.max_bytes = 8;
    reply = origin.get(request);
    CHECK_EQ(reply.bytes, uint64_t(8));
    CHECK_EQ(sha256_file(spool.get(), reply.bytes), sha256_hex("xxxxxxxx"));
}

TEST(media_checks_actor_before_fetch_and_stores_from_magic_bytes) {
    MediaFixture f;
    const std::string png = "\x89PNG\r\n\x1a\n" + std::string(125000, 'x');
    f.record(png);
    auto fetch = [&](std::FILE* spool, long long cap) { return f.read(spool, cap); };
    const MediaPosition position{0, 0, "image", f.url};
    auto held = capture_media(position, MediaDecision::withheld_person, fetch, f.dir, f.store, f.state);
    CHECK_EQ(held.str("outcome"), std::string("withheld_person"));
    CHECK(!held.has("url"));
    auto unknown = capture_media(position, MediaDecision::withheld_unreadable, fetch, f.dir, f.store, f.state);
    CHECK_EQ(unknown.str("outcome"), std::string("withheld_unreadable"));
    CHECK(!unknown.has("url"));
    CHECK_EQ(f.queries, 0);

    auto image = capture_media(position, MediaDecision::allow, fetch, f.dir, f.store, f.state);
    CHECK_EQ(image.str("outcome"), std::string("stored"));
    CHECK_EQ(image.str("content_type"), std::string("image/png"));
    CHECK_EQ(image.str("sha256"), sha256_hex(png));
    CHECK_EQ(f.store.read_sha256(image.str("key"), png.size()), image.str("sha256"));
    State reopened(f.dir + "/state");
    auto repeat = capture_media(position, MediaDecision::allow, fetch, f.dir, f.store, reopened);
    CHECK_EQ(repeat.str("outcome"), std::string("stored_dedup"));
    CHECK_EQ(repeat.str("key"), image.str("key"));
}

TEST(media_rejects_non_media_oversize_and_long_video_without_storing) {
    MediaFixture f;
    auto fetch = [&](std::FILE* spool, long long cap) { return f.read(spool, cap); };
    const MediaPosition video{0, 0, "video", f.url};
    const MediaPosition image{0, 0, "image", f.url};
    const auto actor = MediaDecision::allow;
    f.record("<html><body>Temporary error</body></html>");
    auto rejected = capture_media(image, actor, fetch, f.dir, f.store, f.state);
    CHECK_EQ(rejected.str("outcome"), std::string("not_media"));
    const auto length = [](int seconds) {
        return box("ftyp", "isom") + box("moov", box("mvhd", std::string(12, '\0') + be32(1000) +
                                                   be32(static_cast<uint32_t>(seconds) * 1000)));
    };
    f.record(length(601));
    rejected = capture_media(video, actor, fetch, f.dir, f.store, f.state);
    CHECK_EQ(rejected.str("outcome"), std::string("over_duration_cap"));
    CHECK(!rejected.has("sha256"));
    CHECK(!path_exists(f.dir + "/out/media"));
    f.record(length(600));
    auto admitted = capture_media(video, actor, fetch, f.dir, f.store, f.state);
    CHECK_EQ(admitted.str("outcome"), std::string("stored"));
    std::ofstream oversized(f.dir + "/origin/bodies/body", std::ios::binary | std::ios::trunc);
    oversized << "\x89PNG\r\n\x1a\n";
    oversized.seekp(32LL << 20);
    oversized.put('x');
    oversized.close();
    rejected = capture_media(image, actor, fetch, f.dir, f.store, f.state);
    CHECK_EQ(rejected.str("outcome"), std::string("too_large"));
    CHECK(!rejected.has("key"));
}

TEST(media_declines_a_content_address_already_occupied_by_wrong_bytes) {
    MediaFixture f;
    const std::string image = "GIF89a-synthetic";
    f.record(image);
    const auto sha = sha256_hex(image);
    const auto key = media_blob_key(sha);
    CHECK(f.store.put_new(key, std::string(image.size(), 'x'), "image/gif"));
    auto fetch = [&](std::FILE* spool, long long cap) { return f.read(spool, cap); };
    const auto held = capture_media({0, 0, "gif", f.url}, MediaDecision::allow, fetch, f.dir, f.store, f.state);
    CHECK_EQ(held.str("outcome"), std::string("store_failed"));
    CHECK(!held.has("sha256"));
    CHECK(!f.state.control_get("media_blobs:" + f.store.identity(), sha));
}
