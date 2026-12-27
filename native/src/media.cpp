#include "media.hpp"

#include <algorithm>
#include <array>
#include <fcntl.h>
#include <map>
#include <set>
#include <string_view>
#include <sys/stat.h>
#include <unistd.h>

#include "html.hpp"
#include "pictures.hpp"
#include "picture_ability.hpp"
#include "sink.hpp"
#include "state.hpp"
#include "url.hpp"
#include "util.hpp"
#include "names.hpp"

namespace ghn {
namespace {

constexpr long long image_bytes = 32LL << 20;
constexpr long long video_bytes = 512LL << 20;

// Container signatures follow the media-capture station's wire MIME vocabulary.
std::string media_content_type(std::string_view header) {
    auto at = [&](size_t offset, std::string_view signature) {
        return offset <= header.size() && header.substr(offset).starts_with(signature);
    };
    if (at(0, "\xFF\xD8\xFF")) return "image/jpeg";
    if (at(0, "\x89PNG\r\n\x1A\n")) return "image/png";
    if (at(0, "GIF87a") || at(0, "GIF89a")) return "image/gif";
    if (at(0, "RIFF") && at(8, "WEBP")) return "image/webp";
    if (at(0, "BM") && header.size() >= 26) return "image/bmp";
    if (at(4, "ftyp") && header.size() >= 12) {
        const auto brand = header.substr(8, 4);
        if (brand == "heic" || brand == "heix" || brand == "mif1" || brand == "msf1" ||
            brand == "heim" || brand == "heis") return "image/heic";
        if (brand == "avif" || brand == "avis") return "image/avif";
        if (brand == "qt  ") return "video/quicktime";
        if (brand == "M4A " || brand == "M4B ") return "audio/mp4";
        return "video/mp4";
    }
    if (at(0, "\x1a\x45\xdf\xa3")) return "video/webm";
    if (at(0, "FLV")) return "video/x-flv";
    if (at(0, "fLaC")) return "audio/flac";
    if (at(0, "RIFF") && at(8, "WAVE")) return "audio/wav";
    if (at(0, "ID3") && header.size() >= 10) return "audio/mpeg";
    if (at(0, "OggS") && (header.find("OpusHead") != std::string_view::npos ||
                           header.find("vorbis") != std::string_view::npos)) return "audio/ogg";
    return {};
}

uint32_t be32(std::string_view data, size_t offset) {
    uint32_t value = 0;
    for (size_t i = 0; i < 4; ++i) value = (value << 8) | static_cast<unsigned char>(data[offset + i]);
    return value;
}

std::optional<double> mp4_duration(std::FILE* file, uint64_t bytes) {
    // Inspect bounded ISO BMFF box headers and seek past content boxes.
    auto locate = [&](uint64_t begin, uint64_t end, std::string_view type)
        -> std::optional<std::pair<uint64_t, uint64_t>> {
        for (int count = 0; end - begin >= 8 && count < 4096; ++count) {
            const auto header = read_file_at(file, begin, std::min<uint64_t>(16, end - begin));
            if (header.size() < 8) break;
            uint64_t size = be32(header, 0), prefix = 8;
            if (size == 1) {
                if (header.size() < 16) break;
                size = (uint64_t{be32(header, 8)} << 32) | be32(header, 12);
                prefix = 16;
            } else if (size == 0) {
                size = end - begin;
            }
            if (size < prefix || size > end - begin) break;
            if (header.compare(4, 4, type) == 0) return {{begin + prefix, begin + size}};
            begin += size;
        }
        return std::nullopt;
    };
    const auto movie = locate(0, bytes, "moov");
    if (!movie) return std::nullopt;
    const auto header = locate(movie->first, movie->second, "mvhd");
    if (!header) return std::nullopt;
    const auto data = read_file_at(file, header->first, std::min<uint64_t>(32, header->second - header->first));
    if (data.size() < 20) return std::nullopt;
    uint32_t scale = 0;
    uint64_t duration = 0;
    if (data[0] == 0) {
        scale = be32(data, 12);
        duration = be32(data, 16);
    } else if (data[0] == 1 && data.size() >= 32) {
        scale = be32(data, 20);
        duration = (uint64_t{be32(data, 24)} << 32) | be32(data, 28);
    }
    if (!scale) return std::nullopt;
    return static_cast<double>(duration) / scale;
}

struct Manifest {
    std::string body;
    std::set<std::pair<std::string, int64_t>> positions;
};

bool can_bind(const json::Value& ref) {
    const auto ordinal = ref.integer("ordinal", -1);
    const auto kind_index = ref.integer("kind_index", -1);
    if (ordinal < 0 || ordinal > 1000000 || kind_index < 0 || kind_index > 1000000) return false;
    if (ref.has("url") && public_http_host(ref.str("url")).empty()) return false;
    if (!ref.has("sha256")) return true;
    return ref.integer("bytes") > 0 && !ref.str("content_type").empty() &&
           ref.str("key") == media_blob_key(ref.str("sha256"));
}

json::Value media_binding(const json::Value& item, const json::Value& ref,
                          const std::string& captured, const std::string& filed_month) {
    const auto* provenance = item.find("provenance");
    const auto* watch = item.find("watch");
    auto binding = json::Value::object();
    binding.set("schema", format_name("media-binding/1"));
    binding.set("source", item.str("record_source"));
    binding.set("occurrence_id", item.str("record_source") + ":" + item.str("item_id"));
    binding.set("record_id", 0);
    binding.set("filed_month", filed_month);
    binding.set("kind", ref.str("kind"));
    binding.set("ordinal", ref.integer("ordinal"));
    binding.set("kind_index", ref.integer("kind_index"));
    if (ref.has("url")) binding.set("vendor_url", ref.str("url"));
    binding.set("outcome", ref.str("outcome"));
    binding.set("captured_at", captured);
    if (ref.has("sha256")) {
        binding.set("sha256", ref.str("sha256"));
        binding.set("content_type", ref.str("content_type"));
        binding.set("key", ref.str("key"));
        binding.set("bytes", ref.integer("bytes"));
    }
    binding.set("station", provenance->str("collector") + "/" + provenance->str("version") +
                            (watch && !watch->str("egress").empty() ? "@" + watch->str("egress") : ""));
    binding.set("route", "cdn");
    return binding;
}

}  // namespace

MediaAdmissions::MediaAdmissions(const std::string& path, const std::string& collection_id) {
    const int fd = ::open(path.c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK);
    if (fd < 0) throw std::runtime_error("media admissions cannot be opened");
    File file(::fdopen(fd, "rb"), std::fclose);
    if (!file) {
        ::close(fd);
        throw std::runtime_error("media admissions cannot be read");
    }
    struct stat st{};
    constexpr size_t limit = 4u << 20;
    if (::fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_uid != ::geteuid() ||
        (st.st_mode & 0077) || st.st_size < 0 || static_cast<uint64_t>(st.st_size) > limit)
        throw std::runtime_error("media admissions require a bounded owner-only file");
    const auto data = read_file_at(file.get(), 0, static_cast<size_t>(st.st_size));
    if (data.size() != static_cast<size_t>(st.st_size) || std::fgetc(file.get()) != EOF)
        throw std::runtime_error("media admissions changed while reading");
    const auto value = json::parse(data);
    const auto* scope = value.find("collection_id");
    if (collection_id.empty() ? scope != nullptr : value.str("collection_id") != collection_id)
        throw std::runtime_error("media admissions belong to another collection scope");
    const auto* entries = value.find("entries");
    const auto expiry = parse_instant(value.str("expires_at"));
    if (value.str("schema") != "ghimera.media-admissions/1" || !entries || !entries->is_array() ||
        !expiry || *expiry <= now_seconds())
        throw std::runtime_error("invalid media admissions");
    expires_at_ = *expiry;
    for (const auto& entry : entries->as_array()) {
        auto source = entry.str("source"), item = entry.str("item_id"), digest = entry.str("content_sha256");
        const auto decision = entry.str("decision");
        if (source.empty() || item.empty() || source.size() + 1 + item.size() > 512 ||
            digest.size() != 64 || digest.find_first_not_of("0123456789abcdef") != std::string::npos ||
            (decision != "allow" && decision != outside_word("withheld_person") && decision != "withheld_unreadable"))
            throw std::runtime_error("invalid media admission entry");
        auto key = std::make_tuple(std::move(source), std::move(item), std::move(digest));
        const auto admitted = decision == "allow" ? MediaDecision::allow :
            decision == outside_word("withheld_person") ? MediaDecision::withheld_person : MediaDecision::withheld_unreadable;
        if (!entries_.emplace(std::move(key), std::move(admitted)).second)
            throw std::runtime_error("duplicate media admission");
    }
}

std::optional<MediaDecision> MediaAdmissions::find(const std::string& source, const std::string& item,
                                                   const std::string& digest) const {
    if (expires_at_ <= now_seconds()) return std::nullopt;
    const auto found = entries_.find({source, item, digest});
    return found == entries_.end() ? std::nullopt : std::optional(found->second);
}

std::string MediaAdmissions::thread_revision(const std::string& source, const std::string& prefix) const {
    if (expires_at_ <= now_seconds()) return {};
    std::string basis;
    for (auto it = entries_.lower_bound({source, prefix, ""}); it != entries_.end(); ++it) {
        const auto& [one_source, item, digest] = it->first;
        if (one_source != source || !starts_with(item, prefix)) break;
        basis += item + "\n" + digest + "\n" + std::to_string(static_cast<int>(it->second)) + "\n";
    }
    return basis.empty() ? std::string{} : sha256_hex(basis);
}

static std::vector<MediaPosition> positions(const HtmlDoc* doc, const std::string& base, const MediaRecipe& recipe,
                                      const std::vector<std::string>& authored_links, xmlNode* scope) {
    if (!recipe.capture) return {};
    const std::array<std::string, 4> kinds{"image", "gif", "video", "audio"};
    std::array<std::vector<std::string>, 4> urls;
    std::set<std::string> seen;
    std::map<std::string, json::Value> said;
    const auto& rules = recipe.pictures;
    auto add = [&](const std::string& raw, std::string kind, json::Value about = {}) {
        if (raw.empty() || raw.front() == '#') return;
        const auto url = url_defrag(url_join(base, py_strip(raw)));
        if (public_http_host(url).empty()) return;
        const auto path = ascii_lower(url_split(url).path);
        if (kind.empty()) {
            for (const auto* ext : {".jpg", ".jpeg", ".png", ".webp", ".bmp", ".heic", ".avif"})
                if (ends_with(path, ext)) kind = "image";
            for (const auto* ext : {".mp4", ".mov", ".webm", ".flv"})
                if (ends_with(path, ext)) kind = "video";
            for (const auto* ext : {".mp3", ".m4a", ".flac", ".ogg", ".wav"})
                if (ends_with(path, ext)) kind = "audio";
        }
        if ((kind.empty() || kind == "image") && ends_with(path, ".gif")) kind = "gif";
        const auto it = std::find(kinds.begin(), kinds.end(), kind);
        if (it == kinds.end() || (!recipe.kinds.empty() &&
            std::find(recipe.kinds.begin(), recipe.kinds.end(), kind) == recipe.kinds.end())) return;
        auto& group = urls[static_cast<size_t>(it - kinds.begin())];
        if (group.size() < static_cast<size_t>(recipe.max_positions) && seen.insert(url).second) {
            group.push_back(url);
            if (about.is_object()) said[url] = std::move(about);
        }
    };
    if (doc) for (auto* node : doc->iter({"img", "video", "audio", "a"}, scope)) {
        const auto tag = tag_of(node);
        if (tag == "a") {
            if (!rules || wanted_picture(attr(node, "href") + " " + text_content(node) + " " + attr(node, "class"), *rules)) add(attr(node, "href"), "");
            continue;
        }
        if (tag == "img" && rules) {
            for (auto& choice : choose_pictures(node, base, *rules)) add(choice.url, "image", std::move(choice.about));
            continue;
        }
        auto src = attr(node, "data-src");
        if (src.empty()) src = attr(node, "src");
        if (src.empty() && (tag == "video" || tag == "audio")) {
            for (const auto& child : doc->select("xpath:./source[@src]", node)) {
                src = attr(child.node, "src");
                if (!src.empty()) break;
            }
        }
        add(src, tag == "img" ? "image" : tag);
    }
    for (const auto& link : authored_links)
        if (doc || !rules || wanted_picture(link, *rules)) add(link, "");
    std::vector<MediaPosition> out;
    for (size_t i = 0; i < kinds.size(); ++i)
        for (size_t j = 0; j < urls[i].size() && out.size() < static_cast<size_t>(recipe.max_positions); ++j)
            out.push_back({static_cast<int>(out.size()), static_cast<int>(j), kinds[i], urls[i][j], said[urls[i][j]]});
    return out;
}

std::vector<MediaPosition> find_media(const HtmlDoc& doc, const std::string& base, const MediaRecipe& recipe,
                                      const std::vector<std::string>& authored_links, xmlNode* scope) {
    return positions(&doc, base, recipe, authored_links, scope);
}

std::vector<MediaPosition> row_media(const std::string& base, const MediaRecipe& recipe,
                                     const std::vector<std::string>& links) {
    return positions(nullptr, base, recipe, links, nullptr);
}

std::string media_content_digest(const std::string& digest, const std::vector<MediaPosition>& positions) {
    if (positions.empty()) return digest;
    std::string basis = digest;
    for (const auto& position : positions) basis += "\n" + position.kind + " " + position.url;
    return sha256_hex(basis);
}

std::string media_blob_key(const std::string& digest) {
    if (digest.size() != 64 || digest.find_first_not_of("0123456789abcdef") != std::string::npos)
        throw std::invalid_argument("invalid media digest");
    return "media/v1/pending/sha256/" + digest.substr(0, 2) + "/" + digest.substr(2, 2) + "/" + digest;
}

json::Value capture_media(const MediaPosition& position, MediaDecision decision, const ReadMedia& read, const std::string& spool_directory,
                          ObjectStore& store, State& state, const InspectPicture& inspect) {
    auto ref = json::Value::object();
    ref.set("ordinal", position.ordinal);
    ref.set("kind_index", position.kind_index);
    ref.set("kind", position.kind);
    auto outcome = [&](const std::string& value) {
        ref.set("outcome", value);
        return std::move(ref);
    };
    if (decision == MediaDecision::withheld_unreadable) return outcome("withheld_unreadable");
    if (decision == MediaDecision::withheld_person) return outcome(outside_word("withheld_person"));
    if (public_http_host(position.url).empty()) return outcome("url_refused");
    ref.set("url", position.url);
    File spool(nullptr, std::fclose);
    try {
        spool = anonymous_file(spool_directory);
    } catch (const std::exception&) {
        return outcome("store_failed");
    }
    Response response;
    const auto cap = position.kind == "video" ? video_bytes : image_bytes;
    try {
        response = read(spool.get(), cap);
    } catch (const std::exception&) {
        return outcome("fetch_failed");
    }
    if (response.status != 200) {
        if (response.status < 100 || response.status > 599) return outcome("fetch_failed");
        return outcome("http_" + std::to_string(response.status));
    }
    if (response.truncated || response.bytes > static_cast<uint64_t>(cap)) return outcome("too_large");
    if (!response.bytes) return outcome("not_media");
    try {
        const auto type = media_content_type(read_file_at(spool.get(), 0, 64));
        if (type.empty()) return outcome("not_media");
        if (starts_with(type, "image/") && response.bytes > image_bytes) return outcome("too_large");
        if (type == "video/mp4" || type == "video/quicktime") {
            const auto seconds = mp4_duration(spool.get(), response.bytes);
            if (seconds && *seconds > 600) return outcome("over_duration_cap");
        }
        const auto sha = sha256_file(spool.get(), response.bytes);
        if (inspect && (type == "image/png" || type == "image/jpeg" || type == "image/webp"))
            if (const auto refused = inspect(read_file_at(spool.get(), 0, static_cast<size_t>(response.bytes)), sha); !refused.empty()) return outcome(refused);
        const auto key = media_blob_key(sha);
        const auto catalog = "media_blobs:" + store.identity();
        bool created = false;
        if (!state.control_get(catalog, sha)) {
            created = store.put_new_file(key, spool.get(), response.bytes, sha, type);
            if (store.read_sha256(key, response.bytes) != sha) return outcome("store_failed");
            state.control_set(catalog, sha, key);
        }
        ref.set("key", key);
        ref.set("sha256", sha);
        ref.set("bytes", response.bytes);
        ref.set("content_type", type);
        return outcome(created ? "stored" : "stored_dedup");
    } catch (const std::exception&) {
        return outcome("store_failed");
    }
}

json::Value expected_binding(const json::Value& item, const json::Value& ref) {
    if (item.str("record_source").size() + 1 + item.str("item_id").size() > 512 || !can_bind(ref)) return {};
    const auto at = parse_instant(item.find("provenance")->str("fetched_at"));
    if (!at) throw SinkRefused("invalid_item", "media capture time is missing");
    const auto month = utc_day(parse_instant(item.str("published_at")).value_or(*at)).substr(0, 7) + "-01";
    return media_binding(item, ref, utc_iso(*at), month);
}

json::Value write_media_manifests(const std::vector<json::Value>& items, ObjectStore& store) {
    constexpr size_t max_positions = 1000;  // input limit of the existing unresolved-binding handoff
    std::map<std::string, Manifest> days;
    auto results = json::Value::array();
    auto flush = [&](const std::string& day, Manifest& part) {
        if (part.body.empty()) return;
        const auto digest = sha256_hex(part.body);
        const auto key = "media/v1/unresolved/" + day + "/" + digest + ".jsonl";
        store.put_new(key, part.body, "application/x-ndjson");
        if (sha256_hex(store.read(key)) != digest) throw SinkRefused("readback_mismatch", "media manifest differs");
        auto result = json::Value::object();
        result.set("key", key);
        result.set("sha256", digest);
        result.set("positions", part.positions.size());
        results.push(std::move(result));
        part = {};
    };
    for (const auto& item : items) {
        const auto* refs = item.find("media_refs");
        if (!refs || refs->size() == 0) continue;
        for (const auto& ref : refs->as_array()) {
            auto binding = expected_binding(item, ref);
            if (binding.is_null()) continue;
            const auto day = binding.str("captured_at").substr(0, 10);
            auto& part = days[day];
            const auto position = std::make_pair(binding.str("occurrence_id"), binding.integer("ordinal"));
            if (part.positions.size() >= max_positions || part.positions.count(position)) flush(day, part);
            part.positions.insert(position);
            part.body += json::dump(binding) + "\n";
        }
    }
    for (auto& [day, part] : days) flush(day, part);
    return results;
}

}  // namespace ghn
