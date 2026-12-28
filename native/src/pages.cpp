#include "pages.hpp"
#include "compat/boards.hpp"

#include <map>
#include <set>

#include "record_shapes.hpp"
#include "site_discovery.hpp"
#include "discovery_links.hpp"
#include "strict.hpp"
#include "url.hpp"
#include "util.hpp"
#include "wire.hpp"
#include "worker.hpp"

namespace ghn {

// Each structure's fields, once for both directions (wire.hpp).
template <class A> void fields(A& a, ParsedDate& v) { a("iso", v.iso)("raw", v.raw)("precision", v.precision)("epoch", v.epoch); }
template <class A> void fields(A& a, MediaPosition& v) { a("ordinal", v.ordinal)("kind_index", v.kind_index)("kind", v.kind)("url", v.url)("about", v.about); }
template <class A> void fields(A& a, Extracted& v) {
    a("title", v.title)("published", v.published)("author", v.author)("body", v.body)("language", v.language)("language_source", v.language_source);
    a("links", v.links)("media", v.media)("method", v.method)("missed", v.missed)("page_language", v.page_language)("page_address", v.page_address)("language_check", v.language_check)("reading", v.reading);
}
template <class A> void fields(A& a, HtmlMessage& v) {
    a("id", v.id)("permalink", v.permalink)("reply_id", v.reply_id)("reply_url", v.reply_url)("author_id", v.author_id)("author_name", v.author_name)("content", v.content);
}
template <class A> void fields(A& a, PublisherCommentPage& v) {
    a("rows", v.rows)("next", v.next)("unreadable", v.unreadable)("ambiguous_next", v.ambiguous_next)("next_out_of_scope", v.next_out_of_scope)("structured", v.structured);
}
template <class A> void fields(A& a, PublisherPage& v) { a("article", v.article)("comments", v.comments); }
template <class A> void fields(A& a, ListedEntry& v) {
    a("url", v.url)("observed", v.observed)("title", v.title)("content", v.content)("date", v.date)("id", v.id)("relation", v.relation)("locator", v.locator)("attachment", v.attachment);
}
template <class A> void fields(A& a, Listing& v) { a("format", v.format)("title", v.title)("language", v.language)("entries", v.entries); }
template <class A> void fields(A& a, FeedRead& v) { a("links", v.links)("listing", v.listing)("feeds", v.feeds)("sitemaps", v.sitemaps)("relations", v.relations); }
template <class A> void fields(A& a, MessagePage& v) { a("next", v.next)("rows", v.rows)("unreadable", v.unreadable); }
template <class A> void fields(A& a, Sitemap& v) { a("children", v.children)("articles", v.articles); }
template <class A> void fields(A& a, RankedChart& v) { a("day", v.day)("rows", v.rows)("links", v.links)("text", v.text); }
template <class A> void fields(A& a, ForumAuthor& v) {
    a("name", v.name)("user_id", v.user_id)("nickname", v.nickname)("trip", v.trip)("daily_id", v.daily_id)("cap", v.cap)("anonymous", v.anonymous);
}
template <class A> void fields(A& a, ForumPost& v) {
    a("n", v.n)("key", v.key)("author", v.author)("posted_at", v.posted_at)("text", v.text)("replies_to", v.replies_to)("quoted_id", v.quoted_id)("quoted_url", v.quoted_url);
    a("replies_from_markup", v.replies_from_markup)("links", v.links)("media", v.media)("push_tag", v.push_tag)("origin_metadata", v.origin_metadata)("deleted", v.deleted);
    a("reply_ids", v.reply_ids)("permalink", v.permalink)("counts", v.counts);
}
template <class A> void fields(A& a, Conversation& v) {
    std::string platform = v.layout == ForumLayout::numbered_board ? compat::boards::numbered
                         : v.layout == ForumLayout::bbs_article ? compat::boards::article : "forum";
    a("platform", platform);
    if constexpr (std::is_same_v<A, wire::Reader>) {
        if (platform == "forum") v.layout = ForumLayout::selectors;
        else if (const auto* board = board_dialect(platform)) v.layout = board->layout;
        else throw ForumError("page reader returned an unknown board format");
    }
    a("board", v.board)("thread_key", v.thread_key)("canonical_url", v.canonical_url)("title", v.title)("posts", v.posts)("closed", v.closed);
    a("answers_title", v.answers_title)("quoted_author", v.quoted_author)("published_raw", v.published_raw)("published_at", v.published_at);
}
template <class A> void fields(A& a, ItemPage& v) { a("url", v.url)("content_type", v.content_type)("link_text", v.link_text)("date_hint", v.date_hint)("general", v.general); }

namespace {

// ── the reading itself, on whichever side it runs ──

Extracted read_item(const Site& site, const ItemPage& page, const FieldMemory* memory) {
    if (!page.general) return extract_item(page.body, page.content_type, page.url, page.link_text, page.date_hint, site.extraction, &site.media, memory);
    auto general = site.extraction;
    for (auto* own : {&general.title, &general.published, &general.body, &general.author}) own->clear();
    return extract_item(page.body, page.content_type, page.url, page.link_text, page.date_hint, general, &site.media, memory);
}

FeedRead read_list(const Site& site, const std::string& body, const std::string& content_type, const std::string& url) {
    HtmlDoc doc(decode_body(body, content_type, nullptr, site.extraction.default_encoding));
    // A forum's list shows the post count beside the link, so the whole row is the link's text.
    std::map<std::string, std::string> row_text;
    if (site.thread && !site.thread->list_row.empty())
        for (const auto& hit : doc.select(site.thread->list_row)) {
            if (!hit.node) continue;
            const auto text = collapse(text_content(hit.node));
            auto links_in = doc.iter({"a"}, hit.node);
            if (tag_of(hit.node) == "a") links_in.push_back(hit.node);
            for (auto* link : links_in) row_text.emplace(url_defrag(url_join(url, py_strip(attr(link, "href")))), text);
        }
    Links links;
    for (const auto& [address, words] : anchors(doc, url)) {
        const auto row = row_text.find(address);
        links.emplace_back(address, row == row_text.end() ? words : row->second, "");
    }
    auto sources = published_sources(doc, url, RobotsRules::allow_all());
    FeedRead result{std::move(links), std::nullopt, std::move(sources.feeds), std::move(sources.sitemaps)};
    if (site.discovery_depth)
        for (const auto& link : published_links(&doc, url, {}))
            result.relations.emplace_back(link.url, link.relation, "");
    return result;
}

FeedRead read_entries(bool publisher, const Seed& seed, const std::string& body, const std::string& url) {
    FeedRead out;
    if (seed.kind == "json") {
        out.listing = read_api_listing(body, url, seed.links);
        for (const auto& entry : out.listing->entries)
            if (entry.relation != "pagination" && !entry.url.empty()) out.links.emplace_back(entry.url, entry.title, entry.date);
        return out;
    }
    if (seed.keep_document || seed.attachments) out.listing = read_feed(body, url, seed.attachments);
    if (is_json_feed(body)) out.links = json_feed_entries(body, url);
    else out.links = publisher ? feed_entries(publisher_discovery_body(body, 8 * 1024 * 1024), url) : feed_entries(body);
    return out;
}

PublisherCommentPage read_comments(const Site& site, const std::string& body, const std::string& content_type, const std::string& root, const std::string& url) {
    if (site.publisher_comments->json) return extract_publisher_json_comments(body, site, root, url);
    return extract_publisher_comments(HtmlDoc(decode_body(body, content_type, nullptr, site.extraction.default_encoding)), site, root, url);
}

MessagePage read_messages(const Site& site, const std::string& body, const std::string& content_type, const std::string& url) {
    const HtmlDoc doc(decode_body(body, content_type, nullptr, site.extraction.default_encoding));
    MessagePage out;
    if (!site.message_rows->next.empty())
        for (const auto& hit : doc.select(site.message_rows->next)) out.next.push_back(py_strip(attr(hit.node, "href")));
    out.rows = extract_html_messages(doc, url, *site.message_rows, site.extraction, out.unreadable);
    return out;
}

RankedChart read_chart(const Site& site, const std::string& body, const std::string& content_type, const std::string& url, const std::string& day) {
    return read_ranked_chart(HtmlDoc(decode_body(body, content_type, nullptr, site.extraction.default_encoding)), *site.seeds.front().ranked_chart, url, day);
}

struct Forum {
    std::unique_ptr<ForumAdapter> own;
    const ForumAdapter* adapter;
    explicit Forum(const Site& site) : own(site.thread ? recipe_forum(site) : nullptr), adapter(own ? own.get() : &forum_adapter(site.conversation->dialect)) {}
};

// ── what the child is told of a site ──

// The recipe with this one site and without what reading a page has no use for, secrets above all.
json::Value recipe_of(const Spec& spec, const Site& site) {
    auto recipe = spec.canonical_value;
    auto sites = json::Value::array();
    if (const auto* all = spec.canonical_value.find("sites"))
        for (auto one : all->as_array()) {
            if (one.str("site_id") != site.site_id) continue;
            for (const char* key : {"cookies", "cookie_reason", "session", "pace", "schedule", "robots", "keep", "grounding", "references", "user_agent", "tor"}) one.erase(key);
            sites.push(std::move(one));
        }
    if (sites.size()) {
        recipe.set("sites", std::move(sites));
        return recipe;
    }
    // A page found off a site's list has no rules but its time zone.
    Site plain;
    plain.extraction.timezone = site.extraction.timezone;
    return json::parse(R"({"schema":"ghimera.watch/2","watch_id":"page","title":"page","record_source":"outlet_fetch","schedule":"0 0 1 1 *","sites":[{"site_id":"page",)"
                       R"("hosts":["page.invalid"],"seeds":[{"url":"https://page.invalid/","kind":"item"}],"extraction":{"timezone":)" + json::quote(site.extraction.timezone) + "}}]}");
}

json::Value asking(const Spec& spec, const Site& site, const std::string& body) {
    auto request = json::Value::object();
    request.set("recipe", recipe_of(spec, site));
    request.set("rules_sha256", site.extraction.revision);
    request.set("body_b64", base64_encode(body));
    return request;
}

template <class T> T taken(const json::Value& answer) {
    T out;
    wire::unpack(*answer.find("result"), out);
    return out;
}

template <class T> json::Value given(const T& result) {
    auto out = json::Value::object();
    out.set("result", wire::pack(result));
    return out;
}

const std::vector<std::string> kOps{"hello", "barrier", "item", "list", "feed", "sitemap", "article", "comments", "messages", "chart", "thread", "next_page"};

class Child {
public:
    json::Value answer(const std::string& op, const json::Value& ask) {
        auto body = record::unpack_standard(ask.str("body_b64"));
        const auto type = ask.str("content_type"), url = ask.str("url");
        if (op == "barrier") return given(html_barrier(type, body));
        if (op == "sitemap") return given(read_sitemap(body, url, static_cast<size_t>(ask.integer("max_bytes")), static_cast<size_t>(ask.integer("max_entries"))));
        const auto& spec = recipe(*ask.find("recipe"));
        const auto& site = spec.sites.front();
        if (const auto rules = ask.str("rules_sha256"); !rules.empty() && rules != site.extraction.revision)
            throw std::runtime_error("the page reader has other rules for this site than the collector");
        if (op == "item" || op == "article") {
            ItemPage page;
            wire::unpack(*ask.find("page"), page);
            page.body = std::move(body);
            if (op == "article") return given(extract_publisher_page(page.body, page.content_type, page.url, page.link_text, page.date_hint, site));
            const auto* prints = ask.find("prints");
            auto saved = json::Value::object();
            const FieldMemory memory{[&](const std::string& field) { const auto* one = prints->find(field); return one ? std::optional(*one) : std::nullopt; },
                                     [&](const std::string& field, const json::Value& print) { saved.set(field, print); }};
            auto out = given(read_item(site, page, prints ? &memory : nullptr));
            out.set("saved", std::move(saved));
            return out;
        }
        if (op == "list") return given(read_list(site, body, type, url));
        if (op == "feed") return given(read_entries(site.keeps_discovery_url(), site.seeds.at(static_cast<size_t>(ask.integer("seed"))), body, url));
        if (op == "comments") return given(read_comments(site, body, type, ask.str("root"), url));
        if (op == "messages") return given(read_messages(site, body, type, url));
        if (op == "chart") return given(read_chart(site, body, type, url, ask.str("day")));
        const Forum forum(site);
        if (op == "thread") return given(forum.adapter->read(body, url, ask.str("timezone"), ask.find("retain_origin")->as_bool(), &site.media));
        if (op == "next_page") return given(forum.adapter->next_page(body, url, ask.str("page"), static_cast<int>(ask.integer("number"))));
        throw std::runtime_error("the page reader does not know " + op);
    }

private:
    const Spec& recipe(const json::Value& raw) {
        const auto key = json::dump(raw);
        const auto held = recipes_.find(key);
        if (held != recipes_.end()) return held->second;
        if (recipes_.size() >= 64) recipes_.clear();
        return recipes_.emplace(key, spec_from_value(raw)).first->second;
    }
    std::map<std::string, Spec> recipes_;
};

class SealedForum final : public ForumAdapter {
public:
    SealedForum(const PageReader& pages, const Spec& spec, const Site& site) : pages_(pages), spec_(spec), site_(site), here_(site) {}
    std::string thread_url(const std::string& url) const override { return here_.adapter->thread_url(url); }
    std::string read_url(const std::string& thread) const override { return here_.adapter->read_url(thread); }
    int pages_per_visit() const override { return here_.adapter->pages_per_visit(); }
    std::optional<std::string> numbered_tail(const std::string& thread, int from) const override { return here_.adapter->numbered_tail(thread, from); }
    std::optional<int> listed_posts(const std::string& words) const override { return here_.adapter->listed_posts(words); }
    std::string next_page(const std::string& body, const std::string& thread, const std::string& page, int number) const override {
        if (!site_.thread) return here_.adapter->next_page(body, thread, page, number);
        auto request = asking(spec_, site_, body);
        request.set("url", thread);
        request.set("page", page);
        request.set("number", number);
        return taken<std::string>(pages_.ask("next_page", std::move(request)));
    }
    Conversation read(const std::string& body, const std::string& url, const std::string& timezone, bool retain_origin, const MediaRecipe*) const override {
        auto request = asking(spec_, site_, body);
        request.set("url", url);
        request.set("timezone", timezone);
        request.set("retain_origin", retain_origin);
        return taken<Conversation>(pages_.ask("thread", std::move(request)));
    }

private:
    const PageReader& pages_;
    const Spec& spec_;
    const Site& site_;
    Forum here_;
};

json::Value page_request(const Spec& spec, const Site& site, const std::string& body, const std::string& content_type, const std::string& url) {
    auto request = asking(spec, site, body);
    request.set("content_type", content_type);
    request.set("url", url);
    return request;
}

}  // namespace

SealedPages read_sealed_pages(const json::Value& raw) {
    strict::Model m(raw, "sealed_pages");
    SealedPages rules;
    m.literal("schema", "", {"ghimera.sealed-pages/1"}, true);
    rules.processes = static_cast<int>(m.integer("processes", rules.processes, 1, 32));
    rules.timeout_seconds = m.flt("timeout_seconds", rules.timeout_seconds, 0.0, false, 600.0);
    rules.limits.cpu_seconds = static_cast<int>(m.integer("cpu_seconds", rules.limits.cpu_seconds, 1, 600));
    rules.limits.memory_mib = m.integer("memory_mib", rules.limits.memory_mib, 128, 65536);
    rules.limits.answers = static_cast<int>(m.integer("pages_per_process", rules.limits.answers, 1, 100000));
    rules.bubblewrap = m.str("bubblewrap", rules.bubblewrap);
    if (rules.bubblewrap.empty() || rules.bubblewrap.front() != '/') strict::refuse("sealed_pages.bubblewrap", "is an absolute path");
    m.finish();
    return rules;
}

PageReader::PageReader() = default;
PageReader::~PageReader() = default;

PageReader::PageReader(const SealedPages& rules) {
    WorkerPool pool;
    pool.processes = rules.processes;
    pool.sealed = true;
    try {
        worker_ = std::make_unique<Worker>(sealed_command(rules.bubblewrap, {"page-reader", std::to_string(rules.limits.memory_mib), std::to_string(rules.limits.cpu_seconds),
                                                                             std::to_string(rules.limits.answers)}),
                                           rules.timeout_seconds, 10.0, std::function<bool()>{}, std::move(pool));
    } catch (const std::exception& e) {
        throw std::runtime_error("--sealed-pages: the locked-down page reader does not start with " + rules.bubblewrap + " (" + e.what() + ")");
    }
}

std::string PageReader::unsupported(const Site& site) const {
    if (!sealed()) return "";
    for (const auto& seed : site.seeds)
        if (site.owner_post || seed.video_channel || seed.kind == "first_alert")
            return "--sealed-pages does not cover " + seed.kind + " seeds, whose answers are parsed inside the collector";
    return "";
}

json::Value PageReader::ask(const std::string& op, json::Value request) const {
    try {
        return worker_->call(op, std::move(request));
    } catch (const std::exception& e) {
        const std::string why = e.what(), refused = "worker refused " + op + ": ";
        if (starts_with(why, refused)) throw std::runtime_error(why.substr(refused.size()));
        throw std::runtime_error("the locked-down page reader gave no answer (" + why + ")");
    }
}

std::string PageReader::barrier(const std::string& content_type, const std::string& body) const {
    if (!sealed() || (content_type != "text/html" && content_type != "application/xhtml+xml")) return html_barrier(content_type, body);
    auto request = json::Value::object();
    request.set("content_type", content_type);
    request.set("body_b64", base64_encode(body.substr(0, 200001)));  // what the check looks at, and whether there is more
    return taken<std::string>(ask("barrier", std::move(request)));
}

Extracted PageReader::item(const Spec& spec, const Site& site, const ItemPage& page, const FieldMemory* memory) const {
    if (!sealed()) return read_item(site, page, memory);
    auto request = asking(spec, site, page.body);
    request.set("page", wire::pack(page));
    if (memory) {
        auto prints = json::Value::object();
        for (const char* field : {"title", "published", "author", "body"})
            if (const auto held = memory->load(field)) prints.set(field, *held);
        request.set("prints", std::move(prints));
    }
    const auto answer = ask("item", std::move(request));
    if (memory)
        for (const auto& [field, print] : answer.find("saved")->members()) memory->save(field, print);
    return taken<Extracted>(answer);
}

Links PageReader::list(const Spec& spec, const Site& site, const std::string& body, const std::string& content_type, const std::string& url) const {
    return listing(spec, site, body, content_type, url).links;
}

FeedRead PageReader::listing(const Spec& spec, const Site& site, const std::string& body,
                             const std::string& content_type, const std::string& url) const {
    if (!sealed()) return read_list(site, body, content_type, url);
    return taken<FeedRead>(ask("list", page_request(spec, site, body, content_type, url)));
}

FeedRead PageReader::feed(const Spec& spec, const Site& site, const Seed& seed, const std::string& body, const std::string& url) const {
    if (!sealed()) return read_entries(site.keeps_discovery_url(), seed, body, url);
    auto request = page_request(spec, site, body, "", url);
    size_t position = 0;
    while (position < site.seeds.size() && (site.seeds[position].url != seed.url || site.seeds[position].kind != seed.kind)) ++position;
    request.set("seed", static_cast<long long>(position));
    return taken<FeedRead>(ask("feed", std::move(request)));
}

Sitemap PageReader::sitemap(const std::string& body, const std::string& url, long long max_bytes, long long max_entries) const {
    if (!sealed()) return read_sitemap(body, url, static_cast<size_t>(max_bytes), static_cast<size_t>(max_entries));
    auto request = json::Value::object();
    request.set("body_b64", base64_encode(body));
    request.set("url", url);
    request.set("max_bytes", max_bytes);
    request.set("max_entries", max_entries);
    return taken<Sitemap>(ask("sitemap", std::move(request)));
}

PublisherPage PageReader::article(const Spec& spec, const Site& site, const ItemPage& page) const {
    if (!sealed()) return extract_publisher_page(page.body, page.content_type, page.url, page.link_text, page.date_hint, site);
    auto request = asking(spec, site, page.body);
    request.set("page", wire::pack(page));
    return taken<PublisherPage>(ask("article", std::move(request)));
}

PublisherCommentPage PageReader::comments(const Spec& spec, const Site& site, const std::string& body, const std::string& content_type,
                                          const std::string& root, const std::string& url) const {
    if (!sealed()) return read_comments(site, body, content_type, root, url);
    auto request = page_request(spec, site, body, content_type, url);
    request.set("root", root);
    return taken<PublisherCommentPage>(ask("comments", std::move(request)));
}

MessagePage PageReader::messages(const Spec& spec, const Site& site, const std::string& body, const std::string& content_type, const std::string& url) const {
    if (!sealed()) return read_messages(site, body, content_type, url);
    return taken<MessagePage>(ask("messages", page_request(spec, site, body, content_type, url)));
}

RankedChart PageReader::chart(const Spec& spec, const Site& site, const std::string& body, const std::string& content_type, const std::string& url,
                              const std::string& day) const {
    if (!sealed()) return read_chart(site, body, content_type, url, day);
    auto request = page_request(spec, site, body, content_type, url);
    request.set("day", day);
    return taken<RankedChart>(ask("chart", std::move(request)));
}

std::unique_ptr<ForumAdapter> PageReader::forum(const Spec& spec, const Site& site) const {
    return std::make_unique<SealedForum>(*this, spec, site);
}

int page_reader_child(const std::vector<std::string>& arguments) {
    if (arguments.size() != 3) return 2;
    SealLimits limits{std::stoll(arguments[0]), std::stoi(arguments[1]), std::stoi(arguments[2])};
    Child child;
    return serve_sealed(limits, kOps, [&](const auto& op, const auto& request) { return child.answer(op, request); });
}

}  // namespace ghn
