// Where untrusted pages are parsed: in this process, or with --sealed-pages in a locked-down child
// (sealed.hpp), so that a page made to break the parser costs that page and nothing else. Both ways
// run the same code, and what they answer is the same.
#pragma once
#include <memory>
#include <optional>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

#include "forum.hpp"
#include "html.hpp"
#include "listing.hpp"
#include "publisher.hpp"
#include "ranking.hpp"
#include "reading.hpp"
#include "sealed.hpp"
#include "sitemap.hpp"
#include "spec.hpp"

namespace ghn {

class Worker;

struct SealedPages {
    int processes = 2;
    double timeout_seconds = 30;
    SealLimits limits;
    std::string bubblewrap = "/usr/bin/bwrap";
};
SealedPages read_sealed_pages(const json::Value& raw);

using Links = std::vector<std::tuple<std::string, std::string, std::string>>;  // address, words, date

struct FeedRead {
    Links links;
    std::optional<Listing> listing;
    std::vector<std::string> feeds, sitemaps;
    Links relations = {};
};
struct MessagePage {
    std::vector<std::string> next;  // addresses the page names as its next one, as written
    std::vector<HtmlMessage> rows;
    int unreadable = 0;
};
struct ItemPage {
    std::string body, content_type, url, link_text, date_hint;
    bool general = false;  // the site's own selectors are set aside
};

class PageReader {
public:
    PageReader();
    explicit PageReader(const SealedPages& rules);  // throws when the sandbox does not start
    ~PageReader();
    PageReader(const PageReader&) = delete;
    PageReader& operator=(const PageReader&) = delete;

    bool sealed() const { return worker_ != nullptr; }
    // Why a site can't be read this way: "" when it can.
    std::string unsupported(const Site& site) const;

    std::string barrier(const std::string& content_type, const std::string& body) const;
    Extracted item(const Spec& spec, const Site& site, const ItemPage& page, const FieldMemory* memory) const;
    FeedRead listing(const Spec& spec, const Site& site, const std::string& body, const std::string& content_type,
                     const std::string& url) const;
    Links list(const Spec& spec, const Site& site, const std::string& body, const std::string& content_type, const std::string& url) const;
    FeedRead feed(const Spec& spec, const Site& site, const Seed& seed, const std::string& body, const std::string& url) const;
    Sitemap sitemap(const std::string& body, const std::string& url, long long max_bytes, long long max_entries) const;
    PublisherPage article(const Spec& spec, const Site& site, const ItemPage& page) const;
    PublisherCommentPage comments(const Spec& spec, const Site& site, const std::string& body, const std::string& content_type,
                                  const std::string& root, const std::string& url) const;
    MessagePage messages(const Spec& spec, const Site& site, const std::string& body, const std::string& content_type, const std::string& url) const;
    RankedChart chart(const Spec& spec, const Site& site, const std::string& body, const std::string& content_type, const std::string& url,
                      const std::string& day) const;
    // The site's forum, whose pages are parsed the same way. The spec and the site must outlive it.
    std::unique_ptr<ForumAdapter> forum(const Spec& spec, const Site& site) const;

    json::Value ask(const std::string& op, json::Value request) const;

private:
    std::unique_ptr<Worker> worker_;
};

// `ghimera-native page-reader MEMORY_MIB CPU_SECONDS ANSWERS`: the child.
int page_reader_child(const std::vector<std::string>& arguments);

}  // namespace ghn
