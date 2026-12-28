#include "compat/posts.hpp"
#include "owner_post_comments.hpp"

#include <algorithm>
#include <charconv>
#include <set>

#include "rx.hpp"
#include "url.hpp"
#include "util.hpp"

namespace ghn {
namespace {

const json::Value* field(const json::Value& row, const std::string& path) {
    if (path.empty()) return nullptr;
    const auto parts = record_fields(row, path, false);
    return parts.size() == 1 ? parts.front() : nullptr;
}

std::string text(const json::Value& row, const std::string& path) {
    const auto* value = field(row, path);
    if (value && value->is_string()) return value->as_string();
    if (value && value->is_int()) return std::to_string(value->as_int());
    return {};
}

int integer(const std::string& input) {
    int number = -1;
    const auto [end, error] = std::from_chars(input.data(), input.data() + input.size(), number);
    return error == std::errc{} && end == input.data() + input.size() ? number : -1;
}

bool identifier(const std::string& value) {
    static const Regex allowed(R"(\A[A-Za-z0-9_-]{1,96}\z)");
    return allowed.search(value).has_value() && value != "0";
}

std::string parameter(const std::string& value) {
    static constexpr char hex[] = "0123456789ABCDEF";
    std::string encoded;
    for (const unsigned char c : value) {
        if ((c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || c == '-' || c == '_' ||
            c == '.' || c == '~')
            encoded += static_cast<char>(c);
        else {
            encoded += '%';
            encoded += hex[c >> 4];
            encoded += hex[c & 15];
        }
    }
    return encoded;
}

json::Value read_response(const std::string& bytes) {
    auto body = py_strip(bytes);
    if (starts_with(body, "{")) return json::parse(body);
    // Public comment surfaces can return JSONP. Treat the wrapper as data and parse just the JSON.
    return jsonp_document(body);
}

OwnerPostObservation observation(const json::Value& row, const OwnerPostRecipe& recipe, const OwnerPostLead& lead,
                                 const std::string& article_id, const std::string& inherited_parent,
                                 const json::Value& community) {
    const auto& plan = *recipe.comments;
    OwnerPostObservation item;
    const auto id = text(row, plan.id);
    auto body = text(row, plan.body);
    if (!identifier(id) || py_strip(body).empty()) return item;
    const auto article_url = owner_post_url(recipe.public_url, lead);
    if (plan.body_format == "html") {
        HtmlDoc doc("<div>" + body + "</div>");
        doc.drop("script,style");
        item.content.body = text_of(doc.body());
        for (const auto& [url, title] : anchors(doc, article_url, AnchorFragments::preserve))
            if (!public_http_host(url).empty()) item.content.links.push_back(url);
    } else
        item.content.body = py_strip(body);
    if (item.content.body.empty()) return {};
    std::set<std::string> linked(item.content.links.begin(), item.content.links.end());
    for (auto& url : plain_http_links(item.content.body))
        if (linked.insert(url).second) item.content.links.push_back(std::move(url));
    item.content.published = parse_date(text(row, plan.published), plan.timezone);
    item.content.language = recipe.language.empty() ? "und" : recipe.language;
    item.content.language_source = recipe.language.empty() ? "undetermined" : "declared";
    item.content.method = recipe.pages() ? "owner_post_comment" : compat::posts::comment;

    auto parent = text(row, plan.parent);
    if (!identifier(parent) || parent == id) parent = inherited_parent;
    auto& event = item.event;
    const auto prefix = article_id + "/comment/";
    event.item_id = prefix + id;
    event.url = plan.permalink.empty() ? article_url
                                       : replace_all(owner_post_url(plan.permalink, lead), "{comment}", parameter(id));
    event.language = item.content.language;
    event.community = community;
    event.collected_via = "comments";
    event.thread = json::Value::object();
    event.thread.set("root_id", article_id);
    event.thread.set("post_id", event.item_id);
    event.thread.set("parent_id", parent.empty() ? article_id : prefix + parent);
    event.thread.set("post_kind", parent.empty() ? "comment" : "reply");
    const auto author = text(row, plan.author_id);
    const auto name = py_prefix(text(row, plan.author_name), 256);
    if (identifier(author) || !name.empty()) {
        event.author = json::Value::object();
        if (identifier(author)) {
            event.author.set("id", author);
            event.author.set("scope", recipe.author_scope);
        }
        if (!name.empty()) event.author.set("name", name);
    }
    event.provider = json::Value::object();
    event.provider.set("article_id", article_id);
    event.provider.set("comment_id", id);
    event.provider.set("article_url", article_url);
    if (!parent.empty()) event.provider.set("parent_comment_id", parent);
    return item;
}

}  // namespace

std::string owner_post_comment_url(const OwnerPostCommentRecipe& plan, const OwnerPostLead& lead,
                                   const std::string& parent, const std::string& cursor) {
    auto url = owner_post_url(parent.empty() ? plan.list_url : plan.replies_url, lead);
    url = replace_all(std::move(url), "{parent}", parameter(parent));
    return replace_all(std::move(url), "{cursor}", parameter(cursor));
}

OwnerPostCommentPage owner_post_comment_page(const std::string& bytes, const OwnerPostRecipe& recipe,
                                             const OwnerPostLead& lead, const std::string& article_id,
                                             const std::string& parent, const std::string& cursor,
                                             const json::Value& community) {
    const auto& plan = *recipe.comments;
    const auto document = read_response(bytes);
    if (const auto* success = document.find("success"); success && success->is_bool() && !success->as_bool())
        throw std::invalid_argument("owner-post returned an unsuccessful comment response");
    const auto* rows = field(document, plan.rows);
    if (!rows || !rows->is_array()) throw std::invalid_argument("owner-post comment rows are unavailable");
    OwnerPostCommentPage page;
    if (!plan.next.empty())
        page.next = text(document, plan.next);
    else if (!plan.total_pages.empty()) {
        const int current = integer(cursor);
        const int total = integer(text(document, plan.total_pages));
        if (current < 0 || total < 0) throw std::invalid_argument("invalid owner-post comment page count");
        if (current < total) page.next = std::to_string(current + 1);
    }
    if (page.next.size() > 512 || page.next == cursor) page.next.clear();

    std::set<std::string> emitted, queued;
    auto add = [&](const json::Value& row, const std::string& parent_id) {
        auto item = observation(row, recipe, lead, article_id, parent_id, community);
        if (!item.event.item_id.empty() && emitted.insert(item.event.item_id).second)
            page.items.push_back(std::move(item));
    };
    for (const auto& row : rows->as_array()) {
        if (!row.is_object()) continue;
        const auto id = text(row, plan.id);
        if (!identifier(id)) continue;
        add(row, parent);
        if (!parent.empty()) continue;
        std::set<std::string> inline_ids;
        if (const auto* nested = field(row, plan.inline_replies); nested && nested->is_array()) {
            for (const auto& reply : nested->as_array()) {
                const auto reply_id = text(reply, plan.id);
                if (identifier(reply_id) && reply_id != id && inline_ids.insert(reply_id).second) add(reply, id);
            }
        }
        if (!plan.replies_url.empty() && integer(text(row, plan.reply_count)) > static_cast<int>(inline_ids.size()) &&
            queued.insert(id).second)
            page.parents.push_back(id);
    }
    return page;
}

}  // namespace ghn
