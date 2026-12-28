#include "forum.hpp"

#include "compat/boards.hpp"
#include "forum_markup.hpp"
#include <curl/curl.h>
#include <functional>
#include <libxml/tree.h>

#include <algorithm>
#include <map>
#include <memory>
#include <set>

#include "dates.hpp"
#include "html.hpp"
#include "rx.hpp"
#include "url.hpp"
#include "util.hpp"

namespace ghn {

namespace {

using forum_markup::post_links;

const json::Value* json_at(const json::Value& row, const std::string& path) {
    const json::Value* value = &row;
    for (const auto& part : split(path, '.')) {
        if (value->is_array()) {
            size_t index = 0;
            try {
                index = std::stoul(part);
            } catch (...) {
                return nullptr;
            }
            if (index >= value->as_array().size()) return nullptr;
            value = &value->as_array()[index];
        } else {
            value = value->find(part);
        }
        if (!value) return nullptr;
    }
    return value;
}

std::string json_text(const json::Value* value) {
    if (!value || value->is_null() || value->is_array() || value->is_object()) return "";
    return py_strip(value->is_string() ? value->as_string() : json::dump(*value));
}

std::string post_time(const std::string& text, const std::string& zone, std::string* raw = nullptr) {
    if (raw) *raw = text;
    static const Regex epoch(R"(\A([0-9]{10})(?:[0-9]{3})?(?:\.[0-9]+)?\z)");
    if (auto seconds = epoch.search(text)) return utc_iso(std::stod(seconds->group(1)));
    if (auto parsed = parse_date(text, zone)) return parsed->iso;
    return "";
}

std::string query_escape(const std::string& text) {
    std::unique_ptr<char, decltype(&curl_free)> escaped(
        curl_easy_escape(nullptr, text.c_str(), static_cast<int>(text.size())), curl_free);
    return escaped ? escaped.get() : "";
}

class RecipeForum final : public ForumAdapter {
public:
    explicit RecipeForum(const Site& site) : site_(site), t_(*site.thread) {
        for (const auto& [pattern, out] : {std::pair{&t_.replies_to, &replies_},
                                           {&t_.anonymous, &anonymous_},
                                           {&t_.closed, &closed_},
                                           {&t_.deleted, &deleted_},
                                           {&t_.growth, &growth_},
                                           {&site.item_id_pattern, &id_}})
            if (!pattern->empty()) out->emplace(*pattern);
    }

    std::string thread_url(const std::string& url) const override { return canonical_url(url_defrag(url)); }
    int pages_per_visit() const override { return t_.pages_per_visit; }

    std::string read_url(const std::string& thread) const override {
        return t_.comments_url.empty() ? thread : address(t_.comments_url, thread, "", "");
    }

    std::optional<int> listed_posts(const std::string& listed) const override {
        if (!growth_) return std::nullopt;
        const auto match = growth_->search(listed);
        if (!match) return std::nullopt;
        std::string digits;
        for (char c : match->groups.size() > 1 ? match->group(1) : match->group(0))
            if (c >= '0' && c <= '9') digits += c;
        if (digits.empty() || digits.size() > 8) return std::nullopt;
        return std::stoi(digits);
    }

    std::string next_page(const std::string& body, const std::string& thread, const std::string& page,
                          int number) const override {
        const auto counted = [&](const std::string& cursor) {
            return address(t_.pages, thread, std::to_string(t_.first_page + number + 1), cursor);
        };
        if (t_.next.empty()) {
            if (t_.pages.empty()) return "";
            auto target = counted("");
            if (number < 1 || t_.json) return target;
            // A page that links to its neighbours but not to a following page is the last one.
            std::set<std::string> earlier, linked;
            for (int page_number = t_.first_page + 1; page_number < t_.first_page + number; ++page_number)
                earlier.insert(address(t_.pages, thread, std::to_string(page_number), ""));
            HtmlDoc doc(body);
            for (const auto& [link, _] : anchors(doc, page))
                linked.insert(link);
            const bool paged =
                std::any_of(earlier.begin(), earlier.end(), [&](const auto& link) { return linked.contains(link); });
            return paged && !linked.contains(target) ? "" : target;
        }
        std::string found;
        if (t_.json) {
            found = json_text(json_at(parse_json(body), t_.next));
            if (found == "false" || found == "0") found.clear();
        } else {
            HtmlDoc doc(body);
            for (const auto& hit : doc.select(t_.next)) {
                found = py_strip(hit.node ? attr(hit.node, "href") : hit.text);
                if (!found.empty()) break;
            }
        }
        if (found.empty() || starts_with(found, "#") || starts_with(found, "javascript:")) return "";
        return url_defrag(t_.pages.empty() ? url_join(page, found) : counted(found));
    }

    Conversation read(const std::string& body, const std::string& url, const std::string& zone, bool,
                      const MediaRecipe* media) const override {
        Conversation c;
        c.board = site_.site_id;
        c.canonical_url = thread_url(url);
        const auto id = id_ ? id_->search(c.canonical_url) : std::nullopt;
        const auto named = id ? id->named("id").value_or("") : "";
        c.thread_key = site_.site_id + "/" + (named.empty() ? sha256_hex(c.canonical_url).substr(0, 16) : named);
        if (t_.json)
            read_json(c, body, url, zone);
        else
            read_html(c, body, url, zone, media);
        if (t_.newest_first) std::reverse(c.posts.begin() + (has_opening(c) ? 1 : 0), c.posts.end());
        return c;
    }

private:
    const Site& site_;
    const ThreadRecipe& t_;
    std::optional<Regex> replies_, anonymous_, closed_, deleted_, growth_, id_;

    static bool has_opening(const Conversation& c) { return !c.posts.empty() && c.posts.front().key == "0"; }

    static json::Value parse_json(const std::string& body) {
        static const Regex wrapped(R"((?s)\A\s*[A-Za-z_$][\w$.]*\s*\((.*)\)\s*;?\s*\z)");
        if (auto inner = wrapped.search(body)) return json::parse(inner->group(1));
        return json::parse(body);
    }

    std::string address(const std::string& form, const std::string& thread, const std::string& page,
                        const std::string& cursor) const {
        const auto id = id_ ? id_->search(thread) : std::nullopt;
        std::string out;
        for (size_t i = 0; i < form.size(); ++i) {
            if (form[i] != '{') {
                out += form[i];
                continue;
            }
            const auto close = form.find('}', i);
            auto name = form.substr(i + 1, close - i - 1);
            const bool query = ends_with(name, ":query");
            if (query) name.resize(name.size() - 6);
            std::string value = name == "thread"   ? thread
                                : name == "page"   ? page
                                : name == "cursor" ? cursor
                                : id               ? id->named(name).value_or("")
                                                   : "";
            // A cursor is the site's own opaque text, so it is always encoded.
            out += query || name == "cursor" ? query_escape(value) : value;
            i = close;
        }
        return out;
    }

    static std::string keep(const std::string& value, const std::string& pattern) {
        if (pattern.empty() || value.empty()) return value;
        const auto match = Regex(pattern).search(value);
        if (!match) return "";
        std::string out;
        for (size_t i = 1; i < match->groups.size(); ++i)
            if (!match->group(i).empty()) out += (out.empty() ? "" : " ") + match->group(i);
        return match->groups.size() > 1 ? out : match->group(0);
    }

    void finish(Conversation& c, ForumPost& p, const std::string& raw_id, const std::string& time,
                const std::string& parent, const std::string& zone, std::set<std::string>& seen) const {
        static const Regex safe(R"(\A[A-Za-z0-9._~-]{1,100}\z)");
        p.key = safe.search(raw_id) ? raw_id : "h" + sha256_hex(raw_id).substr(0, 24);
        p.posted_at = post_time(time, zone);
        if (deleted_ && deleted_->search(p.text)) p.deleted = true;
        // Without a word, a picture or a link there is nothing to keep (a silent bookmark, an advert row).
        if (raw_id.empty() || (py_strip(p.text).empty() && p.links.empty() && p.media.empty() && !p.deleted) ||
            !seen.insert(p.key).second)
            return;
        if (t_.numbered) {
            try {
                p.n = std::stoi(raw_id);
            } catch (...) {
                return;
            }
            if (p.n < 1 || p.n > 1'000'000) return;
        }
        const auto answer = [&](const std::string& id) {
            const auto key = safe.search(id) ? id : "h" + sha256_hex(id).substr(0, 24);
            if (!id.empty() && key != p.key && p.reply_ids.size() < 32 &&
                std::find(p.reply_ids.begin(), p.reply_ids.end(), key) == p.reply_ids.end())
                p.reply_ids.push_back(key);
        };
        if (parent != "0" && parent != "null" && parent != "false") answer(parent);
        if (replies_) {
            for (const auto& match : replies_->finditer(nfkc_lite(p.text)))
                answer(py_strip(match.groups.size() > 1 ? match.group(1) : match.group(0)));
        } else if (t_.numbered) {
            for (int n : reply_refs(p.text, p.n))
                answer(std::to_string(n));
        }
        if (anonymous_ && (p.author.name.empty() || anonymous_->search(p.author.name))) p.author.anonymous = true;
        c.posts.push_back(std::move(p));
    }

    static void count(ForumPost& p, const std::string& name, const std::string& text) {
        std::string digits;
        for (char ch : nfkc_lite(text)) {
            if (ch >= '0' && ch <= '9')
                digits += ch;
            else if (!digits.empty() && ch != ',')
                break;
        }
        if (!digits.empty() && digits.size() < 16) p.counts.emplace_back(name, std::stoll(digits));
    }

    void read_html(Conversation& c, const std::string& body, const std::string& url, const std::string& zone,
                   const MediaRecipe* media) const {
        HtmlDoc doc(body);
        c.title = t_.title.empty() ? doc.read({"h1"}) : doc.read({t_.title});
        if (c.title.empty()) c.title = doc.read({"title"});
        for (const auto& selector : t_.drop)
            doc.drop(selector);
        std::vector<xmlNode*> rows;
        for (const auto& hit : doc.select(t_.post))
            if (hit.node) rows.push_back(hit.node);
        const std::set<const xmlNode*> row_nodes(rows.begin(), rows.end());
        const auto owner = [&](const xmlNode* node) -> const xmlNode* {
            for (; node; node = node->parent)
                if (row_nodes.contains(node)) return node;
            return nullptr;
        };
        const auto value = [&](const ThreadField& field, xmlNode* row, xmlNode** element = nullptr) -> std::string {
            if (field.empty()) return "";
            const auto take = [&](const Hit& hit) {
                if (!hit.node) return keep(py_strip(hit.text), field.pattern);
                return keep(py_strip(field.attribute.empty() ? collapse(text_of(hit.node))
                                                             : attr(hit.node, field.attribute.c_str())),
                            field.pattern);
            };
            if (field.selector.empty()) return take(Hit{row, {}});
            for (const auto& hit : doc.select(field.selector, row)) {
                if (hit.node && owner(hit.node) != (row_nodes.contains(row) ? row : nullptr)) continue;
                auto found = take(hit);
                if (found.empty()) continue;
                if (element) *element = hit.node;
                return found;
            }
            return "";
        };
        const auto fill = [&](ForumPost& p, const ThreadField& field, xmlNode* row) {
            xmlNode* element = nullptr;
            if (field.selector.empty() && field.attribute.empty()) return;
            value(ThreadField{field.selector, field.attribute, ""}, row, &element);
            // An empty text still has its place: a post can be only a picture.
            if (!element && !field.selector.empty())
                for (const auto& hit : doc.select(field.selector, row))
                    if (hit.node && owner(hit.node) == (row_nodes.contains(row) ? row : nullptr)) {
                        element = hit.node;
                        break;
                    }
            if (!element) return;
            p.text = field.attribute.empty() ? text_of(element,
                                                       [&](const xmlNode* node) -> std::optional<std::string> {
                                                           if (node != element && row_nodes.contains(node)) return "";
                                                           return std::nullopt;
                                                       })
                                             : py_strip(attr(element, field.attribute.c_str()));
            if (!field.pattern.empty()) p.text = keep(p.text, field.pattern);
            for (const auto& pattern : site_.extraction.body_redact)
                p.text = Regex(pattern).sub(site_.extraction.redact_with, p.text);
            p.links = post_links(element, url);
            if (media && media->capture) p.media = find_media(doc, url, *media, p.links, element);
            append_http_links(p.links, plain_http_links(p.text), 50);
            if (py_strip(p.text).empty() && p.links.empty()) {  // only a picture: its address is what was said
                for (const auto& hit : doc.select("xpath:.//img", element)) {
                    std::string source;
                    for (const char* name : {"data-src", "data-original", "src"})
                        if (source = attr(hit.node, name); !source.empty() && !starts_with(source, "data:")) break;
                    if (const auto target = url_join(url, source); !source.empty() && is_authored_http_url(target))
                        append_http_links(p.links, {target}, 50);
                }
            }
        };
        std::set<std::string> seen;
        if (!t_.opening_body.empty()) {
            ForumPost p;
            xmlNode* page = doc.root();
            fill(p, t_.opening_body, page);
            p.key = "0";
            p.author.name = py_prefix(value(t_.opening_author, page), 300);
            p.posted_at = post_time(value(t_.opening_time, page), zone, &c.published_raw);
            if (anonymous_ && anonymous_->search(p.author.name)) p.author.anonymous = true;
            if (!py_strip(p.text).empty()) {
                seen.insert("0");
                c.published_at = p.posted_at;
                c.posts.push_back(std::move(p));
            }
        }
        for (auto* row : rows) {
            ForumPost p;
            fill(p, t_.body, row);
            p.author.name = py_prefix(value(t_.author, row), 300);
            p.author.user_id = py_prefix(value(t_.author_id, row), 200);
            if (const auto link = value(t_.permalink.attribute.empty() && !t_.permalink.empty()
                                            ? ThreadField{t_.permalink.selector, "href", t_.permalink.pattern}
                                            : t_.permalink,
                                        row);
                !link.empty())
                if (auto target = url_join(url, link); is_authored_http_url(target)) p.permalink = std::move(target);
            for (const auto& [name, field] : t_.counts)
                count(p, name, value(field, row));
            auto parent = value(t_.parent, row);
            if (parent.empty())  // a reply nested inside the post it answers
                if (const auto* above = owner(row->parent)) parent = value(t_.id, const_cast<xmlNode*>(above));
            finish(c, p, value(t_.id, row), value(t_.time, row), parent, zone, seen);
        }
        if (closed_ && closed_->search(body)) c.closed = true;
    }

    std::string field(const json::Value& row, const ThreadField& f) const {
        return f.empty() ? "" : keep(json_text(json_at(row, f.selector)), f.pattern);
    }

    std::string words(const std::string& text) const {
        if (!t_.body_html || text.empty()) return text;
        HtmlDoc doc("<html><body>" + text + "</body></html>");
        return doc.body() ? text_of(doc.body()) : "";
    }

    void read_json(Conversation& c, const std::string& body, const std::string& url, const std::string& zone) const {
        const auto page = parse_json(body);
        if (!t_.title.empty()) c.title = json_text(json_at(page, t_.title));
        std::set<std::string> seen;
        if (!t_.opening_body.empty()) {
            ForumPost p;
            p.key = "0";
            p.text = words(field(page, t_.opening_body));
            p.author.name = py_prefix(field(page, t_.opening_author), 300);
            p.posted_at = post_time(field(page, t_.opening_time), zone, &c.published_raw);
            append_http_links(p.links, plain_http_links(p.text), 50);
            if (!p.text.empty()) {
                seen.insert("0");
                c.published_at = p.posted_at;
                c.posts.push_back(std::move(p));
            }
        }
        std::function<void(const json::Value*, const std::string&, int)> walk =
            [&](const json::Value* rows, const std::string& above, int depth) {
                if (!rows || !rows->is_array() || depth > 20) return;
                for (const auto& row : rows->as_array()) {
                    if (!row.is_object()) continue;
                    ForumPost p;
                    p.text = words(field(row, t_.body));
                    for (const auto& pattern : site_.extraction.body_redact)
                        p.text = Regex(pattern).sub(site_.extraction.redact_with, p.text);
                    append_http_links(p.links, plain_http_links(p.text), 50);
                    p.author.name = py_prefix(field(row, t_.author), 300);
                    p.author.user_id = py_prefix(field(row, t_.author_id), 200);
                    if (const auto link = field(row, t_.permalink); !link.empty())
                        if (auto target = url_join(url, link); is_authored_http_url(target))
                            p.permalink = std::move(target);
                    for (const auto& [name, f] : t_.counts)
                        count(p, name, field(row, f));
                    const auto id = field(row, t_.id);
                    const auto parent = field(row, t_.parent);
                    finish(c, p, id, field(row, t_.time), parent.empty() ? above : parent, zone, seen);
                    if (!t_.nested.empty()) walk(json_at(row, t_.nested), id, depth + 1);
                }
            };
        const auto* rows = json_at(page, t_.post);
        if (!rows || !rows->is_array()) throw ForumError("the JSON has no list at " + t_.post);
        walk(rows, "", 0);
        if (closed_ && closed_->search(body)) c.closed = true;
    }
};

}  // namespace

std::unique_ptr<ForumAdapter> recipe_forum(const Site& site) {
    return std::make_unique<RecipeForum>(site);
}

std::string ForumPost::digest() const {
    std::string basis = std::to_string(n) + "\n" + author.name + "\n" + author.daily_id + "\n" + author.trip + "\n" +
                        posted_at + "\n" + push_tag + "\n" + collapse(text) + (deleted ? "\n[deleted]" : "");
    if (!origin_metadata.empty()) basis += "\n" + sha256_hex(join(origin_metadata, "\n"));
    if (!links.empty()) {
        auto authored = json::Value::array();
        for (const auto& link : links)
            authored.push(link);
        basis += "\n" + json::dump(authored);
    }
    if (replies_from_markup || !quoted_id.empty()) {
        auto references = json::Value::object();
        auto replies = json::Value::array();
        for (int reply : replies_to)
            replies.push(reply);
        references.set("replies_to", std::move(replies));
        references.set("quoted_id", quoted_id);
        if (!quoted_url.empty()) references.set("quoted_url", quoted_url);
        basis += "\n" + json::dump(references);
    }
    return sha256_hex(basis);
}

json::Value ForumPost::to_json(ForumLayout layout, const std::string& thread_key) const {
    json::Value p = json::Value::object();
    p.set("n", n);
    p.set("post_id", thread_key + "#" + key);
    json::Value a = json::Value::object();
    if (!author.name.empty()) a.set("name", author.name);
    if (author.anonymous) a.set("anonymous", true);
    if (!author.user_id.empty() && layout != ForumLayout::numbered_board) a.set("user_id", author.user_id);
    if (!author.nickname.empty()) a.set("nickname", author.nickname);
    if (!author.trip.empty()) a.set("trip", author.trip);
    if (!author.daily_id.empty()) a.set("daily_id", author.daily_id);
    if (author.cap) a.set("cap", true);
    p.set("author", a);
    if (!posted_at.empty()) p.set("posted_at", posted_at);
    p.set("text", text);
    json::Value r = json::Value::array();
    for (int x : replies_to)
        r.push(x);
    p.set("replies_to", r);
    if (!quoted_id.empty()) p.set("quoted_id", quoted_id);
    if (!quoted_url.empty()) p.set("quoted_url", quoted_url);
    if (!links.empty()) {
        json::Value l = json::Value::array();
        for (const auto& x : links)
            l.push(x);
        p.set("links", l);
    }
    if (!push_tag.empty()) p.set("push", push_tag);
    if (deleted) p.set("deleted", true);
    if (!permalink.empty()) p.set("url", permalink);
    if (!counts.empty()) {
        json::Value c = json::Value::object();
        for (const auto& [name, value] : counts)
            c.set(name, value);
        p.set("counts", c);
    }
    return p;
}

std::vector<int> reply_refs(const std::string& text, int own_n) {
    static const Regex ref(
        "(?:>>|＞＞|≫)\\s*(\\d{1,4}(?:\\s*-\\s*\\d{1,4})?(?:\\s*,\\s*\\d{1,4}(?:\\s*-\\s*\\d{1,4})?)*)");
    std::vector<int> out;
    std::set<int> seen;
    for (const auto& m : ref.finditer(nfkc_lite(text))) {
        for (std::string part : split(m.group(1), ',')) {
            part = replace_all(py_strip(part), " ", "");
            int a, b;
            size_t dash = part.find('-');
            try {
                if (dash == std::string::npos)
                    a = b = std::stoi(part);
                else {
                    a = std::stoi(part.substr(0, dash));
                    b = std::stoi(part.substr(dash + 1));
                }
            } catch (...) {
                continue;
            }
            if (b < a) std::swap(a, b);
            if (b - a > 20) b = a + 20;  // a range is bounded: ">>1-1000" names no conversation partner
            for (int x = a; x <= b; ++x) {
                if (x >= 1 && (own_n <= 0 || x < own_n) && seen.insert(x).second) out.push_back(x);
                if (out.size() >= 32) return out;
            }
        }
    }
    return out;
}

void mark_anonymous(std::vector<ForumPost>& posts) {
    std::map<std::string, int> counts;
    int named = 0;
    for (const auto& p : posts)
        if (p.author.trip.empty() && !p.author.cap && !p.author.name.empty()) {
            counts[p.author.name]++;
            named++;
        }
    std::string dominant;
    int best = 0;
    for (const auto& [k, v] : counts)
        if (v > best) {
            best = v;
            dominant = k;
        }
    bool dominant_is_default = named >= 5 && best * 10 >= named * 3;  // the board's default name
    for (auto& p : posts) {
        if (p.author.name.find("名無し") != std::string::npos) p.author.anonymous = true;
        if (dominant_is_default && p.author.name == dominant && p.author.trip.empty() && !p.author.cap)
            p.author.anonymous = true;
    }
}

namespace {
constexpr BoardDialect dialects[] = {
    {"numbered_board", ForumLayout::numbered_board, {}, numbered_board},
    {"bbs_article", ForumLayout::bbs_article, {}, bbs_article},
    {compat::boards::numbered, ForumLayout::numbered_board, compat::boards::numbered_scope, numbered_board},
    {compat::boards::article, ForumLayout::bbs_article, compat::boards::article_scope, bbs_article},
};
}  // namespace

const BoardDialect* board_dialect(std::string_view name) {
    const auto match = std::ranges::find(dialects, name, &BoardDialect::name);
    return match == std::end(dialects) ? nullptr : match;
}

const ForumAdapter& forum_adapter(std::string_view dialect) {
    if (const auto* entry = board_dialect(dialect)) return entry->reader();
    throw ForumError("unknown conversation dialect " + std::string(dialect));
}

std::string transcript(const Conversation& c) {
    std::string out;
    for (const auto& p : c.posts) {
        if (!out.empty()) out += "\n\n";
        std::string head;
        if (c.layout == ForumLayout::bbs_article) {
            head = p.n == 0 ? (p.author.name.empty() ? "" : p.author.name) : p.push_tag + " " + p.author.user_id;
            head = "#" + std::to_string(p.n) + " " + head;
        } else {
            head = ">>" + std::to_string(p.n) + " " + p.author.name;
            if (!p.author.trip.empty()) head += " " + p.author.trip;
            if (!p.author.daily_id.empty()) head += " ID:" + p.author.daily_id;
        }
        if (!p.posted_at.empty()) head += " " + p.posted_at;
        out += py_strip(head) + "\n" + (p.deleted ? std::string("[deleted]") : p.text);
    }
    return out;
}

}  // namespace ghn
