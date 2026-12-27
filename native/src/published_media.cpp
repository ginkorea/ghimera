#include "artifact_reader.hpp"
#include "record_json.hpp"
#include "util.hpp"
#include <charconv>
#include <cmath>
#include <map>
#include <sstream>

namespace ghn::artifacts {
namespace {
using ai::fields;
long long decimal(std::string_view text, long long max = 1LL << 52) {
    long long n = 0;
    auto end = text.data() + text.size();
    auto res = std::from_chars(text.data(), end, n);
    ensure(res.ec == std::errc{} && res.ptr == end && n >= 0 && n <= max, "media_invalid_number");
    return n;
}
long long millis(const std::string& token) {
    auto parts = split(token, ':');
    ensure(parts.size() == 2 || parts.size() == 3, "track_invalid_timestamp");
    const auto& last = parts.back();
    ensure(last.size() == 6 && (last[2] == ',' || last[2] == '.'), "track_invalid_timestamp");
    const auto hours = parts.size() == 3 ? decimal(parts[0], 99999) : 0;
    const auto minutes = decimal(parts[parts.size() - 2], 59);
    return ((hours * 60 + minutes) * 60 + decimal(last.substr(0, 2), 59)) * 1000 + decimal(last.substr(3), 999);
}
std::string next_line(std::string_view& body) {
    auto end = body.find('\n');
    auto line = body.substr(0, end);
    body.remove_prefix(end == body.npos ? body.size() : end + 1);
    if (line.ends_with('\r')) line.remove_suffix(1);
    ensure(line.size() <= 262144, "media_line_limit");
    return std::string(line);
}
std::string_view text_file(const File& file) {
    auto& raw = file.raw.body;
    ensure(utf8_sanitize(raw) == raw, "media_text_encoding");
    std::string_view text(raw);
    if (text.starts_with("\xef\xbb\xbf")) text.remove_prefix(3);
    return text;
}
void track(Session& s, const File& file, const std::string& format, const std::string& id, Value info) {
    auto input = text_file(file);
    if (format == "transcript") {
        ensure(!input.empty() && input.size() <= 262144, "transcript_size");
        s.emit(file, id, std::string(input), std::move(info));
        return;
    }
    if (format == "vtt") {
        ensure(next_line(input).starts_with("WEBVTT"), "track_invalid_header");
        while (!input.empty() && !next_line(input).empty()) {
        }
    }
    long long ordinal = 0;
    while (!input.empty()) {
        auto line = next_line(input);
        if (line.empty()) continue;
        if (format == "vtt" && (line.starts_with("NOTE") || line == "STYLE" || line == "REGION")) {
            while (!input.empty() && !next_line(input).empty()) {
            }
            continue;
        }
        std::string label;
        if (line.find("-->") == line.npos) {
            label = line;
            line = next_line(input);
        }
        std::istringstream times(line);
        std::string a, arrow, b;
        times >> a >> arrow >> b;
        ensure(arrow == "-->", "track_invalid_cue");
        auto start = millis(a), end = millis(b);
        ensure(end >= start, "track_invalid_interval");
        std::string text;
        while (!input.empty()) {
            line = next_line(input);
            if (line.empty()) break;
            if (!text.empty()) text += '\n';
            text += line;
            ensure(text.size() <= 262144, "track_cue_limit");
        }
        ensure(++ordinal <= s.settings.integer("max_objects"), "track_count_limit");
        info.set("cue", ordinal);
        info.set("label", label);
        info.set("start_ms", start);
        info.set("end_ms", end);
        s.emit(file, id + "#cue-" + std::to_string(ordinal), std::move(text), info);
    }
    ensure(ordinal > 0, "track_empty");
}
struct Segment {
    std::string path, duration;
    std::optional<Range> range;
    bool initialization = false;
    long long sequence = 0;
};
Range byte_range(const std::string& text, const std::vector<Segment>& prior, const std::string& name) {
    auto sep = text.find('@');
    auto length = decimal(text.substr(0, sep));
    ensure(length > 0, "media_range_invalid");
    if (sep != text.npos) return {decimal(text.substr(sep + 1)), length};
    ensure(!prior.empty() && prior.back().path == name && prior.back().range, "media_range_invalid");
    return {prior.back().range->start + prior.back().range->size, length};
}
std::vector<Segment> playlist(const File& file, long long max) {
    auto text = text_file(file);
    ensure(next_line(text) == "#EXTM3U", "media_playlist_invalid");
    std::vector<Segment> files;
    std::string duration, range;
    bool closed = false;
    long long seq = 0;
    while (!text.empty()) {
        auto line = next_line(text);
        if (line.empty()) continue;
        ensure(!closed, "media_after_end");
        if (line == "#EXT-X-ENDLIST") {
            closed = true;
            continue;
        }
        if (line.starts_with("#EXT-X-KEY:") || line.starts_with("#EXT-X-SESSION-KEY:"))
            throw Failure{"media_encrypted"};
        if (line.starts_with("#EXT-X-GAP") || line.starts_with("#EXT-X-SKIP") ||
            line.starts_with("#EXT-X-STREAM-INF") || line.starts_with("#EXT-X-MEDIA:") ||
            line.starts_with("#EXT-X-PART:"))
            throw Failure{"media_playlist_unsupported"};
        if (line.starts_with("#EXT-X-MEDIA-SEQUENCE:")) {
            ensure(files.empty(), "media_sequence_invalid");
            seq = decimal(line.substr(22));
            continue;
        }
        if (line.starts_with("#EXTINF:")) {
            ensure(duration.empty(), "media_segment_missing");
            duration = line.substr(8, line.find(',') - 8);
            double value = 0;
            auto end = duration.data() + duration.size();
            auto parsed = std::from_chars(duration.data(), end, value);
            ensure(parsed.ec == std::errc{} && parsed.ptr == end && std::isfinite(value) && value > 0,
                   "media_duration_invalid");
            continue;
        }
        if (line.starts_with("#EXT-X-BYTERANGE:")) {
            range = line.substr(17);
            continue;
        }
        Segment seg;
        if (line.starts_with("#EXT-X-MAP:")) {
            auto quoted = [&](const std::string& name) {
                auto pos = line.find(name + "=\"");
                ensure(pos != line.npos, "media_map_invalid");
                pos += name.size() + 2;
                auto stop = line.find('"', pos);
                ensure(stop != line.npos, "media_map_invalid");
                return line.substr(pos, stop - pos);
            };
            seg.path = quoted("URI");
            seg.initialization = true;
            if (line.find("BYTERANGE=") != line.npos) seg.range = byte_range(quoted("BYTERANGE"), files, seg.path);
        } else if (line.front() == '#')
            continue;
        else {
            ensure(!duration.empty(), "media_duration_missing");
            seg.path = line;
            seg.duration = duration;
            duration.clear();
            seg.sequence = seq++;
            if (!range.empty()) seg.range = byte_range(range, files, seg.path);
            range.clear();
        }
        ensure(safe_name(seg.path), "artifact_member_refused");
        ensure(static_cast<long long>(files.size()) < max, "media_segment_limit");
        files.push_back(std::move(seg));
    }
    ensure(closed && !files.empty() && !files.back().initialization && duration.empty() && range.empty(),
           "media_incomplete_playlist");
    return files;
}
void hls(Session& s, const File& file, const std::string& id, Value parent) {
    auto segments = playlist(file, s.settings.integer("max_segments"));
    auto references = Value::array();
    std::map<std::string, size_t> ranges;
    std::map<std::string, std::pair<std::string, std::string>> versions;
    for (const auto& seg : segments)
        if (seg.range) ++ranges[seg.path];
    for (const auto& seg : segments) {
        auto piece = s.fetch(seg.path, seg.range);
        ensure(!piece.raw.body.empty(), "media_segment_missing");
        if (seg.range && ranges.at(seg.path) > 1 && !s.settings.has("local_sha256")) {
            const auto& response = piece.got.response;
            const auto tag = response.header("etag"), bounds = response.header("content-range");
            ensure(tag.size() >= 2 && tag.size() <= 1024 && tag.front() == '"' && tag.back() == '"',
                   "media_range_validator_required");
            const auto version = std::pair{tag, bounds.substr(bounds.rfind('/') + 1)};
            auto [prior, first] = versions.emplace(seg.path, version);
            ensure(first || prior->second == version, "artifact_version_changed");
        }
        auto loc = id + "/part-" + std::to_string(references.size());
        auto info =
            fields({{"playlist_sha256", file.raw.sha256}, {"initialization", seg.initialization}, {"path", seg.path}});
        if (!seg.initialization) {
            info.set("sequence", seg.sequence);
            info.set("duration", seg.duration);
        }
        if (seg.range) {
            info.set("offset", seg.range->start);
            info.set("length", seg.range->size);
        }
        references.push(piece.raw.sha256);
        s.emit(piece, loc, "", std::move(info));
    }
    parent.set("parts", std::move(references));
    parent.set("complete", true);
    s.emit(file, id, "", std::move(parent));
}
void binary(Session& s, const File& file, const std::string& id, Value info) {
    auto& bytes = file.raw.body;
    ensure(!bytes.empty() && !bytes.starts_with("<") && !file.raw.content_type.starts_with("text/"),
           "media_invalid_body");
    info.set("mime", file.raw.content_type);
    s.emit(file, id, "", std::move(info));
}
void descriptor(Session& s, const File& source) {
    ensure(source.raw.body.size() <= 1048576, "media_descriptor_limit");
    auto root = parse_json(source.raw.body);
    ensure(root.is_object(), "media_descriptor_invalid");
    auto id = root.str("id");
    ensure(safe_name(id), "media_identity_missing");
    auto meta = fields({{"media_id", id}, {"title", root.str("title")}});
    std::set<std::string> ids;
    auto objects = [&](const char* name, bool tracks) {
        auto list = root.find(name);
        if (!list && tracks) {
            s.visit.count("tracks_unknown");
            meta.set("tracks", "unknown");
            return;
        }
        ensure(list && list->is_array() && list->size() <= 4096, "media_descriptor_invalid");
        if (tracks) {
            meta.set("tracks", list->size() ? "declared" : "absent");
            if (!list->size()) s.visit.count("tracks_absent");
        }
        long long used = 0;
        for (auto& entry : list->as_array()) {
            auto key = entry.str("id"), format = entry.str("format"), path = entry.str("path");
            ensure(safe_name(key) && ids.insert(key).second && !path.empty(), "media_descriptor_invalid");
            if (!tracks && ++used > s.settings.integer("max_renditions")) {
                s.visit.refuse(source.url, "media_rendition_limit");
                continue;
            }
            auto info = fields({{"media_id", id},
                                {"id", key},
                                {"encoding", format},
                                {"role", entry.str("role")},
                                {"language", entry.str("language")},
                                {"descriptor_sha256", source.raw.sha256}});
            try {
                ensure(tracks ? (format == "srt" || format == "vtt" || format == "transcript")
                              : (format == "audio" || format == "video" || format == "hls" || format == "thumbnail"),
                       "media_format_unsupported");
                auto f = s.fetch(path);
                ensure(!entry.has("sha256") || entry.str("sha256") == f.raw.sha256, "media_checksum_mismatch");
                auto loc = id + "/" + key;
                if (tracks)
                    track(s, f, format, loc, std::move(info));
                else if (format == "hls")
                    hls(s, f, loc, std::move(info));
                else
                    binary(s, f, loc, std::move(info));
            } catch (const Failure& fail) {
                if (tracks) s.visit.count("tracks_incomplete");
                s.visit.refuse(source.url, fail.reason);
            }
        }
    };
    objects("renditions", false);
    objects("tracks", true);
    s.emit(source, id, root.str("title"), std::move(meta));
}
}  // namespace
void media(Session& s) {
    if (s.settings.has("sha256")) return download(s);
    auto file = s.fetch();
    auto fmt = s.settings.str("format");
    auto info = fields({{"encoding", fmt}, {"language", s.settings.str("language")}});
    if (fmt == "media")
        descriptor(s, file);
    else if (fmt == "hls")
        hls(s, file, "playlist", std::move(info));
    else if (fmt == "video" || fmt == "audio")
        binary(s, file, fmt, std::move(info));
    else
        track(s, file, fmt, fmt, std::move(info));
}
}  // namespace ghn::artifacts
