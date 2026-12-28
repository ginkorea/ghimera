#pragma once

#include <set>
#include "reader.hpp"

namespace ghn {

// Format adapters own response parsing, pagination and persisted cursor shapes.
// Batch owns row admission, item delivery, counting and raw evidence retention.
struct RelatedItems;
class Comments {
    using Run = Runner::Run;
    Runner& engine_;

public:
    explicit Comments(Runner& engine) : engine_(engine) {}
    struct Budget { int items = 0, pages = 0; };
    Budget budget(const Run&, const Site&) const;
    void finish(Run&);
    // Inline HTML reuses the mapped article adapter. Its unfinished parent is
    // recoverable even after the listing that pointed to it has rolled away.
    std::set<std::string> resume(Visit&, std::vector<State::PublisherLead>&);
    void mark_pending(const Spec&, const Site&, const std::string& key, const std::string& url);
    void complete_page(RelatedItems& page);
    void inline_page(Run&, const Site&, const Got&, const RawBody&, const std::string& charset,
                     const std::string& key, const std::string& parent_id, const std::string* rendered,
                     const EventRecord* parent, int& room);
    static bool resumed_html_comments_missing(const PublisherCommentPage&, State&,
                                              const std::string& scope, const std::string& key);
    bool emit_publisher_comments(Run& run, const Site& site, const Got& got, const RawBody& raw,
                                 const std::string& charset, const EventRecord& article, const std::string& root,
                                 const std::string& cursor_key, PublisherCommentPage& page, int& room,
                                 long long retained_id = 0);
    void read_publisher_comment_pages(Run& run, const Site& site, int& item_room, int& page_room,
                                      int& requested, int attempts);
    void schedule_owner_post_comments(const Run& run, const Site& site, const std::string& article,
                                 const OwnerPostLead& lead, const json::Value& community);
    void emit_owner_post_comments(Run& run, const Site& site);
    void schedule_video_comments(Run& run, const Site& site, const VideoChannelRecipe& recipe,
                                   const EventRecord& item, bool known);
    void emit_video_comments(Run& run);
    bool visit_video_comments(Run& run, const Site& site, const VideoChannelRecipe& recipe,
                                const std::string& scope, const std::string& video, int& emitted, int limit);

private:
    struct Batch {
        Runner& engine;
        Run& run;
        const Site& site;
        const Got& got;
        const RawBody& raw;
        int& remaining;
        int* emitted = nullptr;
        bool changed = false;

        // Mapped pages must still observe unchanged rows after the last slot.
        // Their reservation callback stops the scan at the next changed row.
        enum class Limit { stop, reserve_on_change };
        template <class Adapt>
        size_t consume(size_t row, size_t count, Limit policy, Adapt adapt) {
            while (row < count && (remaining > 0 || policy == Limit::reserve_on_change)) {
                if (engine.options_.cancelled && engine.options_.cancelled()) break;
                if (!adapt(row)) break;
                ++row;
            }
            return row;
        }
        void keep(const std::string& key, const std::optional<SeenItem>& known, bool revisit,
                  const std::string& url, Extracted content, const EventRecord& event,
                  const std::string& charset = "utf-8", const std::function<void()>& commit = {},
                  const std::function<bool()>& reserve = {});
        void finish(bool flush_page = false);
    };
};

}  // namespace ghn
