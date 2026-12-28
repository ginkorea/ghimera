#pragma once

#include "reader.hpp"

namespace ghn {

// Existing protocol adapters use the same policy, request accounting and
// transactional item writer as a Visit. New ordinary sites need no adapter.
class SourceReaders {
    using Run = Runner::Run;
    struct ThreadPages;
    struct ChannelVideoBatch;
    Runner& engine_;

public:
    explicit SourceReaders(Runner& engine) : engine_(engine) {}
    ThreadPages read_thread_pages(Run& run, const Site& site, const ForumAdapter& forum, const std::string& key,
                                  const std::set<std::string>& stored, const std::string& url, const std::string& body,
                                  const std::string& page, Conversation& conversation);
    std::string page_html(Run& run, const Site& site, const Response& response, std::string* charset, json::Value* render);
    void emit_conversation(Run& run, const Site& site, const ForumAdapter& forum, const std::string& key,
                           const std::optional<SeenItem>& known, bool revisit, const std::string& url,
                           const Response& response, const Got& got, const IndexLink* index, int withheld_through = 0);
    void emit_ranked_chart(Run& run, const Site& site, const Seed& seed);
    void read_message_pages(Run& run, const Site& site);
    std::optional<std::string> emit_message_rows(Run& run, const Site& site, const std::string& key,
                                                     const std::optional<SeenItem>& known, bool revisit,
                                                     const std::string& url, const Got& got, int& emitted);
    void emit_owner_post(Run& run, const Site& site);
    void emit_first_alert(Run& run, const Site& site);
    void emit_pageviews(Run& run, const Site& site);
    void emit_edit_events(Run& run, const Site& site);
    void emit_aircraft(Run& run, const Site& site);
    void emit_maritime(Run& run, const Site& site);
    bool publish_movement(Run& run, const Site& site, const Got& got, const RawBody& digest,
                          double observed, const std::vector<MovementAlert>& alerts);
    void emit_atproto_stream(Run& run, const Site& site, const Seed& seed);
    void emit_mtproto_channels(Run& run, const Site& site, const Seed& seed);
    void emit_channel_feed(Run& run, const Site& site, const Seed& seed, int& emitted, int& video_batches);
    void emit_channel_backlog(Run& run, const Site& site, const VideoChannelRecipe& recipe, int& emitted, int& video_batches);
    bool fetch_video_api(Run& run, const Site& site, const VideoChannelRecipe::VideoRecipe& plan,
                           const std::string& endpoint, const std::string& query, Got& got, json::Array& rows);
    std::optional<json::Value> video_channel_info(Run& run, const Site& site, const VideoChannelRecipe& recipe);
    bool fetch_channel_videos(Run& run, const Site& site, const VideoChannelRecipe& recipe,
                              const std::vector<std::string>& ids, int& batches, ChannelVideoBatch& batch);
    bool emit_channel_video(Run& run, const Site& site, const VideoChannelRecipe& recipe,
                            const ChannelVideoBatch& batch, EventRecord& item, const std::optional<SeenItem>& known);
};

std::string message_page_revision(const Spec&);
bool message_has_validator(State&, const Spec&, const std::string& key, const std::string& url, const SeenItem&);
void save_message_validator(State&, const Spec&, const std::string& key, const Response&, const std::string& observation);
std::string http_validator_binding(const std::string& url, const std::string& etag, const std::string& modified,
                                   const std::string& observation);

}  // namespace ghn
