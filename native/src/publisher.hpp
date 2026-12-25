#pragma once

#include "html.hpp"
#include "rx.hpp"

namespace ghn {

// The external web collector's URL identity, including meaningful query parameters.
std::string publisher_url(const std::string& url);
std::string publisher_item_key(const Site& site, const std::string& discovery_url);

class PublisherScope {
public:
    explicit PublisherScope(const Site& site);
    bool discovery(const std::string& url) const;
    bool article(const std::string& url) const;
    bool stopped(const std::string& url) const;

private:
    const Site& site_;
    std::vector<Regex> follow_, stop_;
    std::vector<std::string> direct_;
};

std::string publisher_legacy_digest(const std::string& url, const std::string& title, const std::string& text,
                                    const std::string& language, const std::string& published, const std::string& author);
std::optional<ParsedDate> publisher_date(const std::string& date);
bool publisher_pdf(const std::string& body, const std::string& content_type);
struct PublisherCommentPage {
    std::vector<HtmlMessage> rows;
    std::string next;
    int unreadable = 0;
    bool ambiguous_next = false;
    bool next_out_of_scope = false;
    bool structured = false;
};

struct PublisherPage {
    Extracted article;
    PublisherCommentPage comments;
};

bool publisher_comment_page_allowed(const Site& site, const std::string& article_url, const std::string& page_url);
PublisherCommentPage extract_publisher_comments(const HtmlDoc& doc, const Site& site,
                                                const std::string& article_url, const std::string& page_url);
PublisherCommentPage extract_publisher_json_comments(const std::string& bytes, const Site& site,
                                                     const std::string& article_url, const std::string& page_url);
PublisherPage extract_publisher_page(const std::string& body, const std::string& content_type,
                                     const std::string& url, const std::string& title_hint,
                                     const std::string& date_hint, const Site& site);
std::string publisher_comment_id(const std::string& source, const std::string& article, const std::string& id);
std::string publisher_comment_state_watch(const std::string& watch);

}  // namespace ghn
