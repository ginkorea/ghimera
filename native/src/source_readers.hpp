#pragma once

#include "reader.hpp"

namespace ghn {

// Existing protocol adapters use the same policy, request accounting and
// transactional item writer as a Visit. New ordinary sites need no adapter.
class SourceReaders {
    using Run = Runner::Run;
    struct ThreadPages;
    struct YoutubeVideoBatch;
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
    void read_discord_pages(Run& run, const Site& site);
    std::optional<std::string> emit_discord_messages(Run& run, const Site& site, const std::string& key,
                                                     const std::optional<SeenItem>& known, bool revisit,
                                                     const std::string& url, const Got& got, int& emitted);
    void emit_naver(Run& run, const Site& site);
    void emit_first_alert(Run& run, const Site& site);
    void emit_pageviews(Run& run, const Site& site);
    void emit_wikimedia_edits(Run& run, const Site& site);
    void emit_aircraft(Run& run, const Site& site);
    void emit_maritime(Run& run, const Site& site);
    bool publish_movement(Run& run, const Site& site, const Got& got, const RawBody& digest,
                          double observed, const std::vector<MovementAlert>& alerts);
    void emit_jetstream(Run& run, const Site& site, const Seed& seed);
    void emit_telegram(Run& run, const Site& site, const Seed& seed);
    void emit_youtube_atom(Run& run, const Site& site, const Seed& seed, int& emitted, int& video_batches);
    void emit_youtube_backlog(Run& run, const Site& site, const YoutubeAtomRecipe& recipe, int& emitted, int& video_batches);
    bool fetch_youtube_api(Run& run, const Site& site, const YoutubeAtomRecipe::VideoRecipe& plan,
                           const std::string& endpoint, const std::string& query, Got& got, json::Array& rows);
    std::optional<json::Value> youtube_channel_info(Run& run, const Site& site, const YoutubeAtomRecipe& recipe);
    bool fetch_youtube_videos(Run& run, const Site& site, const YoutubeAtomRecipe& recipe,
                              const std::vector<std::string>& ids, int& batches, YoutubeVideoBatch& batch);
    bool emit_youtube_video(Run& run, const Site& site, const YoutubeAtomRecipe& recipe,
                            const YoutubeVideoBatch& batch, EventRecord& item, const std::optional<SeenItem>& known);
};

std::string discord_page_revision(const Spec&);
bool discord_has_validator(State&, const Spec&, const std::string& key, const std::string& url, const SeenItem&);
void save_discord_validator(State&, const Spec&, const std::string& key, const Response&, const std::string& observation);
std::string http_validator_binding(const std::string& url, const std::string& etag, const std::string& modified,
                                   const std::string& observation);

}  // namespace ghn
