#include "artifact_reader.hpp"
#include "url.hpp"
#include "util.hpp"
#include "record_json.hpp"

#include <openssl/evp.h>
#include <zlib.h>
#include <charconv>
#include <map>
#include <sstream>

namespace ghn::artifacts {
std::string inflate_member(std::string_view input, long long& left, size_t& used) {
    z_stream stream{};
    stream.next_in = reinterpret_cast<Bytef*>(const_cast<char*>(input.data()));
    stream.avail_in = static_cast<uInt>(input.size());
    ensure(inflateInit2(&stream, 31) == Z_OK, "gzip_unavailable");
    struct Close {
        z_stream& s;
        ~Close() { inflateEnd(&s); }
    } close{stream};
    std::string out;
    int code = Z_OK;
    while (code == Z_OK) {
        unsigned char buf[32768];
        stream.next_out = buf;
        stream.avail_out = sizeof(buf);
        code = inflate(&stream, Z_NO_FLUSH);
        auto size = sizeof(buf) - stream.avail_out;
        left -= static_cast<long long>(size);
        ensure(left >= 0, "artifact_expansion_limit");
        out.append(reinterpret_cast<const char*>(buf), size);
    }
    ensure(code == Z_STREAM_END && stream.total_in, "gzip_corrupt");
    used = stream.total_in;
    return out;
}

namespace {
using Map = std::map<std::string, std::string>;
long long number(std::string_view value) {
    long long n = 0;
    auto end = value.data() + value.size();
    auto r = std::from_chars(value.data(), end, n);
    ensure(r.ec == std::errc{} && r.ptr == end && n >= 0, "archive_bad_number");
    return n;
}
std::string field(const Map& m, const std::string& name) {
    auto it = m.find(name);
    ensure(it != m.end() && !it->second.empty(), "archive_missing_field");
    return it->second;
}
void check_digest(std::string expected, const std::string& bytes) {
    if (expected.empty() || expected == "-") return;
    expected = ascii_lower(expected);
    const auto colon = expected.find(':');
    const auto algo = colon == std::string::npos ? (expected.size() == 32 || expected.size() == 40 ? "sha1" : "sha256")
                                                 : expected.substr(0, colon);
    ensure(algo == "sha1" || algo == "sha256", "archive_digest_unsupported");
    if (colon != std::string::npos) expected.erase(0, colon + 1);
    unsigned char data[EVP_MAX_MD_SIZE];
    unsigned size = 0;
    ensure(EVP_Digest(bytes.data(), bytes.size(), data, &size, algo == "sha1" ? EVP_sha1() : EVP_sha256(), nullptr) ==
               1,
           "archive_digest_unavailable");
    std::string hex, base32;
    unsigned bits = 0, n = 0;
    constexpr char alphabet[] = "abcdefghijklmnopqrstuvwxyz234567";
    for (unsigned i = 0; i < size; i++) {
        auto b = data[i];
        hex += "0123456789abcdef"[b >> 4];
        hex += "0123456789abcdef"[b & 15];
        bits = (bits << 8) | b;
        n += 8;
        while (n >= 5) {
            n -= 5;
            base32 += alphabet[(bits >> n) & 31];
        }
    }
    if (n) base32 += alphabet[(bits << (5 - n)) & 31];
    ensure(expected == hex || expected == base32, "archive_digest_mismatch");
}

struct Index {
    std::string name, url, stamp, digest;
    Range range{};
};
Index index_line(const std::string& line, const std::vector<std::string>& columns, bool json) {
    std::istringstream row(line);
    Index index;
    std::string key;
    if (json) {
        row >> key >> index.stamp;
        std::string rest;
        std::getline(row, rest);
        auto entry = parse_json(rest);
        index.url = entry.str("url");
        index.name = entry.str("filename");
        index.digest = entry.str("digest");
        auto coordinate = [&](const char* name) {
            auto* pos = entry.find(name);
            ensure(pos, "archive_index_invalid");
            ensure(pos->is_int() || pos->is_string(), "archive_index_invalid");
            return pos->is_int() ? pos->as_int() : number(pos->as_string());
        };
        index.range = {coordinate("offset"), coordinate("length")};
    } else {
        Map map;
        for (const auto& column : columns) {
            std::string value;
            ensure(bool(row >> value), "archive_index_invalid");
            map[column] = value;
        }
        ensure(!(row >> key), "archive_index_invalid");
        index.name = field(map, "g");
        index.url = field(map, "a");
        index.stamp = field(map, "b");
        index.range = {number(field(map, "V")), number(field(map, "S"))};
        index.digest = map["k"];
    }
    ensure(!index.url.empty() && index.stamp.size() == 14, "archive_index_invalid");
    return index;
}
Map headers(std::string_view& source) {
    auto boundary = source.find("\r\n\r\n");
    ensure(boundary != source.npos && boundary < 65536, "archive_incomplete_header");
    auto block = source.substr(0, boundary + 2);
    source.remove_prefix(boundary + 4);
    Map values;
    while (!block.empty()) {
        const auto end = block.find("\r\n");
        auto line = block.substr(0, end);
        block.remove_prefix(end + 2);
        if (values.empty())
            values[""] = std::string(line);
        else {
            auto colon = line.find(':');
            ensure(colon != line.npos && colon > 0, "archive_invalid_header");
            const auto name = ascii_lower(std::string(line.substr(0, colon)));
            if (name == "content-length" || name.starts_with("warc-"))
                ensure(!values.contains(name), "archive_ambiguous_header");
            values[name] = py_strip(std::string(line.substr(colon + 1)));
        }
    }
    return values;
}
struct Capture {
    std::string id, target, time, payload, ref, mime;
    const Capture* original = nullptr;
    int depth = 0;
    Value info = Value::object();
};
Capture decode(std::string_view& input) {
    auto meta = headers(input);
    ensure(meta[""] == "WARC/1.1" || meta[""] == "WARC/1.0", "archive_version");
    auto length = number(field(meta, "content-length"));
    ensure(static_cast<size_t>(length) <= input.size(), "archive_truncated");
    auto block = input.substr(0, length);
    input.remove_prefix(length);
    ensure(input.starts_with("\r\n\r\n"), "archive_truncated");
    input.remove_prefix(4);
    check_digest(meta["warc-block-digest"], std::string(block));
    ensure(!meta.contains("warc-truncated"), "archive_truncated");
    auto type = field(meta, "warc-type");
    if (type != "response" && type != "resource" && type != "revisit") return {};
    Capture c;
    c.id = field(meta, "warc-record-id");
    c.target = field(meta, "warc-target-uri");
    c.time = field(meta, "warc-date");
    ensure(c.id.starts_with("<") && c.id.ends_with(">") && c.id.size() <= 512 && parse_date(c.time).has_value(),
           "archive_identity");
    if (type == "revisit") c.ref = field(meta, "warc-refers-to");
    if (type != "resource" && !block.empty()) {
        auto http = headers(block);
        ensure(http[""].starts_with("HTTP/"), "archive_http_invalid");
        c.info.set("status", http[""]);
        c.mime = http["content-type"];
        if (http.contains("last-modified")) c.info.set("last_modified", http["last-modified"]);
        if (c.ref.empty() && http.contains("content-length"))
            ensure(static_cast<size_t>(number(http["content-length"])) == block.size(), "archive_truncated");
    } else
        c.mime = meta["content-type"];
    c.payload = std::string(block);
    c.info.set("type", type);
    c.info.set("published_digest", meta["warc-payload-digest"]);
    return c;
}
struct Walker {
    Session& s;
    std::map<std::string, Capture> seen;
    long long count = 0;
    struct Deferred {
        Capture capture;
        File file;
        Index index;
    };
    std::vector<Deferred> deferred;
    void publish(const File& f, Capture c, const Index* index) {
        if (!c.ref.empty()) {
            auto previous = seen.find(c.ref);
            ensure(c.id != c.ref && previous != seen.end(), "archive_unresolved_revisit");
            const auto& parent = previous->second;
            c.depth = 1 + parent.depth;
            ensure(c.depth <= 16, "archive_revisit_depth");
            c.original = parent.original ? parent.original : &parent;
            c.mime = c.original->mime;
            c.info.set("refers_to", c.ref);
            c.info.set("ref_source_sha256", parent.info.str("source_sha256"));
        }
        const auto& payload = c.original ? c.original->payload : c.payload;
        check_digest(c.info.str("published_digest"), payload);
        if (index) check_digest(index->digest, payload);
        c.info.set("source_sha256", f.raw.sha256);
        c.info.set("payload_sha256", sha256_hex(payload));
        c.info.set("record_id", c.id);
        c.info.set("target", c.target);
        c.info.set("captured_at", c.time);
        c.info.set("mime", c.mime);
        if (auto old = seen.find(c.id); old != seen.end()) {
            ensure(old->second.info.str("record_sha256") == c.info.str("record_sha256"), "archive_identity_conflict");
            return;
        }
        std::string text;
        if (c.mime.starts_with("text/") || c.mime.starts_with("application/json")) {
            if (c.mime.starts_with("text/html"))
                text = extract_item(payload, c.mime, c.target, "", "", s.visit.site.extraction).body;
            else
                text = utf8_sanitize(payload);
        }
        s.emit(f, c.id, std::move(text), c.info);
        seen.emplace(c.id, std::move(c));
    }
    void ingest(const File& f, const Index* index = nullptr, const std::string& key = {},
                const std::string& line = {}) {
        std::string_view data = f.raw.body;
        long long records = 0;
        std::vector<Capture> pending;
        while (!data.empty()) {
            s.progress();
            const auto member = f.raw.body.size() - data.size();
            std::string inflated;
            bool gzip = data.starts_with("\x1f\x8b");
            if (gzip) {
                size_t used = 0;
                inflated = inflate_member(data, s.expanded, used);
                s.visit.count("artifact_expanded_bytes", static_cast<int>(inflated.size()));
                data.remove_prefix(used);
            }
            auto body = gzip ? std::string_view(inflated) : data;
            auto original_size = body.size();
            while (!body.empty()) {
                s.progress();
                ensure(++count <= s.settings.integer("max_objects"), "artifact_object_limit");
                const auto offset = original_size - body.size();
                auto before = body;
                auto c = decode(body);
                ++records;
                if (index)
                    ensure(body.empty() && data.size() == (gzip ? 0 : original_size) && records == 1,
                           "archive_index_mismatch");
                if (c.id.empty() || c.target != s.settings.str("target")) {
                    ensure(!index, "archive_index_mismatch");
                    continue;
                }
                if (index) {
                    std::string stamp;
                    for (auto ch : c.time)
                        if (ch >= '0' && ch <= '9' && stamp.size() < 14) stamp += ch;
                    ensure(index->stamp == stamp, "archive_index_mismatch");
                    c.info.set("index_sha256", key);
                    c.info.set("index_entry", line);
                    c.info.set("offset", index->range.start);
                    c.info.set("length", index->range.size);
                } else {
                    c.info.set("member", static_cast<long long>(member));
                    c.info.set("record_offset", static_cast<long long>(offset));
                }
                c.info.set("record_sha256", sha256_hex(std::string(before.substr(0, before.size() - body.size()))));
                if (!c.ref.empty() && !seen.contains(c.ref)) {
                    if (index)
                        deferred.push_back({std::move(c), f, *index});
                    else
                        pending.push_back(std::move(c));
                } else
                    publish(f, std::move(c), index);
            }
            if (!gzip) data = body;
        }
        for (int pass = 0; !pending.empty() && pass < 16; ++pass) {
            const auto old = pending.size();
            std::erase_if(pending, [&](Capture& c) {
                if (!seen.contains(c.ref)) return false;
                publish(f, std::move(c), nullptr);
                return true;
            });
            if (pending.size() == old) break;
        }
        ensure(pending.empty(), "archive_unresolved_revisit");
        ensure(records > 0, "archive_empty_record");
    }
    void finish_index() {
        // Each retained range has already consumed its transfer and expansion budgets.
        for (int pass = 0; !deferred.empty() && pass < 16; ++pass) {
            auto ready = std::erase_if(deferred, [&](Deferred& row) {
                s.progress();
                if (!seen.contains(row.capture.ref)) return false;
                publish(row.file, std::move(row.capture), &row.index);
                return true;
            });
            if (!ready) break;
        }
        ensure(deferred.empty(), "archive_unresolved_revisit");
    }
};
}  // namespace
void archive(Session& s) {
    const auto target = s.settings.str("target");
    ensure(s.visit.gate(target).ok, "archive_target_refused");
    auto source = s.fetch();
    Walker reader{s, {}, 0, {}};
    if (s.settings.str("format") == "warc") return reader.ingest(source);
    s.visit.count("artifact_scanned_bytes", static_cast<int>(source.raw.body.size()));
    std::istringstream lines(std::move(source.raw.body));
    std::vector<std::string> columns = {"N", "b", "a", "m", "s", "k", "r", "M", "S", "V", "g"};
    std::string line;
    long long n = 0;
    std::set<std::string> selections;
    while (std::getline(lines, line)) {
        if (line.empty()) continue;
        ensure(++n <= s.settings.integer("max_objects") && line.size() <= 16384, "archive_index_limit");
        if (line.starts_with(" CDX ") || line.starts_with("CDX ")) {
            std::istringstream header(line);
            std::string col;
            header >> col;
            columns.clear();
            while (header >> col)
                columns.push_back(col);
            continue;
        }
        auto entry = index_line(line, columns, s.settings.str("format") == "cdxj");
        if (entry.url != target) continue;
        auto selection =
            json::dump(json::Array{entry.name, entry.range.start, entry.range.size, entry.stamp, entry.digest});
        if (!selections.insert(std::move(selection)).second) {
            s.visit.count("archive_duplicate_range");
            continue;
        }
        auto data = s.fetch(entry.name, entry.range);
        reader.ingest(data, &entry, source.raw.sha256, line);
    }
    ensure(n > 0, "archive_index_empty");
    reader.finish_index();
}
}  // namespace ghn::artifacts
