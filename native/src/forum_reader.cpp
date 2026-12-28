#include "compat/boards.hpp"
#include "source_readers.hpp"

#include <algorithm>
#include <set>

#include "ability_context.hpp"
#include "forum.hpp"
#include "item.hpp"
#include "item_evidence.hpp"
#include "page_revisits.hpp"
#include "registry.hpp"
#include "robots_entry.hpp"
#include "run_context.hpp"

namespace ghn {

namespace {

std::string jst_day(const std::string& posted_at) {
    return posted_at.size() >= 10 ? posted_at.substr(0, 10) : "";
}

json::Value post_author(ForumLayout layout, const json::Value& pa, const std::string& posted_at,
                        const std::string& host) {
    json::Value a = json::Value::object();
    if (layout == ForumLayout::selectors) {
        const auto id = pa.str("user_id");
        if (!id.empty()) {
            a.set("id", id);
            a.set("scope", host);
        }
        const auto* anonymous = pa.find("anonymous");
        if (!pa.str("name").empty() && !(anonymous && anonymous->as_bool())) a.set("name", pa.str("name"));
        return a;
    }
    if (layout == ForumLayout::bbs_article) {
        std::string uid = pa.str("user_id");
        if (!uid.empty()) {
            a.set("id", uid);
            a.set("handle", uid);
            a.set("scope", host);
        }
        std::string nick = pa.str("nickname");
        if (!nick.empty()) a.set("name", nick);
        return a;
    }
    bool anonymous = pa.find("anonymous") && pa.find("anonymous")->as_bool();
    std::string name = pa.str("name"), trip = pa.str("trip"), daily = pa.str("daily_id");
    bool cap = pa.find("cap") && pa.find("cap")->as_bool();
    if (!anonymous && !name.empty()) a.set("name", name + (trip.empty() ? "" : " " + trip));
    if (cap) {
        std::string handle = py_strip(replace_all(name, "★", ""));
        if (!handle.empty()) {
            a.set("id", handle);
            a.set("scope", host);
        }
    } else if (!trip.empty()) {
        a.set("id", "trip:" + trip);
        a.set("scope", host);
    } else if (!daily.empty() && daily != "???" && !jst_day(posted_at).empty()) {
        a.set("id", daily + "@" + jst_day(posted_at));  // a daily ID is a pseudonym for one board-day
        a.set("scope", host);
    }
    return a;
}

std::string display_author(const json::Value& post) {
    const json::Value* a = post.find("author");
    if (!a) return "";
    std::string out = a->str("name");
    if (!a->str("trip").empty()) out += " " + a->str("trip");
    if (!a->str("daily_id").empty()) out += " ID:" + a->str("daily_id");
    if (!a->str("user_id").empty() && out.empty()) out = a->str("user_id");
    return py_strip(out);
}

void mark_anonymous_json(std::vector<json::Value>& posts) {
    std::map<std::string, int> counts;
    int named = 0;
    for (const auto& p : posts) {
        const json::Value* a = p.find("author");
        if (!a) continue;
        bool cap = a->find("cap") && a->find("cap")->as_bool();
        if (a->str("trip").empty() && !cap && !a->str("name").empty()) {
            counts[a->str("name")]++;
            named++;
        }
    }
    std::string dominant;
    int best = 0;
    for (const auto& [k, v] : counts)
        if (v > best) {
            best = v;
            dominant = k;
        }
    bool dominant_default = named >= 5 && best * 10 >= named * 3;
    for (auto& p : posts) {
        json::Value* a = p.find("author");
        if (!a) continue;
        std::string name = a->str("name");
        bool cap = a->find("cap") && a->find("cap")->as_bool();
        bool anon = name.find("名無し") != std::string::npos ||
                    (dominant_default && name == dominant && a->str("trip").empty() && !cap);
        if (anon) a->set("anonymous", true);
    }
}

}  // namespace

// A page as text, through the browser when the site asks for that.
std::string SourceReaders::page_html(Run& run, const Site& site, const Response& response, std::string* charset,
                                     json::Value* render) {
    auto html = decode_body(response.body, response.header("content-type"), charset, site.extraction.default_encoding);
    if (!site.thread || !renders(site, response)) return html;
    auto page = engine_.render_page(run, site, response);
    if (render) *render = std::move(page.evidence);
    return std::move(page.html);
}

struct SourceReaders::ThreadPages {
    json::Value progress = json::Value::object();  // last: the newest page read; next: where to go on
    bool unfinished = false;
    int count = 1;
    std::map<std::string, RawBody> originals;
    std::map<std::string, std::pair<std::string, std::string>> sources;  // post -> its page and that page's digest
};

// A thread's first page is read on every visit. After it, a visit goes on from the last page known,
// so a thread of any length costs a few requests; what a visit has no room for, the next run reads.
SourceReaders::ThreadPages SourceReaders::read_thread_pages(Run& run, const Site& site, const ForumAdapter& forum,
                                                            const std::string& key, const std::set<std::string>& stored,
                                                            const std::string& url, const std::string& body,
                                                            const std::string& page, Conversation& c) {
    ThreadPages out;
    if (site.thread->next.empty() && site.thread->pages.empty()) return out;
    const bool newest_first = site.thread->newest_first;
    const auto saved = json::parse(engine_.state_.control_get("thread_page:" + run.spec.watch_id, key).value_or("{}"));
    std::set<std::string> have;
    const auto unseen = [&](const std::vector<ForumPost>& posts) {
        return std::any_of(posts.begin(), posts.end(),
                           [&](const auto& p) { return p.key != "0" && !stored.contains(p.key); });
    };
    for (const auto& p : c.posts)
        have.insert(p.key);
    out.progress = saved;
    std::string current = page, text = body;
    int number = 0;
    std::string next = forum.next_page(text, url, current, number);
    int next_number = 1;
    const auto resume = [&](const char* where, const char* position) {
        if (saved.str(where).empty()) return false;
        next = saved.str(where);
        next_number = static_cast<int>(saved.integer(position));
        return true;
    };
    bool older = false;  // newest first: past the new posts, back where an earlier visit stopped
    if (!newest_first) {
        if (!stored.empty() && !resume("next", "next_number")) resume("last", "last_number");
    } else if (!stored.empty() && !unseen(c.posts)) {
        older = resume("next", "next_number");
        if (!older) next.clear();
    }
    const auto stop_at = [&](const std::string& address, int position) {
        out.unfinished = !address.empty();
        out.progress.set("next", address);
        out.progress.set("next_number", position);
    };
    stop_at("", 0);
    std::set<std::string> visited{current};
    for (int room = forum.pages_per_visit() - 1; !next.empty(); --room) {
        if (!visited.insert(next).second) break;
        if (room <= 0 || (engine_.options_.cancelled && engine_.options_.cancelled())) {
            stop_at(next, next_number);
            break;
        }
        if (!link_admitted(site, next)) {
            run.refuse(next, "out_of_scope", "the thread's next page is outside the site");
            break;
        }
        auto got = engine_.get(run, site, next, {});
        if (!got.ok) {
            stop_at(next, next_number);
            break;
        }
        const auto& response = got.response;
        if (response.status == 404 || response.status == 410) break;  // past the last page
        if (response.status != 200 || response.truncated) {
            run.refuse(next, "thread_page_unavailable", "HTTP " + std::to_string(response.status));
            stop_at(next, next_number);
            break;
        }
        text = page_html(run, site, response, nullptr, nullptr);
        auto more = forum.read(text, url, site.extraction.timezone, false, &site.media);
        const auto digest = sha256_hex(response.body);
        if (!engine_.options_.page_namespace.empty() && engine_.options_.stage_items)
            out.originals.try_emplace(digest,
                                      RawBody{digest, response.content_type(), response.body, run.spec.record_source});
        const bool fresh_page = unseen(more.posts);
        int added = 0;
        for (auto& p : more.posts) {
            if (!have.insert(p.key).second) continue;
            out.sources.emplace(p.key, std::pair{response.final_url, digest});
            c.posts.push_back(std::move(p));
            ++added;
        }
        c.closed |= more.closed;
        run.count(site, "thread_pages");
        ++out.count;
        // The site answers a page past the end with one already read, in place or by a redirect.
        if (!added || (response.final_url != next && visited.contains(response.final_url))) break;
        current = response.final_url;
        number = next_number;
        out.progress.set("last", next);
        out.progress.set("last_number", number);
        next = forum.next_page(text, url, current, number);
        next_number = number + 1;
        if (newest_first && !older && !stored.empty() && !fresh_page) {
            older = resume("next", "next_number");
            if (!older) break;
        }
    }
    return out;
}

void SourceReaders::emit_conversation(Run& run, const Site& site, const ForumAdapter& forum, const std::string& key,
                                      const std::optional<SeenItem>& known, bool revisit, const std::string& url,
                                      const Response& response, const Got& got, const IndexLink* index,
                                      int withheld_through) {
    const Spec& spec = run.spec;
    const ConversationRecipe& recipe = *site.conversation;
    const bool retain_origin = spec.output().supports_restricted_origin() && recipe.retain_origin_evidence &&
                               engine_.options_.retain_origin_evidence;
    std::string charset;
    const bool described = site.thread.has_value();
    json::Value rendered;
    std::string html = page_html(run, site, response, &charset, &rendered);
    Conversation c = forum.read(html, url, site.extraction.timezone, retain_origin, &site.media);
    std::string identity = known ? known->item_id : item_identity(spec, key);
    if (described && c.posts.empty() && !(known && known->version)) {
        // A thread nobody has answered, or settings that match nothing. Either way it is looked at
        // again on the site's own schedule, not on every run.
        const double at = engine_.pacer_.now();
        engine_.state_.transaction([&] {
            engine_.state_.save_item(spec.watch_id, key, identity, url, "", "", "no posts", 0, at, !known, revisit);
            engine_.state_.save_conversation(spec.watch_id, key, ConversationState{0, 0, at, c.closed});
        });
        run.count(site, "threads_without_posts");
        if (!site.thread->json)
            run.refuse(url, "thread_has_no_posts", "nothing on the page matched thread.post with an id and a body");
        return;
    }
    if (c.posts.empty() && response.url == forum.read_url(url)) throw ForumError("no posts read");
    const auto* dialect = board_dialect(recipe.dialect);
    if (c.layout != (dialect ? dialect->layout : ForumLayout::selectors))
        throw ForumError("page reader returned the wrong conversation format");
    const std::string author_scope =
        dialect && !dialect->author_scope.empty() ? std::string(dialect->author_scope) : url_host(c.canonical_url);
    const bool numbered = c.layout == ForumLayout::numbered_board;
    const bool article = c.layout == ForumLayout::bbs_article;
    const bool update_projection = numbered && known && engine_.state_.control_get("forum_projection", identity) != "1";
    double now = engine_.pacer_.now();
    auto conv_state = engine_.state_.conversation(spec.watch_id, key);
    // merge: stored posts, then what this read gave (a re-read post replaces its stored form)
    std::map<std::string, json::Value> by_key;
    std::map<std::string, SeenPost> stored;
    std::set<int> previous_numbers;
    std::map<std::string, json::Value> origin_by_post;
    for (const auto& sp : engine_.state_.posts_of(identity)) {
        try {
            json::Value v = json::parse(sp.payload);
            std::string k = split(v.str("post_id"), '#').back();
            if (const auto* origin = v.find(compat::boards::origin); retain_origin && origin)
                origin_by_post.emplace(v.str("post_id"), *origin);
            v.erase(compat::boards::origin);
            if (auto* links = v.find("links"); links && links->is_array()) {
                // A numbered tail can reuse posts written before authored URL validation.
                std::erase_if(links->as_array(), [](const auto& link) {
                    return !link.is_string() || !is_authored_http_url(link.as_string());
                });
                if (links->as_array().empty()) v.erase("links");
            }
            by_key[k] = v;
            stored[k] = sp;
            if (numbered && (recipe.post_items == "new" || update_projection)) previous_numbers.insert(sp.n);
        } catch (...) {
        }
    }
    ThreadPages pages;
    if (described) {
        std::set<std::string> stored_keys;
        for (const auto& [k, _] : stored)
            stored_keys.insert(k);
        pages = read_thread_pages(run, site, forum, key, stored_keys, url, html, response.final_url, c);
        // Numbers are the site's own, or the order in which each post was first read. They never change.
        std::map<std::string, int> numbers;
        int top = 0;
        for (const auto& [k, sp] : stored) {
            numbers[k] = sp.n;
            top = std::max(top, sp.n);
        }
        for (auto& p : c.posts) {
            if (p.key == "0")
                p.n = 0;
            else if (!site.thread->numbered) {
                const auto held = numbers.find(p.key);
                p.n = held == numbers.end() ? ++top : held->second;
            }
            numbers[p.key] = p.n;
        }
        for (auto& p : c.posts)
            for (const auto& id : p.reply_ids)
                if (const auto to = numbers.find(id); to != numbers.end()) {
                    if (to->second != p.n) p.replies_to.push_back(to->second);
                } else if (site.thread->numbered && id.size() < 8 && std::all_of(id.begin(), id.end(), ::isdigit))
                    p.replies_to.push_back(std::stoi(id));  // the answered post was deleted: the answer still names it
    }
    auto save_pages = [&] {
        if (!described) return;
        engine_.state_.control_set("thread_page:" + spec.watch_id, key, json::dump(pages.progress));
        if (pages.unfinished)
            engine_.state_.control_set("thread_more:" + spec.watch_id, key, url);
        else
            engine_.state_.control_erase("thread_more:" + spec.watch_id, key);
    };
    std::map<std::string, std::string> read_digest;
    std::map<std::string, std::string> published_digests;
    std::map<std::string, json::Value> media_by_post;
    bool retry_media = false;
    for (const auto& p : c.posts) {
        auto post = p.to_json(c.layout, c.thread_key);
        if (retain_origin) origin_by_post.erase(post.str("post_id"));
        if (!p.origin_metadata.empty()) {
            const auto id = post.str("post_id");
            json::Value evidence = json::Value::object();
            evidence.set("post_id", id);
            evidence.set("account", p.author.user_id);
            evidence.set("published_at", p.posted_at);
            evidence.set("source_url", c.canonical_url);
            evidence.set("fetched_at", utc_iso(now));
            evidence.set("kind", p.n == 0 ? "article" : "push");
            json::Value lines = json::Value::array();
            for (const auto& line : p.origin_metadata)
                lines.push(line);
            evidence.set("metadata", std::move(lines));
            origin_by_post.emplace(id, std::move(evidence));
        }
        by_key[p.key] = std::move(post);
        const auto base_digest = media_content_digest(p.digest(), p.media);
        read_digest[p.key] = base_digest;
        if (recipe.post_items == "new" && !p.media.empty()) {
            const auto post_id = identity + (!article ? ".p" + p.key : (p.key == "0" ? ".p0" : "." + p.key));
            auto refs = json::Value::array();
            apply_abilities(
                site, ReadItem{engine_, run, site, post_id, base_digest, p.posted_at, p.media, {}, refs, nullptr});
            if (refs.size()) {
                for (const auto& ref : refs.as_array()) {
                    const auto outcome = ref.str("outcome");
                    retry_media |= outcome == "fetch_failed" || outcome == "store_failed" ||
                                   outcome == "host_refusing" || outcome == "http_429" ||
                                   starts_with(outcome, "http_5");
                }
                read_digest[p.key] = sha256_hex(base_digest + "\n" + canonical_bytes(refs));
                published_digests.emplace(p.key, base_digest);
                media_by_post.emplace(p.key, std::move(refs));
            } else if (auto prior = stored.find(p.key);
                       prior != stored.end() &&
                       engine_.state_.control_get("media_observation", post_id) == base_digest) {
                read_digest[p.key] = prior->second.content_sha256;
            }
        }
    }
    auto append_origin = [&](json::Value& evidence, const json::Value& post) {
        if (auto found = origin_by_post.find(post.str("post_id")); found != origin_by_post.end())
            evidence.push(found->second);
    };
    std::vector<json::Value> posts;
    for (auto& [k, v] : by_key)
        posts.push_back(v);
    std::stable_sort(posts.begin(), posts.end(),
                     [](const json::Value& a, const json::Value& b) { return a.integer("n") < b.integer("n"); });
    if (numbered) mark_anonymous_json(posts);
    if (posts.empty()) throw ForumError("no posts read");
    const bool has_opening = described ? posts.front().integer("n") <= 1 : !numbered || posts.front().integer("n") == 1;
    const int max_n = static_cast<int>(posts.back().integer("n"));
    const bool contiguous =
        described ? !pages.unfinished : !numbered || (has_opening && posts.size() == static_cast<size_t>(max_n));
    const bool closed = c.closed || (numbered && conv_state && conv_state->closed);
    const bool finish_revisits = closed && contiguous;
    auto first_reply = [](const json::Value& post) -> int {
        const auto* replies = post.find("replies_to");
        return replies && replies->size() ? static_cast<int>(replies->as_array().front().as_int()) : -1;
    };
    std::set<int> repair_posts;
    if (update_projection) {
        const bool repair_root = !previous_numbers.count(1);
        for (const auto& post : posts) {
            const int n = static_cast<int>(post.integer("n"));
            const int parent = first_reply(post);
            if (previous_numbers.count(n) &&
                (repair_root || (recipe.post_items == "new" && parent >= 1 && !previous_numbers.count(parent))))
                repair_posts.insert(n);
        }
    }
    auto save_projection = [&] {
        if (numbered && (!known || update_projection)) engine_.state_.control_set("forum_projection", identity, "1");
    };
    // the conversation digest: every post's digest in order, and the title
    std::string basis = c.title;
    for (const auto& p : posts) {
        std::string k = split(p.str("post_id"), '#').back();
        basis += "\n" + (read_digest.count(k) ? read_digest[k] : stored.count(k) ? stored[k].content_sha256 : "");
    }
    if (pages.unfinished) basis += "\nmore pages to read";
    std::string digest = sha256_hex(basis);
    auto save_media_revision = [&] {
        if (!site.media.capture || !engine_.options_.media_admissions || !numbered || response.url != url ||
            retry_media || (engine_.options_.cancelled && engine_.options_.cancelled()))
            return;
        auto revision = engine_.options_.media_admissions->thread_revision(spec.record_source, identity + ".p");
        if (!revision.empty()) engine_.state_.control_set("thread_media_revision", identity, revision);
    };
    if (known && known->content_sha256 == digest && repair_posts.empty()) {
        engine_.state_.save_item(spec.watch_id, key, known->item_id, url, "", "", digest, known->version, now, false,
                                 revisit);
        if (conv_state && closed != conv_state->closed) {
            conv_state->closed = closed;
            engine_.state_.save_conversation(spec.watch_id, key, *conv_state);
        }
        save_projection();
        save_media_revision();
        save_pages();
        if (finish_revisits)
            engine_.state_.finish_revisits(spec.watch_id, key, static_cast<int>(site.revisit_after_seconds.size()));
        std::lock_guard<std::mutex> g(run.mu);
        run.unchanged += 1;
        return;
    }
    int version = known ? known->version + 1 : 1;
    // bound the snapshot: the opener and the newest posts
    int omitted = 0;
    std::vector<json::Value> snapshot = posts;
    if (static_cast<int>(snapshot.size()) > recipe.max_posts) {
        omitted = static_cast<int>(snapshot.size()) - recipe.max_posts;
        std::vector<json::Value> kept{snapshot.front()};
        kept.insert(kept.end(), snapshot.end() - (recipe.max_posts - 1), snapshot.end());
        snapshot = kept;
    }
    const bool complete = omitted == 0 && contiguous;
    const auto [robots, robots_reason] = engine_.robots_record(site, got);
    std::string impersonation = engine_.transport_.impersonation(spec.impersonation_profile);
    std::string ua = !site.user_agent.empty()  ? site.user_agent
                     : impersonation == "none" ? browser_user_agent()
                                               : "impersonate:" + impersonation;
    std::string terms_id = got.gate.decision ? got.gate.decision->id : "";
    json::Value prov = provenance(spec, site, ua, robots, terms_id, now);
    json::Value community = json::Value::object();
    community.set("id", site.site_id);
    community.set("name", c.board);
    community.set("kind", "board");
    // conversation block
    json::Value conv = json::Value::object();
    conv.set("conversation_id", identity);
    conv.set("platform", described ? "forum" : recipe.dialect);
    conv.set("board", c.board);
    conv.set("thread_key", c.thread_key);
    conv.set("canonical_url", c.canonical_url);
    conv.set("title", c.title);
    conv.set("post_count", static_cast<long long>(posts.size()));
    conv.set("complete", complete);
    conv.set("closed", closed);
    if (omitted) conv.set("omitted", omitted);
    json::Value arr = json::Value::array();
    for (const auto& p : snapshot)
        arr.push(p);
    conv.set("posts", arr);
    std::set<std::string> ids;
    int named = 0;
    for (const auto& p : posts) {
        const json::Value* a = p.find("author");
        if (!a) continue;
        if (!a->str("daily_id").empty()) ids.insert(a->str("daily_id"));
        if (!a->str("user_id").empty()) ids.insert(a->str("user_id"));
        if (!(a->find("anonymous") && a->find("anonymous")->as_bool()) && !a->str("name").empty()) ++named;
    }
    json::Value participants = json::Value::object();
    participants.set("posts", static_cast<long long>(posts.size()));
    participants.set(!numbered ? "distinct_users" : "distinct_daily_ids", static_cast<long long>(ids.size()));
    participants.set("named", named);
    conv.set("participants", participants);
    json::Value growth = json::Value::object();
    int previous_count = conv_state ? conv_state->post_count : 0;
    if (known) growth.set("previous_version", known->version);
    growth.set("previous_post_count", static_cast<long long>(stored.size()));
    int new_from = 0;
    for (const auto& p : posts) {
        std::string k = split(p.str("post_id"), '#').back();
        if (!stored.count(k)) {
            new_from = static_cast<int>(p.integer("n"));
            break;
        }
    }
    if (new_from) growth.set("new_from", new_from);
    growth.set("first_seen_at", utc_iso(conv_state ? conv_state->first_seen : (known ? known->first_seen : now)));
    conv.set("growth", growth);
    if (!c.answers_title.empty()) {
        json::Value ans = json::Value::object();
        ans.set("title", c.answers_title);
        if (!c.quoted_author.empty()) ans.set("quoted_author", c.quoted_author);
        conv.set("answers", ans);
    }
    Conversation for_text = c;
    for_text.posts.clear();
    std::string text;
    for (const auto& p : snapshot) {
        if (!text.empty()) text += "\n\n";
        std::string head = (article ? "#" : ">>") + std::to_string(p.integer("n"));
        if (!p.str("push").empty()) head += " " + p.str("push");
        std::string who = display_author(p);
        if (!who.empty()) head += " " + who;
        if (!p.str("posted_at").empty()) head += " " + p.str("posted_at");
        text += head + "\n" + (p.find("deleted") ? std::string("[deleted]") : p.str("text"));
    }
    Extracted told;
    told.language = site.extraction.language.empty() ? "und" : site.extraction.language;
    told.language_source = site.extraction.language.empty() ? "undetermined" : "declared";
    if (site.extraction.detect_language || engine_.options_.detect_language) {
        std::string said;
        for (const auto& p : snapshot)
            if (!p.find("deleted")) said += p.str("text") + "\n";
        if (const auto why = engine_.tell_language(run, site, said, told); !why.empty())
            run.refuse(url, "worker_failed", why);
    }
    if (site.selection && !(known && known->version) &&
        !kept_by(*site.selection, bcp47(told.language), c.title + "\n" + text)) {
        // Its posts are not remembered, so a later word that matches brings the whole thread.
        engine_.state_.transaction([&] {
            engine_.state_.save_item(spec.watch_id, key, identity, url, "", "", digest, 0, now, true, revisit);
            engine_.state_.save_conversation(
                spec.watch_id, key, ConversationState{max_n, 0, conv_state ? conv_state->first_seen : now, closed});
        });
        run.count(site, "not_kept");
        return;
    }
    const json::Value& opener = posts.front();
    const std::string thread_root = numbered ? c.thread_key + "#1" : opener.str("post_id");
    json::Value item = json::Value::object();
    item.set("schema", item_schema());
    item.set("record_source", spec.record_source);
    item.set("item_id", identity);
    item.set("version", version);
    item.set("url", c.canonical_url);
    item.set("title", c.title);
    item.set("text", text);
    item.set("language", bcp47(told.language));
    const auto published_at = c.published_at.empty() && has_opening ? opener.str("posted_at") : c.published_at;
    item.set("published_at", published_at);
    json::Value thread = json::Value::object();
    if (has_opening) {
        json::Value oa = post_author(c.layout, *opener.find("author"), opener.str("posted_at"), author_scope);
        if (oa.size()) item.set("author", oa);
        thread.set("post_id", thread_root);
        thread.set("post_kind", "thread_start");
    }
    thread.set("root_id", thread_root);
    item.set("thread", thread);
    item.set("community", community);
    item.set("provenance", prov);
    const auto body_sha = sha256_hex(response.body);
    json::Value provider = http_record(response, charset, body_sha, index);
    auto thread_origin = json::Value::array();
    if (!origin_by_post.empty())
        for (const auto& post : snapshot)
            append_origin(thread_origin, post);
    if (thread_origin.size()) provider.set(compat::boards::origin, std::move(thread_origin));
    if (!rendered.is_null()) provider.set("render", rendered);
    if (told.language_check.is_object() && spec.output().links_from_text())
        provider.set("language_check", told.language_check);
    if (!pages.sources.empty()) provider.set("pages_read", static_cast<long long>(pages.count));
    item.set("provider_record", std::move(provider));
    json::Value w = json::Value::object();
    w.set("watch_id", spec.watch_id);
    w.set("spec_sha256", spec.digest);
    w.set("site_id", site.site_id);
    w.set("item_kind", site.item_kind);
    w.set("run_id", run.run_id);
    w.set("change", version > 1 ? "changed" : "new");
    w.set("final_url", response.final_url);
    w.set("http_status", response.status);
    w.set("content_type", response.content_type());
    w.set("content_sha256", digest);
    w.set("body_sha256", body_sha);
    w.set("extraction", "conversation");
    w.set("language_source", told.language_source);
    w.set("published_raw", c.published_raw);
    w.set("published_precision", published_at.empty() ? "none" : "second");
    w.set("egress", site.via_tor ? "tor" : run.egress);
    w.set("robots_reason", robots_reason);
    w.set("content_signal", got.robots ? got.robots->rules.content_signal() : "");
    w.set("impersonation", impersonation);
    if (has_opening) {
        if (const auto* authored = opener.find("links")) w.set("links", *authored);
    }
    item.set("watch", w);
    item.set("conversation", conv);
    json::Array out;
    std::vector<std::pair<std::string, SeenPost>> updates;
    // A reply also advances when a newly observed post supplies evidence for it.
    int post_items = 0;
    constexpr size_t max_answered_posts = 8;
    std::map<int, const json::Value*> by_n;
    for (const auto& p : posts)
        by_n[static_cast<int>(p.integer("n"))] = &p;
    auto gained_answer = [&](const json::Value& post) {
        const auto* replies = post.find("replies_to");
        if (!replies) return false;
        size_t answered = 0;
        for (const auto& ref : replies->as_array()) {
            const int n = static_cast<int>(ref.as_int());
            if (!by_n.count(n)) continue;
            if (answered++ >= max_answered_posts) break;
            if (!previous_numbers.count(n)) return true;
        }
        return false;
    };
    for (const auto& p : posts) {
        std::string k = split(p.str("post_id"), '#').back();
        int n = static_cast<int>(p.integer("n"));
        const bool is_opener = has_opening && n == opener.integer("n");
        std::string pd = read_digest.count(k) ? read_digest[k] : stored[k].content_sha256;
        auto seen = stored.count(k) ? std::optional<SeenPost>(stored[k]) : std::nullopt;
        int pversion = seen ? seen->version : 0;
        const bool emit =
            recipe.post_items == "new" && (!withheld_through || n > withheld_through) &&
            (!seen || seen->content_sha256 != pd || repair_posts.count(n) || (numbered && gained_answer(p)));
        std::string pid = identity + (!article ? ".p" + k : (k == "0" ? ".p0" : "." + k));
        if (emit) pversion += 1;
        std::string saved_payload;
        if (auto found = origin_by_post.find(p.str("post_id")); found != origin_by_post.end()) {
            auto saved_post = p;
            saved_post.set(compat::boards::origin, found->second);
            saved_payload = json::dump(saved_post);
        } else {
            saved_payload = json::dump(p);
        }
        updates.emplace_back(
            k, SeenPost{pid, pd, std::max(pversion, 1), static_cast<int>(p.integer("n")), std::move(saved_payload)});
        if (!emit) continue;
        json::Value pi = json::Value::object();
        pi.set("schema", item_schema());
        pi.set("record_source", spec.record_source);
        pi.set("item_id", pid);
        pi.set("version", pversion);
        pi.set("url", p.has("url") ? p.str("url") : c.canonical_url + (numbered ? std::to_string(n) : ""));
        pi.set("title", c.title);
        pi.set("text", p.find("deleted") ? std::string("[deleted]") : p.str("text"));
        pi.set("language", item.str("language"));
        pi.set("published_at", p.str("posted_at"));
        json::Value pa = post_author(c.layout, *p.find("author"), p.str("posted_at"), author_scope);
        if (pa.size()) pi.set("author", pa);
        json::Value t = json::Value::object();
        t.set("post_id", p.str("post_id"));
        t.set("root_id", thread_root);
        const json::Value* rt = p.find("replies_to");
        const int parent = first_reply(p);
        if (!is_opener && parent >= 0) {
            if (numbered)
                t.set("parent_id", c.thread_key + "#" + std::to_string(parent));
            else if (auto found = by_n.find(parent); found != by_n.end())
                t.set("parent_id", found->second->str("post_id"));
        }
        if (p.has("quoted_id")) t.set("quoted_id", p.str("quoted_id"));
        const char* kind = "reply";
        if (is_opener)
            kind = "thread_start";
        else if (article || (described && has_opening && opener.integer("n") == 0 && parent < 0))
            kind = "comment";
        else if (parent < 0 && p.has("quoted_id"))
            kind = "quote";
        t.set("post_kind", kind);
        pi.set("thread", t);
        pi.set("community", community);
        pi.set("provenance", prov);
        json::Value prec = json::Value::object();
        prec.set("conversation_item", identity);
        prec.set("post", p);
        if (numbered && p.has("quoted_url")) {
            const auto quoted_thread = forum.thread_url(p.str("quoted_url"));
            if (site.allows(url_host(quoted_thread)))
                prec.set("quoted_thread_item_id", item_identity(spec, page_item_key(spec, site, quoted_thread)));
        }
        auto post_origin = json::Value::array();
        append_origin(post_origin, p);
        json::Value ctx = json::Value::object();
        ctx.set("conversation_id", identity);
        ctx.set("conversation_version", version);
        ctx.set("n", n);
        json::Value replies = json::Value::array();
        json::Value answered = json::Value::array();
        if (rt)
            for (const auto& x : rt->as_array()) {
                replies.push(x);
                int xn = static_cast<int>(x.as_int());
                if (by_n.count(xn) && answered.size() < max_answered_posts) {
                    json::Value a = json::Value::object();
                    a.set("n", xn);
                    if (retain_origin) a.set("post_id", by_n[xn]->str("post_id"));
                    a.set("author", display_author(*by_n[xn]));
                    a.set("text", py_prefix(by_n[xn]->str("text"), 2000));
                    answered.push(a);
                }
            }
        ctx.set("replies_to", replies);
        ctx.set("answered", answered);
        if (has_opening) {
            json::Value opening = json::Value::object();
            opening.set("n", opener.integer("n"));
            if (retain_origin) {
                opening.set("post_id", opener.str("post_id"));
                opening.set("author", display_author(opener));
            }
            opening.set("title", c.title);
            opening.set("text", py_prefix(opener.str("text"), 2000));
            ctx.set("opening", opening);
        }
        pi.set("context", ctx);
        if (const auto* counts = p.find("counts")) {
            json::Value engagement = json::Value::object();
            for (const char* name : {"likes", "shares", "replies", "quotes", "views"})
                if (const auto* value = counts->find(name)) engagement.set(name, *value);
            if (engagement.size()) {
                engagement.set("captured_at", utc_iso(now));
                pi.set("engagement", std::move(engagement));
            }
        }
        if (p.str("post_id") != opener.str("post_id")) append_origin(post_origin, opener);
        if (post_origin.size()) {
            prec.set(compat::boards::origin, std::move(post_origin));
            auto body = json::Value::object();
            body.set("sha256", body_sha);
            body.set("bytes", static_cast<long long>(response.body.size()));
            prec.set("raw", std::move(body));
        }
        pi.set("provider_record", std::move(prec));
        json::Value pw = w;
        pw.set("item_kind", "forum_post");
        if (const auto source = pages.sources.find(k); source != pages.sources.end()) {
            pw.set("final_url", source->second.first);
            pw.set("body_sha256", source->second.second);
        }
        pw.set("change", seen ? "changed" : "new");
        pw.set("watch_item_id", identity);
        const auto base_digest = published_digests.find(k);
        pw.set("content_sha256", base_digest == published_digests.end() ? pd : base_digest->second);
        pw.erase("links");
        if (const auto* authored = p.find("links")) pw.set("links", *authored);
        if (!engine_.options_.page_namespace.empty() && described) {
            auto original = json::Value::object();
            original.set("sha256", pw.str("body_sha256"));
            auto found = pages.originals.find(pw.str("body_sha256"));
            const auto& bytes = found == pages.originals.end() ? response.body : found->second.body;
            original.set("bytes", static_cast<long long>(bytes.size()));
            pi.find("provider_record")->set("raw", std::move(original));
        }
        pi.set("watch", pw);
        if (auto media = media_by_post.find(k); media != media_by_post.end())
            pi.set("media_refs", std::move(media->second));
        out.push_back(std::move(pi));
        ++post_items;
    }
    ConversationState cs;
    cs.post_count = max_n;
    cs.last_version = version;
    cs.first_seen = conv_state ? conv_state->first_seen : now;
    cs.closed = closed;
    RawBody raw{body_sha, response.content_type(), response.body, spec.record_source};
    engine_.state_.transaction([&] {
        if (engine_.options_.stage_items) {
            if (pages.originals.empty())
                engine_.options_.stage_items(item, out, raw);
            else {
                engine_.options_.stage_items(item, {}, raw);
                for (const auto& post : out) {
                    const auto found = pages.originals.find(post.find("watch")->str("body_sha256"));
                    engine_.options_.stage_items(post, {}, found == pages.originals.end() ? raw : found->second);
                }
            }
        }
        for (const auto& [post_key, post] : updates) {
            if (auto captured = published_digests.find(post_key); captured != published_digests.end())
                engine_.state_.control_set("media_observation", post.item_id, captured->second);
            engine_.state_.save_post(identity, post_key, post, now);
        }
        engine_.state_.save_item(spec.watch_id, key, identity, url, "", "", digest, version, now, true, revisit);
        engine_.state_.save_conversation(spec.watch_id, key, cs);
        save_projection();
        save_media_revision();
        save_pages();
        if (finish_revisits)
            engine_.state_.finish_revisits(spec.watch_id, key, static_cast<int>(site.revisit_after_seconds.size()));
    });
    (void)previous_count;
    std::lock_guard<std::mutex> g(run.mu);
    run.items.push_back(std::move(item));
    for (auto& o : out)
        run.items.push_back(std::move(o));
    if (!engine_.options_.stage_items) run.raw.push_back(std::move(raw));
    run.sites[site.site_id][version == 1 ? "new" : "changed"] += 1;
    run.sites[site.site_id]["post_items"] += post_items;
    run.conversations["conversations"] += 1;
    run.conversations["posts_read"] += static_cast<int>(c.posts.size());
    run.conversations["post_items"] += post_items;
}

}  // namespace ghn
