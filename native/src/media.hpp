#pragma once

#include <cstdio>
#include <functional>
#include <map>
#include <optional>
#include <string>
#include <tuple>

#include "fetch.hpp"
#include "json.hpp"
#include "spec.hpp"

struct _xmlNode;

namespace ghn {

class ObjectStore;
class State;
class HtmlDoc;

struct MediaPosition {
    int ordinal, kind_index;
    std::string kind, url;
    json::Value about = {};  // what the page says of a picture, under [sites.media.pictures]
};

enum class MediaDecision { allow, withheld_person, withheld_unreadable };

class MediaAdmissions {
public:
    explicit MediaAdmissions(const std::string& file, const std::string& collection_id = {});
    std::optional<MediaDecision> find(const std::string& source, const std::string& item,
                                      const std::string& digest) const;
    std::string thread_revision(const std::string& source, const std::string& prefix) const;

private:
    double expires_at_ = 0;
    std::map<std::tuple<std::string, std::string, std::string>, MediaDecision> entries_;
};

std::vector<MediaPosition> find_media(const HtmlDoc& doc, const std::string& base, const MediaRecipe& recipe,
                                      const std::vector<std::string>& authored_links = {}, ::_xmlNode* scope = nullptr);
std::string media_content_digest(const std::string& digest, const std::vector<MediaPosition>& positions);

// The decision comes from the governed identity binding for this item.
// The reader applies source scope, terms, robots, pacing and redirect checks.
using ReadMedia = std::function<Response(std::FILE* output, long long max_body_bytes)>;
// Looks at a png, jpeg or webp before it is stored; what it answers other than "" is the outcome, and nothing is stored.
using InspectPicture = std::function<std::string(const std::string& body, const std::string& sha256)>;
json::Value capture_media(const MediaPosition& position, MediaDecision decision, const ReadMedia& read, const std::string& spool_directory,
                          ObjectStore& store, State& state, const InspectPicture& inspect = {});

std::string media_blob_key(const std::string& sha256);
json::Value expected_binding(const json::Value& item, const json::Value& ref);
json::Value write_media_manifests(const std::vector<json::Value>& items, ObjectStore& store);

}  // namespace ghn
