#include "compat/posts.hpp"
#include "owner_post.hpp"

#include <algorithm>
#include <libxml/tree.h>
#include <map>
#include <set>

#include "publisher.hpp"
#include "fetch.hpp"
#include "rx.hpp"
#include "url.hpp"
#include "util.hpp"

namespace ghn {
namespace {

const json::Value empty_object = json::Value::object();

const json::Value& object_at(const json::Value& value, const char* key) {
    const auto* child = value.find(key);
    return child && child->is_object() ? *child : empty_object;
}

std::string digits(const std::string& value) {
    return !value.empty() && value.size() <= 15 &&
                   std::all_of(value.begin(), value.end(), [](char c) { return c >= '0' && c <= '9'; })
               ? value
               : "";
}

std::string number_text(const json::Value& value, const char* key) {
    const auto* number = value.find(key);
    return number && number->is_int() && number->as_int() >= 0 ? digits(std::to_string(number->as_int()))
                                                               : digits(value.str(key));
}

void count_field(json::Value& out, const char* key, const std::string& input) {
    if (auto value = digits(input); !value.empty()) out.set(key, static_cast<int64_t>(std::stoll(value)));
}

std::string capture(const Regex& pattern, const std::string& text) {
    auto match = pattern.search(text);
    return match ? match->group(1) : "";
}

std::string normalize_markup(std::string text) {
    for (auto [from, to] : {std::pair{"\\/", "/"},
                            {"\\u0026", "&"},
                            {"\\u002b", "+"},
                            {"\\u002B", "+"},
                            {"\\u003d", "="},
                            {"\\u003D", "="},
                            {"&amp;", "&"}})
        text = replace_all(std::move(text), from, to);
    return text;
}

bool valid_lead(const OwnerPostLead& lead) {
    static const Regex owner(R"(\A[a-zA-Z0-9_-]{1,40}\z)");
    return owner.search(lead.owner) && !digits(lead.post).empty() && (lead.club.empty() || !digits(lead.club).empty());
}

std::string plain(const std::string& text) {
    HtmlDoc doc("<div>" + text + "</div>");
    return collapse(text_content(doc.body()));
}

std::string meta(const HtmlDoc& doc, const std::string& name) {
    return doc.read({"meta[property='" + name + "']", "meta[name='" + name + "']"}, {"content"});
}

void region_lines(xmlNode* at, std::string& output) {
    static const std::set<std::string> blocks{"p",          "div",     "br",      "li",     "ul",        "ol", "h1",
                                              "h2",         "h3",      "h4",      "h5",     "h6",        "tr", "table",
                                              "blockquote", "section", "article", "figure", "figcaption"};
    for (auto* node = at; node; node = node->next) {
        if ((node->type == XML_TEXT_NODE || node->type == XML_CDATA_SECTION_NODE) && node->content)
            output += reinterpret_cast<const char*>(node->content);
        if (node->type != XML_ELEMENT_NODE) continue;
        const auto tag = tag_of(node);
        const bool block = blocks.count(tag) != 0;
        if (block) output += '\n';
        region_lines(node->children, output);
        if (block && tag != "br") output += '\n';
    }
}

void region(HtmlDoc& doc, const std::vector<std::string>& selectors, const std::string& url, Extracted& out) {
    doc.drop("script,style");
    for (const auto& selector : selectors) {
        const auto hit = doc.select(selector);
        if (hit.empty() || !hit.front().node) continue;
        std::string text;
        region_lines(hit.front().node->children, text);
        text = replace_all(std::move(text), "\xe2\x80\x8b", "");
        auto lines = split(text, '\n');
        for (auto& line : lines)
            line = collapse(line);
        static const Regex blank_lines(R"(\n{3,})");
        out.body = py_strip(blank_lines.sub("\n\n", join(lines, "\n")));
        if (out.body.empty()) continue;
        std::set<std::string> seen;
        for (auto* anchor : doc.iter({"a"}, hit.front().node)) {
            auto href = py_strip(attr(anchor, "href"));
            if (href.empty() || starts_with(href, "#")) continue;
            auto target = url_defrag(url_join(url, href));
            if (!public_http_host(target).empty() && seen.insert(target).second) out.links.push_back(std::move(target));
        }
        return;
    }
}

std::optional<ParsedDate> millis(const std::string& value) {
    if (digits(value).empty()) return {};
    const auto ms = std::stoll(value);
    if (ms <= 100'000'000'000LL || ms > 253'402'300'799'999LL) return {};
    const auto epoch = static_cast<double>(ms) / 1000.0;
    auto iso = utc_iso(epoch);
    iso.replace(iso.size() - 1, 1, "+00:00");
    return ParsedDate{std::move(iso), value, "second", epoch};
}

void describe(json::Value& result, const char* key, const std::string& value) {
    if (!value.empty()) result.set(key, value);
}

}  // namespace

std::string OwnerPostLead::key(const OwnerPostRecipe& recipe) const {
    return recipe.scope() + ":" + (recipe.kind == "cafe" ? ascii_lower(owner) : owner) + "/" + post;
}

json::Value OwnerPostLead::saved() const {
    auto out = json::Value::object();
    out.set("owner", owner);
    out.set("post", post);
    out.set("route", route);
    describe(out, "query", query);
    describe(out, "title", title);
    describe(out, "snippet", snippet);
    describe(out, "published", published);
    describe(out, "club", club);
    return out;
}

std::string owner_post_url(std::string url, const OwnerPostLead& lead) {
    url = replace_all(std::move(url), "{owner}", lead.owner);
    url = replace_all(std::move(url), "{post}", lead.post);
    return replace_all(std::move(url), "{club}", lead.club);
}

double owner_post_seen_until(double at, int retention_days) {
    const auto day = parse_instant(utc_day(at) + "T00:00:00Z").value();
    return day + (retention_days + 1) * 86400.0;
}

std::optional<OwnerPostLead> owner_post_lead(const json::Value& saved) {
    if (!saved.is_object()) return {};
    OwnerPostLead lead{saved.str("owner"), saved.str("post"),    saved.str("route"),     saved.str("query"),
                       saved.str("title"), saved.str("snippet"), saved.str("published"), saved.str("club")};
    if (!valid_lead(lead) || (lead.route != "search" && lead.route != "rss" && lead.route != "section")) return {};
    return lead;
}

std::vector<std::string> owner_post_linked_blogs(const OwnerPostRecipe& recipe, const std::vector<std::string>& links) {
    const Regex pattern(recipe.lead_pattern);
    std::set<std::string> found;
    for (const auto& url : links) {
        const auto match = pattern.search(url);
        if (!match || match->start != 0) continue;
        OwnerPostLead lead;
        lead.owner = match->named("owner").value_or("");
        lead.post = match->named("post").value_or("");
        if (valid_lead(lead)) found.insert(lead.owner);
    }
    return {found.begin(), found.end()};
}

OwnerPostDiscovery owner_post_discovery(const OwnerPostRecipe& recipe, const Seed& seed, const std::string& body) {
    OwnerPostDiscovery out;
    const Regex pattern(recipe.lead_pattern);
    const std::string route = seed.owner_route == PostRoute::search ? "search"
                              : seed.owner_route == PostRoute::feed ? "rss"
                                                                    : "section";
    std::map<std::string, size_t> positions;
    auto remember = [&](OwnerPostLead lead) {
        if (!valid_lead(lead)) return;
        auto [position, inserted] = positions.emplace(lead.key(recipe), out.leads.size());
        if (inserted)
            out.leads.push_back(std::move(lead));
        else {
            auto& prior = out.leads[position->second];
            if (prior.club.empty()) prior.club = std::move(lead.club);
            if (prior.title.empty()) prior.title = std::move(lead.title);
            if (prior.snippet.empty()) prior.snippet = std::move(lead.snippet);
        }
    };
    if (route == "rss") {
        for (const auto& [url, title, date] : feed_entries(body, seed.url, true)) {
            const auto match = pattern.search(url);
            if (match)
                remember({match->named("owner").value_or(""), match->named("post").value_or(""), route, "",
                          py_prefix(title, 512), "", date, ""});
        }
        return out;
    }

    std::string markup = body;
    if (route == "search" && starts_with(py_strip(body), "{")) {
        auto data = json::parse(body);
        markup.clear();
        if (const auto* fragments = data.find("collection"); fragments && fragments->is_array())
            for (const auto& fragment : fragments->as_array())
                markup += fragment.str("html");
        out.next = normalize_markup(data.str("url"));
    }
    markup = normalize_markup(std::move(markup));
    if (route == "search" && out.next.empty() && !recipe.next_pattern.empty()) {
        if (const auto match = Regex(recipe.next_pattern).search(markup)) out.next = match->named("next").value_or("");
    }
    if (!out.next.empty()) {
        out.next = url_defrag(url_join(seed.url, out.next));
        if ((!recipe.pages() && out.next.find("start=") == std::string::npos) ||
            url_split(out.next).scheme != "https" || public_http_host(out.next).empty())
            out.next.clear();
    }
    static const Regex gdid(R"(90000004_([a-fA-F0-9]{8})([a-fA-F0-9]{8}))");
    for (size_t at = 0; at < markup.size() && out.leads.size() < 50000;) {
        const auto match = pattern.search(markup, at);
        if (!match || match->end <= at) break;
        at = match->end;
        OwnerPostLead lead{match->named("owner").value_or(""),
                           match->named("post").value_or(""),
                           route,
                           seed.owner_post_query,
                           "",
                           "",
                           "",
                           ""};
        if (recipe.kind == "cafe" && valid_lead(lead)) {
            const auto start = match->start > 1500 ? match->start - 1500 : 0;
            const auto area = markup.substr(start, match->end - start + 1500);
            for (const auto& alias : gdid.finditer(area)) {
                if (std::stoul(alias.group(2), nullptr, 16) != std::stoull(lead.post)) continue;
                lead.club = std::to_string(std::stoul(alias.group(1), nullptr, 16));
                break;
            }
            const auto opening = markup.rfind('<', match->start);
            const auto closing = markup.find('>', match->end);
            if (opening != std::string::npos && closing != std::string::npos &&
                markup.compare(opening, 3, "<a ") == 0) {
                const auto tag = markup.substr(opening, closing - opening);
                const auto end = markup.find("</a>", closing);
                if (end != std::string::npos && end - closing <= 10000) {
                    auto text = plain(markup.substr(closing + 1, end - closing - 1));
                    if (tag.find("title_link") != std::string::npos) lead.title = py_prefix(text, 512);
                    if (tag.find("dsc_link") != std::string::npos) lead.snippet = py_prefix(text, 2000);
                }
            }
        }
        if (recipe.kind == "blog" &&
            (lead.owner == "PostView" || lead.owner == "PostList" || lead.owner == "BlogHome" ||
             lead.owner == "prologue" || lead.owner == "SympathyHistoryList"))
            continue;
        remember(std::move(lead));
    }
    return out;
}

std::string owner_post_club_id(const std::string& body) {
    static const Regex id(R"pattern(g_sClubId\s*=\s*"([0-9]{1,15})")pattern");
    return capture(id, body);
}

std::string owner_post_reaction_id(const OwnerPostRecipe& recipe, const OwnerPostLead& lead) {
    return (recipe.kind == "blog" ? "" : "ne_") + lead.owner + "_" + lead.post;
}

std::string owner_post_reaction_query(const OwnerPostRecipe& recipe, const std::vector<std::string>& ids) {
    const auto url = recipe.reactions_url;
    std::vector<std::string> wrapped;
    const std::string service = recipe.kind == "blog" ? "BLOG" : "NEWS";
    for (const auto& id : ids)
        wrapped.push_back(service + "%5B" + id + "%5D");
    const auto query = join(wrapped, "%7C");
    return url + (url.find('?') == std::string::npos ? "?" : "&") + "suppress_response_codes=true&q=" + query;
}

json::Value owner_post_reactions(const std::string& body) {
    const auto data = json::parse(body);
    auto out = json::Value::object();
    if (const auto* contents = data.find("contents"); contents && contents->is_array())
        for (const auto& row : contents->as_array()) {
            const auto id = row.str("contentsId");
            if (id.empty()) continue;
            auto counts = json::Value::object();
            if (const auto* reactions = row.find("reactions"); reactions && reactions->is_array())
                for (const auto& value : reactions->as_array()) {
                    const auto key = value.str("reactionType");
                    if (!key.empty()) count_field(counts, key.c_str(), number_text(value, "count"));
                }
            out.set(id, std::move(counts));
        }
    return out;
}

std::string owner_post_delivery_counter(const std::string& watch) {
    return compat::posts::item_key + watch;
}

json::Value owner_post_delivery_checkpoint(const json::Value& item, const std::string& day) {
    const auto* watch = item.find("watch");
    const auto* provider = item.find("provider_record");
    if (!watch || !provider || !starts_with(watch->str("extraction"), compat::posts::prefix)) return {};
    const bool comment = watch->str("extraction") == compat::posts::comment;
    const auto lead = provider->str("lead_key");
    if ((comment && provider->str("comment_id").empty()) || (!comment && lead.empty())) return {};
    auto row = json::Value::object();
    row.set("watch", watch->str("watch_id"));
    row.set("key", comment ? compat::posts::comment_key + item.str("item_id") : compat::posts::item_key + lead);
    row.set("id", item.str("item_id"));
    row.set("version", item.integer("version"));
    row.set("day", day);
    if (!comment) {
        if (const auto* full = provider->find("full_text")) row.set("full_text", *full);
        if (const auto* community = item.find("community")) row.set("community", *community);
    }
    return row;
}

std::optional<OwnerPostObservation> owner_post_observation(const Site& site, const OwnerPostLead& lead,
                                                           const Response& response, std::string& charset) {
    const auto& recipe = *site.owner_post;
    const auto& final_url = response.final_url;
    const auto status = response.status;
    const auto type = response.header("content-type");
    OwnerPostObservation observed;
    auto& out = observed.content;
    auto& row = observed.event;
    std::string body;
    if (recipe.pages()) {
        if (status != 200) return {};
        out = extract_item(response.body, type, final_url, lead.title, lead.published, site.extraction, &site.media,
                           nullptr, &charset);
        if (out.body.empty()) return {};
    } else {
        body = decode_body(response.body, type, &charset, site.extraction.default_encoding);
        out.language = recipe.language;
        out.language_source = "declared";
        out.method = compat::posts::prefix + recipe.kind;
    }
    row.language = out.language;
    row.collected_via = lead.route == "search" ? "keyword" : "watchlist";
    row.provider = json::Value::object();
    row.author = json::Value::object();
    row.community = json::Value::object();
    row.thread = json::Value::object();
    row.engagement = json::Value::object();
    auto page = json::Value::object();
    auto author_id = lead.owner;
    auto club = lead.club;
    std::string name;
    auto community_lead = lead;
    const bool full = status == 200;
    if (recipe.pages()) {
        row.item_id = recipe.scope() + "/" + lead.owner + "/" + lead.post;
        row.community.set("id", lead.owner);
        row.community.set("kind", "page");
        row.author.set("handle", lead.owner);
        name = out.author;
    } else if (recipe.kind == "cafe") {
        auto root = json::Value::object();
        try {
            root = json::parse(body);
        } catch (const std::exception&) {
            if (full) throw;
        }
        const auto& result = object_at(root, "result");
        if (full) {
            const auto& article = object_at(result, "article");
            const auto& cafe = object_at(result, "cafe");
            const auto& writer = object_at(article, "writer");
            if (article.size() == 0) return {};
            HtmlDoc html("<div id='post-content'>" + article.str("contentHtml") + "</div>");
            region(html, {"#post-content"}, owner_post_url(recipe.public_url, lead), out);
            if (auto id = number_text(cafe, "id"); !id.empty()) club = std::move(id);
            out.title = article.str("subject", lead.title);
            name = writer.str("nick");
            author_id = writer.str("memberKey");
            describe(page, "menu", object_at(article, "menu").str("name"));
            describe(page, "nick", name);
            describe(page, "member_key", author_id);
            if (auto* open = article.find("isOpen"); open && open->is_bool()) page.set("is_open", *open);
            out.published = millis(number_text(article, "writeDate"));
            count_field(row.engagement, "views", number_text(article, "readCount"));
            count_field(row.engagement, "replies", number_text(article, "commentCount"));
            describe(row.community, "name", cafe.str("name", lead.owner));
            count_field(page, "members", number_text(cafe, "memberCount"));
            count_field(page, "views", number_text(article, "readCount"));
            count_field(page, "comments", number_text(article, "commentCount"));
            describe(page, "cafe_name", cafe.str("name"));
            describe(page, "cafe_url", cafe.str("url"));
        } else {
            if (status != 401 || (lead.title.empty() && lead.snippet.empty())) return {};
            const auto& more = object_at(result, "more");
            out.title = lead.title;
            out.body = lead.snippet;
            out.method += "_preview";
            author_id.clear();
            describe(row.community, "name", more.str("cafeName", lead.owner));
            count_field(page, "members", number_text(more, "cafeMemberCount"));
            describe(page, "cafe_name", more.str("cafeName"));
            describe(page, "cafe_url", more.str("cafeUrl"));
            page.set("members_only", true);
        }
        if (club.empty()) return {};
        count_field(page, "cafe_id", club);
        static const Regex slug(R"(\A[A-Za-z0-9_]{2,40}\z)");
        if (const auto owner = page.str("cafe_url"); slug.search(owner)) community_lead.owner = owner;
        row.community.set("id", club);
        row.community.set("kind", "group");
        row.item_id = "cafe/" + club + "/" + lead.post;
        if (page.has("members")) {
            row.reach = json::Value::object();
            row.reach.set("basis", "members");
            row.reach.set("value", *page.find("members"));
        }
    } else {
        if (!full) return {};
        HtmlDoc doc(body);
        out.title = meta(doc, "og:title");
        row.community.set("id", lead.owner);
        row.item_id = recipe.kind + "/" + lead.owner + "/" + lead.post;
        if (recipe.kind == "blog") {
            region(doc, {".se-main-container", ".post_ct", ".se_component_wrap", ".post-view"}, final_url, out);
            static const Regex date(R"(addDate\\?"?\s*[:=]\s*\\?"?([0-9]{12,13}))");
            static const Regex comments(R"(commentCount\\?"?\s*[:=]\s*\\?"?([0-9]+))");
            static const Regex blog_no(R"(blogNo\s*=\s*'([0-9]+)')");
            out.published = millis(capture(date, body));
            if (!out.published && !lead.published.empty()) out.published = publisher_date(lead.published);
            if (out.title.empty()) out.title = lead.title;
            auto blog_name = meta(doc, "og:site_name");
            auto divider = blog_name.find(" | ");
            blog_name = divider == std::string::npos ? "" : py_strip(blog_name.substr(divider + 3));
            name = meta(doc, compat::posts::nickname);
            describe(page, "nickname", name);
            if (name.empty()) name = blog_name;
            describe(row.community, "name", blog_name);
            describe(page, "blog_name", blog_name);
            describe(page, "blog_no", capture(blog_no, body));
            count_field(row.engagement, "replies", capture(comments, body));
            count_field(page, "comments", capture(comments, body));
            auto links = json::Value::array();
            for (const auto& author : owner_post_linked_blogs(recipe, out.links))
                links.push(author);
            page.set("linked_blogs", std::move(links));
            row.author.set("handle", lead.owner);
            row.community.set("kind", "page");
        } else {
            region(doc, {"#dic_area", "#newsct_article"}, final_url, out);
            if (out.body.empty()) return {};
            auto stamp = doc.read({"[data-date-time]"}, {"data-date-time"});
            out.published = parse_date(stamp, "Asia/Seoul");
            name = meta(doc, "og:article:author");
            name = py_strip(name.substr(0, name.find(" | ")));
            describe(page, "reporter", doc.read({".media_end_head_journalist_name"}));
            describe(page, "outlet", name);
            author_id = "press/" + lead.owner;
            row.author.set("kind", "media");
            row.community.set("kind", "outlet");
            describe(row.community, "name", name);
        }
    }
    if (out.title.empty() && out.body.empty()) return {};
    if (author_id.empty())
        row.author = {};
    else {
        row.author.set("id", author_id);
        row.author.set("scope", recipe.author_scope);
        describe(row.author, "name", name);
    }
    if (!recipe.community_url.empty()) row.community.set("url", owner_post_url(recipe.community_url, community_lead));
    row.thread.set("post_id", row.item_id);
    row.thread.set("post_kind", "post");
    if (!row.engagement.size()) row.engagement = {};
    describe(page, "title", out.title);
    describe(page, "text", out.body);
    if (out.published) page.set("published", out.published->iso);
    row.provider.set("kind", recipe.kind);
    row.provider.set("route", lead.route);
    row.provider.set("lead_url", owner_post_url(recipe.public_url, lead));
    row.provider.set("full_text", full);
    row.provider.set("page", std::move(page));
    if (!lead.query.empty() || !lead.title.empty() || !lead.snippet.empty()) {
        auto search = json::Value::object();
        describe(search, "query", lead.query);
        describe(search, "title", lead.title);
        describe(search, "snippet", lead.snippet);
        row.provider.set("search", std::move(search));
    }
    return observed;
}

}  // namespace ghn
