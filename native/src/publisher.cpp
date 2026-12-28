#include "compat/external.hpp"
#include "publisher.hpp"

#include <algorithm>
#include <functional>
#include <libxml/tree.h>
#include <map>
#include <set>

#include "api.hpp"
#include "json.hpp"
#include "records.hpp"
#include "rx.hpp"
#include "url.hpp"
#include "util.hpp"

namespace ghn {
namespace {

std::string first_text(const HtmlDoc& doc, const std::string& tag) {
    for (auto* node : doc.iter({tag})) {
        auto text = collapse(text_content(node));
        if (!text.empty()) return text;
    }
    return {};
}

void collect_json_ld(const json::Value& node, json::Value& merged) {
    if (node.is_array()) {
        for (const auto& entry : node.as_array()) collect_json_ld(entry, merged);
        return;
    }
    if (!node.is_object()) return;
    static const std::set<std::string> types{"article", "newsarticle", "analysisnewsarticle", "blogposting",
        "reportagenewsarticle", "opinionnewsarticle", "backgroundnewsarticle", "reviewnewsarticle",
        "liveblogposting", "webpage"};
    const auto type_allowed = [&](const json::Value& type) {
        return type.is_string() && types.count(ascii_lower(type.as_string()));
    };
    if (const auto* type = node.find("@type"); type && (node.has("articleBody") || node.has("headline"))) {
        const bool allowed = type->is_array() ? std::any_of(type->as_array().begin(), type->as_array().end(), type_allowed)
                                             : type_allowed(*type);
        if (allowed)
            for (const auto& [key, value] : node.members())
                if (!merged.has(key)) merged.set(key, value);
    }
    if (const auto* graph = node.find("@graph")) collect_json_ld(*graph, merged);
}

std::string reporter(const json::Value& ld, const std::map<std::string, std::string>& meta) {
    std::vector<std::string> names;
    auto add = [&](const json::Value& author) {
        auto name = collapse(author.is_string() ? author.as_string() : author.str("name"));
        if (!name.empty() && std::find(names.begin(), names.end(), name) == names.end()) names.push_back(std::move(name));
    };
    if (const auto* author = ld.find("author")) {
        if (author->is_array()) for (const auto& entry : author->as_array()) add(entry);
        else add(*author);
    }
    if (names.empty()) {
        for (const char* key : {"author", "article:author"}) {
            auto found = meta.find(key);
            if (found != meta.end() && !starts_with(found->second, "http")) names.push_back(found->second);
        }
    }
    return join(names, ", ");
}

xmlNode* article_scope(const HtmlDoc& doc) {
    std::map<xmlNode*, size_t> totals;
    std::vector<xmlNode*> order;
    auto score = [&](xmlNode* element, size_t weight) {
        if (!element || element->type != XML_ELEMENT_NODE) return;
        auto [entry, inserted] = totals.try_emplace(element, 0);
        if (inserted) order.push_back(element);
        entry->second += weight;
    };
    for (auto* paragraph : doc.iter({"p"})) {
        auto length = py_len(collapse(text_content(paragraph)));
        if (length < 25 || !paragraph->parent) continue;
        score(paragraph->parent, length * 2);
        score(paragraph->parent->parent, length);
    }
    auto best = std::max_element(order.begin(), order.end(), [&](auto* a, auto* b) { return totals.at(a) < totals.at(b); });
    return best == order.end() ? nullptr : *best;
}

std::string encode_publisher_http_url(const std::string& url) {
    auto parsed = url_split(url);
    if (!is_http_url(url) || parsed.netloc.find('@') != std::string::npos) return {};
    static constexpr std::string_view safe = ":/?#[]@!$&'()*+,;=%~-._";
    static constexpr char hex[] = "0123456789ABCDEF";
    std::string encoded;
    for (unsigned char c : url) {
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
            safe.find(c) != std::string_view::npos) encoded += static_cast<char>(c);
        else {
            encoded += '%';
            encoded += hex[c >> 4];
            encoded += hex[c & 15];
        }
    }
    return encoded;
}

}  // namespace

std::string publisher_url(const std::string& url) {
    return encode_publisher_http_url(url_defrag(py_strip(url)));
}

std::string publisher_item_key(const Site& site, const std::string& discovery_url) {
    return site.site_id + ":" + publisher_url(discovery_url);
}

PublisherScope::PublisherScope(const Site& site) : site_(site) {
    for (const auto& pattern : site.follow) follow_.emplace_back(pattern);
    for (const auto& pattern : site.stop) stop_.emplace_back(pattern);
    for (const auto& seed : site.seeds)
        if (seed.kind == "item") direct_.push_back(publisher_url(seed.url));
}

bool PublisherScope::discovery(const std::string& url) const {
    return site_.allows(public_http_host(url)) && !stopped(url);
}

bool PublisherScope::stopped(const std::string& url) const {
    return std::any_of(stop_.begin(), stop_.end(), [&](const auto& pattern) { return pattern.search(url); });
}

bool PublisherScope::article(const std::string& url) const {
    if (std::find(direct_.begin(), direct_.end(), url) != direct_.end()) return site_.allows(public_http_host(url));
    return discovery(url) && (follow_.empty() ||
        std::any_of(follow_.begin(), follow_.end(), [&](const auto& pattern) { return pattern.search(url); }));
}

std::string publisher_legacy_digest(const std::string& url, const std::string& title, const std::string& text,
                                    const std::string& language, const std::string& published, const std::string& author) {
    json::DumpOptions options;
    options.space_after_separator = true;
    return sha256_hex(json::dump(json::Array{url, title, text, language, published, author}, options));
}

static std::optional<ParsedDate> parse_publisher_date(const std::string& date, const std::string& local_zone) {
    static const Regex day("\\A[0-9]{4}-[0-9]{2}-[0-9]{2}\\z");
    static const Regex instant("\\A[0-9]{4}-[0-9]{2}-[0-9]{2}[T ]\\d{2}:\\d{2}(?::\\d{2})?"
                               "(?:[.,](?<subsecond>\\d+))?(?<offset>Z|[+-]\\d{2}:?\\d{2})?\\z");
    static const Regex email("\\A(?:Mon|Tue|Wed|Thu|Fri|Sat|Sun),\\s+\\d{1,2}\\s+[A-Za-z]{3}\\s+\\d{4}\\s+"
                             "\\d{1,2}:\\d{2}(?::\\d{2})?\\s+(?:[+-]\\d{4}|(?i:GMT|UTC|UT|Z|[AECMP][SD]T))\\z");
    auto value = py_strip(date);
    if (value.size() > 128) return std::nullopt;
    const bool day_only = day.search(value).has_value();
    auto timestamp = instant.search(value);
    if (!day_only && !timestamp && !email.search(value)) return std::nullopt;
    if (timestamp && !timestamp->named("offset") && local_zone.empty()) return std::nullopt;
    auto fraction = timestamp ? timestamp->named("subsecond").value_or("") : std::string();
    if (!fraction.empty()) value.erase(value.find_first_of(".,"), fraction.size() + 1);
    auto parsed = parse_date(value, local_zone.empty() || day_only ? "UTC" : local_zone);
    if (!parsed || parsed->raw != value) return std::nullopt;
    if (day_only) parsed->iso = value;
    if (!fraction.empty()) {
        fraction.resize(6, '0');
        auto micros = std::stoi(fraction);
        if (micros) parsed->iso.insert(19, "." + fraction);
        parsed->epoch += micros / 1e6;
    }
    parsed->raw = py_strip(date);
    return parsed;
}

std::optional<ParsedDate> publisher_date(const std::string& date) {
    return parse_publisher_date(date, {});
}

bool publisher_pdf(const std::string& body, const std::string& content_type) {
    auto head = body.find_first_not_of(" \t\r\n\f\v");
    return content_type == "application/pdf" || content_type == "application/x-pdf" ||
           (head != std::string::npos && body.compare(head, 5, "%PDF-") == 0);
}

bool publisher_comment_page_allowed(const Site& site, const std::string& article_url, const std::string& page_url) {
    const auto& plan = site.publisher_comments;
    if (!plan || plan->page_pattern.empty()) return false;
    const auto origin = public_http_origin(page_url);
    const bool delegated = plan->json && !plan->json->host.empty();
    const auto expected = delegated ? "https://" + plan->json->host : public_http_origin(article_url);
    if (origin.empty() || origin != expected || (!delegated && !site.allows(public_http_host(page_url)))) return false;
    return !PublisherScope(site).stopped(page_url) &&
           Regex(plan->page_pattern).search(page_url).has_value();
}

PublisherCommentPage extract_publisher_comments(const HtmlDoc& doc, const Site& site,
                                                const std::string& article_url, const std::string& page_url) {
    PublisherCommentPage page;
    const auto& mapping = *site.publisher_comments;
    if (!mapping.row.empty()) page.rows = extract_html_messages(doc, page_url, mapping, site.extraction, page.unreadable);
    if (mapping.next.empty()) return page;
    for (const auto& hit : doc.select(mapping.next)) {
        auto href = py_strip(attr(hit.node, mapping.next_attribute.c_str()));
        if (href.empty() || starts_with(href, "#")) continue;
        auto url = publisher_url(url_join(page_url, href));
        if (url.empty() || url == article_url || !publisher_comment_page_allowed(site, article_url, url)) {
            page.next_out_of_scope = true;
            continue;
        }
        if (!page.next.empty() && url != page.next) {
            page.next.clear();
            page.ambiguous_next = true;
            break;
        }
        page.next = std::move(url);
    }
    return page;
}

PublisherCommentPage extract_publisher_json_comments(const std::string& bytes, const Site& site,
                                                     const std::string& article_url, const std::string& page_url) {
    const auto& mapping = *site.publisher_comments->json;
    const auto& extraction = site.extraction;
    if (utf8_sanitize(bytes) != bytes) throw std::invalid_argument("publisher comments require valid UTF-8");
    const auto body = py_strip(bytes);
    const auto document = mapping.format == "jsonp" && !starts_with(body, "{") && !starts_with(body, "[") ?
        jsonp_document(body) : json::parse(body);
    const auto field = [](const json::Value& row, const std::string& path) -> const json::Value* {
        if (path.empty()) return nullptr;
        const auto found = record_fields(row, path, false);
        return found.size() == 1 ? found.front() : nullptr;
    };
    const auto text = [&](const json::Value& row, const std::string& path) {
        const auto* value = field(row, path);
        return value && value->is_string() ? py_strip(value->as_string()) : std::string{};
    };
    const auto identifier = [&](const json::Value& row, const std::string& path) {
        const auto* value = field(row, path);
        auto id = value && value->is_int() ? std::to_string(value->as_int()) :
                  value && value->is_string() ? py_strip(value->as_string()) : std::string{};
        static const Regex valid(R"(\A[A-Za-z0-9._~-]{1,128}\z)");
        return valid.search(id) ? id : std::string{};
    };
    const auto* rows = mapping.rows.empty() ? &document : field(document, mapping.rows);
    if (!rows || !rows->is_array()) throw std::invalid_argument("publisher comment rows are unavailable");
    PublisherCommentPage page;
    page.structured = true;
    std::vector<Regex> redactions;
    for (const auto& pattern : extraction.body_redact) redactions.emplace_back(pattern);
    const std::function<void(const json::Value&, const std::string&)> visit = [&](const auto& row, const auto& parent) {
        const auto id = identifier(row, mapping.id);
        if (id.empty()) { ++page.unreadable; return; }
        HtmlMessage message;
        message.id = id;
        message.reply_id = identifier(row, mapping.parent);
        if (message.reply_id.empty()) message.reply_id = parent;
        if (message.reply_id == id) message.reply_id.clear();
        message.author_id = identifier(row, mapping.author_id);
        message.author_name = py_prefix(collapse(text(row, mapping.author_name)), 300);
        const auto permalink = text(row, mapping.permalink);
        if (!permalink.empty()) message.permalink = url_join(article_url, permalink);
        auto& content = message.content;
        content.body = text(row, mapping.body);
        content.published = parse_date(text(row, mapping.published), extraction.timezone);
        content.language = extraction.language.empty() ? "und" : extraction.language;
        content.language_source = extraction.language.empty() ? "undetermined" : "declared";
        std::set<std::string> seen;
        const auto add_link = [&](const std::string& href) {
            if (href.empty() || starts_with(href, "#") || content.links.size() >= 200) return;
            auto absolute = url_join(article_url, href);
            if (is_authored_http_url(absolute) && seen.insert(absolute).second) content.links.push_back(std::move(absolute));
        };
        if (mapping.body_format == "html" && !content.body.empty()) {
            HtmlDoc doc(content.body);
            doc.drop("script,style,template");
            content.body = text_of(doc.body());
            for (const auto& [link, label] : anchors(doc, article_url, AnchorFragments::preserve))
                add_link(link);
        }
        for (const auto& regex : redactions) content.body = regex.sub(extraction.redact_with, content.body);
        if (const auto* links = field(row, mapping.links); links && links->is_array())
            for (const auto& link : links->as_array())
                if (link.is_string()) add_link(link.as_string());
        if (!content.body.empty() || !content.links.empty()) page.rows.push_back(std::move(message));
        else ++page.unreadable;
        if (const auto* replies = field(row, mapping.inline_replies); replies && replies->is_array())
            for (const auto& reply : replies->as_array()) visit(reply, id);
    };
    for (const auto& row : rows->as_array()) visit(row, "");
    const auto* next = field(document, mapping.next);
    if (next && !next->is_null()) {
        auto value = next->is_string() ? py_strip(next->as_string()) :
                     next->is_int() && !mapping.cursor_parameter.empty() ? std::to_string(next->as_int()) : std::string{};
        if (value.empty() && !next->is_string()) throw std::invalid_argument("publisher comment page locator has an invalid type");
        if (!value.empty()) {
            if (mapping.cursor_parameter.empty()) page.next = publisher_url(url_join(page_url, value));
            else if (value.size() <= 512) page.next = api_cursor_url(page_url, mapping.cursor_parameter, value, true);
            if (page.next.empty() || page.next == article_url || !publisher_comment_page_allowed(site, article_url, page.next)) {
                page.next.clear();
                page.next_out_of_scope = true;
            }
        }
    }
    return page;
}

PublisherPage extract_publisher_page(const std::string& body, const std::string& content_type,
                                     const std::string& url, const std::string& title_hint,
                                     const std::string& date_hint, const Site& site) {
    PublisherPage page;
    auto& out = page.article;
    const auto& extraction = site.extraction;
    out.title = title_hint;
    out.language = extraction.language.empty() ? "und" : extraction.language;
    out.language_source = extraction.language.empty() ? "undetermined" : "declared";
    out.published = publisher_date(date_hint);
    out.method = "publisher_html";
    HtmlDoc doc(decode_body(body, content_type, nullptr, extraction.default_encoding));
    if (!doc.root()) return page;
    if (site.publisher_comments) {
        const auto media_type = ascii_lower(py_strip(split(content_type, ';').front()));
        if (media_type == "text/html" || media_type == "application/xhtml+xml") {
            page.comments = extract_publisher_comments(doc, site, url, url);
            if (!site.publisher_comments->row.empty()) doc.drop(site.publisher_comments->row);
        }
    }
    std::map<std::string, std::string> meta;
    for (auto* element : doc.iter({"meta"})) {
        auto key = attr(element, "property");
        if (key.empty()) key = attr(element, "name");
        if (key.empty()) key = attr(element, "itemprop");
        auto value = collapse(attr(element, "content"));
        if (!key.empty() && !value.empty()) meta.try_emplace(ascii_lower(key), std::move(value));
    }
    auto lookup = [&](const char* key) {
        auto one = meta.find(key);
        return one == meta.end() ? std::string() : one->second;
    };
    json::Value ld = json::Value::object();
    for (auto* element : doc.iter({"script"})) {
        if (ascii_lower(attr(element, "type")) != "application/ld+json") continue;
        try { collect_json_ld(json::parse(text_content(element)), ld); }
        catch (const std::runtime_error&) {}  // Malformed optional metadata leaves the page readable.
    }
    out.title = doc.read(extraction.title);
    if (!extraction.title.empty() && out.title.empty()) out.missed.push_back("title");
    if (out.title.empty()) for (const auto& title : {lookup("og:title"), collapse(ld.str("headline")), lookup(compat::external::card_title),
                                                    first_text(doc, "h1"), first_text(doc, "title"), title_hint}) {
        if (!title.empty()) { out.title = title; break; }
    }
    out.author = doc.read(extraction.author);
    auto language = ascii_lower(collapse(attr(doc.root(), "lang")));
    language.resize(std::min(language.size(), language.find_first_of("-_")));
    static const Regex language_tag("\\A[a-z]{2,8}\\z");
    if (language_tag.search(language)) {
        out.language = std::move(language);
        out.language_source = "declared";
    }
    // Configured fields can supply wall times in the outlet's zone.
    auto published = parse_publisher_date(doc.read(extraction.published, {"datetime", "content"}), extraction.timezone);
    const bool configured_date = published.has_value();
    if (!published) for (const auto& date : {lookup("article:published_time"), collapse(ld.str("datePublished")),
                                           lookup("pubdate"), lookup("publishdate"), lookup("datepublished")}) {
        published = publisher_date(date);
        if (published) break;
    }
    if (!published) for (auto* node : doc.iter({"time"})) {
        published = publisher_date(attr(node, "datetime"));
        if (published) break;
    }
    for (const auto& drop : extraction.drop) doc.drop(drop);
    const bool patterned_date = !published && !extraction.published_pattern.empty();
    const bool patterned_author = out.author.empty() && !extraction.author_pattern.empty();
    std::string pattern_text;
    if (patterned_date || patterned_author)
        pattern_text = text_of(doc.body() ? doc.body() : doc.root());
    if (patterned_date) {
        if (const auto match = Regex(extraction.published_pattern).search(pattern_text)) {
            const auto captured = match->group(0);
            published = parse_publisher_date(captured, extraction.timezone);
            if (!published) published = parse_date(captured, extraction.timezone);
            if (published && published->precision == "day") published->iso.resize(10);
        }
    }
    if (published) out.published = std::move(published);

    doc.drop("script, style, noscript, template, nav, header, footer, aside, form, iframe, button, svg, select, figure");
    xmlNode* scope = nullptr;
    std::vector<xmlNode*> body_elements;
    out.body = doc.read(extraction.body, {}, &body_elements);
    if (!extraction.body.empty() && out.body.empty()) out.missed.push_back("body");
    if (!extraction.published.empty() && !configured_date) out.missed.push_back("published");
    const auto minimum = static_cast<size_t>(extraction.min_body_chars ? extraction.min_body_chars : 200);
    if (out.body.empty()) {
        auto original = ld.str("articleBody");
        std::vector<std::string> lines;
        if (py_len(collapse(original)) >= minimum) {
            scope = article_scope(doc);
            for (const auto& line : py_splitlines(original)) {
                auto text = collapse(line);
                if (!text.empty()) lines.push_back(std::move(text));
            }
        } else if ((scope = article_scope(doc))) {
            for (auto* node : doc.iter({"p", "h2", "h3", "h4", "li", "blockquote", "pre"}, scope)) {
                auto text = collapse(text_content(node));
                if (!text.empty() && (lines.empty() || lines.back().find(text) == std::string::npos))
                    lines.push_back(std::move(text));
            }
        }
        out.body = join(lines, "\n");
    }
    if (patterned_author) {
        const Regex pattern(extraction.author_pattern);
        auto author = match_author(pattern, out.body);
        if (!author) author = match_author(pattern, pattern_text);
        if (author) out.author = std::move(*author);
    }
    if (out.author.empty()) out.author = reporter(ld, meta);
    for (const auto& pattern : extraction.title_strip) out.title = py_strip(Regex(pattern).sub("", out.title));
    for (const auto& pattern : extraction.body_redact) out.body = Regex(pattern).sub(extraction.redact_with, out.body);
    if (py_len(out.body) < minimum) out.body.clear();

    if (scope) body_elements.push_back(scope);
    if (!body_elements.empty()) {
        auto base = url;
        auto html_base = doc.read({"base[href]"}, {"href"});
        if (!html_base.empty()) base = url_join(url, html_base);
        std::set<std::string> seen;
        const auto permalink = publisher_url(url);
        for (auto* anchor : doc.iter_in({"a"}, body_elements)) {
            auto href = py_strip(attr(anchor, "href"));
            if (href.empty() || starts_with(href, "#")) continue;
            auto link = encode_publisher_http_url(py_strip(url_join(base, href)));
            if (link != permalink && is_authored_http_url(link) && seen.insert(link).second)
                out.links.push_back(std::move(link));
            if (out.links.size() == 200) break;
        }
    }
    return page;
}

std::string publisher_comment_id(const std::string& source, const std::string& article, const std::string& id) {
    return source + ".comment." + sha256_hex(article + "\n" + id);
}

std::string publisher_comment_state_watch(const std::string& watch) { return watch + ":publisher-comments"; }

}  // namespace ghn
