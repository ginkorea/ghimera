#pragma once

#include "reader.hpp"

namespace ghn {

class PageRevisits;

struct Discovery {
    Visit& visit;
    std::vector<State::PublisherLead>& candidates;
    PageRevisits& revisits;
};
struct BeforeRequest {
    Visit& visit;
    const std::string& url;
    Headers& headers;
};
struct Received {
    Visit& visit;
    const Response& response;  // source evidence is immutable
};
struct ReadItem {
    Runner& engine;
    Visit::RunState& run;
    const Site& site;
    const std::string& identity;
    const std::string& digest;
    const std::string& published;
    const std::vector<MediaPosition>& positions;
    const std::string& language;
    json::Value& refs;
    json::Value* readings;
};
// Paginated discussions keep the article validators pinned until all
// inline rows are settled and the next page is durably queued.
struct ArticleDiscussion {
    PublisherCommentPage& comments;
    const std::string& scope;
    const std::string& url;
    bool missing, pending, direct, revisit;
    std::function<void()> bind_validators;
};
struct RelatedItems {
    Runner& engine;
    Visit::RunState& run;
    const Site& site;
    const Got& got;
    const RawBody& raw;
    const std::string& charset;
    const std::string& key;
    const std::optional<SeenItem>& known;
    const std::string* rendered;
    const EventRecord* event;
    int* room;
    ArticleDiscussion* discussion = nullptr;
};

void discover_revisits(Discovery&);
void capture_pictures(ReadItem&);
void collect_comments(RelatedItems&);

}  // namespace ghn
