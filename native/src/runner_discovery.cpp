#include "compat/messages.hpp"
#include "runner.hpp"

#include <algorithm>
#include <charconv>
#include <iterator>
#include <set>
#include <span>

#include "discovery_frontier.hpp"
#include "discovery_links.hpp"
#include "forum.hpp"
#include "forum_growth.hpp"
#include "item_evidence.hpp"
#include "registry.hpp"
#include "source_readers.hpp"
#include "index.hpp"
#include "item.hpp"
#include "listing.hpp"
#include "page_collector.hpp"
#include "page_revisits.hpp"
#include "publisher.hpp"
#include "publisher_state.hpp"
#include "reader.hpp"
#include "run_context.hpp"
#include "rx.hpp"
#include "sitemap.hpp"

namespace ghn {
namespace {
std::optional<long long> page_number(const std::string& url) {
    static const Regex re("(\\d+)(?:\\.[A-Za-z]+)?/?$");
    auto m = re.search(url_split(url).path);
    if (!m) return std::nullopt;
    try {
        return std::stoll(m->group(1));
    } catch (...) {
        return std::nullopt;
    }
}

struct PageNumber {
    std::optional<long long> value;
    bool valid = true;
};

PageNumber query_page_number(const std::string& url, const std::string& parameter) {
    PageNumber number;
    for (const auto& field : split(url_split(url).query, '&')) {
        const auto separator = field.find('=');
        if (field.substr(0, separator) != parameter) continue;
        if (number.value || separator == std::string::npos) return {{}, false};
        const auto digits = std::string_view(field).substr(separator + 1);
        if (digits.empty() || digits.find_first_not_of("0123456789") != digits.npos) return {{}, false};
        long long parsed = 0;
        if (std::from_chars(digits.data(), digits.data() + digits.size(), parsed).ec != std::errc{}) return {{}, false};
        number.value = parsed;
    }
    return number;
}
}  // namespace

std::string next_page(const std::string& current, const std::vector<std::string>& links, const std::string& order,
                      const std::string& query_parameter) {
    const auto position = [&](const std::string& url) {
        return query_parameter.empty() ? PageNumber{page_number(url)} : query_page_number(url, query_parameter);
    };
    const auto current_page = position(current);
    if (!current_page.valid) return "";
    const auto here = current_page.value;
    std::vector<std::pair<long long, std::string>> numbered;
    for (const auto& l : links)
        if (auto n = position(l).value) numbered.emplace_back(*n, l);
    if (order == "ascending") {
        long long start = here ? *here : 0;
        std::optional<std::pair<long long, std::string>> best;
        for (const auto& p : numbered)
            if (p.first > start && (!best || p < *best)) best = p;
        return best ? best->second : "";
    }
    std::optional<std::pair<long long, std::string>> best;
    for (const auto& p : numbered)
        if ((!here || p.first < *here) && (!best || p > *best)) best = p;
    return best ? best->second : "";
}

std::vector<std::tuple<std::string, std::string, std::string>>
Runner::candidates(Run& run, const Site& site, std::vector<std::function<void()>>& checkpoints, bool& complete,
                   int page_limit, bool durable_discovery, std::optional<bool> index_first, const ForumAdapter* forum) {
    const Spec& spec = run.spec;
    const PageCollector collector(spec, site, *pages_);
    const PageNavigation navigation(site);
    const bool bind_discovery_validators = spec.publisher_articles || site.public_archive();
    std::vector<std::tuple<std::string, std::string, std::string>> found;
    std::map<std::string, size_t> found_urls;
    using Q = DiscoveryPage;
    std::vector<Q> queue;
    for (const auto& seed : site.seeds)
        if (const auto* reader = reader_for(site, seed);
            reader && reader->route == Route::listing &&
            !(spec.publisher_articles && spec.publisher_limits && seed.kind == "item"))
            queue.push_back({&seed, spec.publisher_articles ? publisher_url(seed.url) : seed.url, false});
    if (index_first)
        std::stable_partition(queue.begin(), queue.end(),
                              [index_first](const Q& q) { return (q.seed->kind == "index") == *index_first; });
    const auto seed_count = queue.size();
    std::optional<DiscoveryFrontier> frontier;
    if (site.discovery_depth) frontier.emplace(state_, spec, site, run.coverage, pacer_.now(), queue);
    const bool query_pagination = !site.paginate_query_parameter.empty();
    int pages = 0;
    std::set<std::string> visited;
    int backfill_left = site.backfill_pages_per_run;
    std::optional<std::string> cursor;
    if (backfill_left) cursor = state_.cursor(spec.watch_id, site.site_id);
    if (cursor && !cursor->empty()) {
        for (const auto& seed : site.seeds)
            if (seed.kind == "list" || seed.kind == "json") {
                queue.push_back({&seed, *cursor, true});
                break;
            }
    }
    const auto seed_scope = "publisher_seed_next:" + spec.watch_id;
    if (spec.publisher_articles && spec.publisher_limits) {
        // A query-paginated archive shares the publisher budget with its listing heads.
        const auto count = query_pagination ? queue.size() : seed_count;
        const auto end = queue.begin() + count;
        for (size_t i = 0; i < count; ++i)
            queue[i].next_seed = queue[(i + 1) % count].url;
        if (auto next = state_.control_get(seed_scope, site.site_id)) {
            auto first = std::find_if(queue.begin(), end, [&](const Q& q) { return q.url == *next; });
            std::rotate(queue.begin(), first, end);
        }
    }
    for (const auto& seed : site.seeds) {
        if (seed.kind != "search") continue;
        for (auto& [url, title, date] : search_leads(run, site, seed)) {
            if (!found_urls.emplace(url, found.size()).second) continue;
            found.emplace_back(std::move(url), std::move(title), std::move(date));
            if (durable_discovery)
                state_.queue_watch_leads(spec.watch_id, site.site_id, {&found.back(), 1}, pacer_.now());
        }
    }
    const auto section_scope = "explore_read:" + spec.watch_id;
    std::vector<std::string> waiting;  // seeds this run had no room for
    std::set<std::string> paged;       // further pages of a list, which may wait
    while (!queue.empty() && !(options_.cancelled && options_.cancelled())) {
        if (frontier && (pages >= page_limit || state_.watch_frontier_full(spec.watch_id, site.site_id))) break;
        Q q = std::move(queue.front());
        queue.erase(queue.begin());
        if (visited.count(q.url)) continue;
        const Seed& seed = *q.seed;
        run.coverage.mark(q.url, "reader_" + seed.kind);
        if (durable_discovery && seed.kind != "index" && state_.watch_frontier_full(spec.watch_id, site.site_id)) {
            run.coverage.refuse(q.url, "frontier_deferred");
            run.count(site, "watch_frontier_full");
            continue;
        }
        if (q.backfill) {
            if (backfill_left <= 0) continue;
            --backfill_left;
        } else {
            if (pages >= page_limit) {
                if (!q.depth && !paged.count(q.url)) waiting.push_back(q.url);
                continue;
            }
            ++pages;
        }
        visited.insert(q.url);
        if (frontier) frontier->served(q);
        if (seed.kind == "item") {
            auto url = spec.publisher_articles ? publisher_url(q.url) : q.url;
            if (!url.empty() && found_urls.emplace(url, found.size()).second) {
                found.emplace_back(std::move(url), "", "");
                if (durable_discovery)
                    state_.queue_watch_leads(spec.watch_id, site.site_id, {&found.back(), 1}, pacer_.now());
            }
            continue;
        }
        if (seed.kind == "index") {
            discover_index(run, site, seed);
            continue;
        }
        if (!seed_kind_native(seed.kind)) {
            run.refuse(q.url, "seed_kind_not_native", seed.kind + " seeds run on the Python core until ported");
            continue;
        }
        std::string page_key = options_.page_namespace.empty() ? q.url : options_.page_namespace + " " + q.url;
        if (durable_discovery) {
            page_key = "watch discovery " + spec.watch_id + " " + site.site_id + " " + q.url;
        } else if (bind_discovery_validators || !site.document_config_sha256.empty()) {
            const auto prefix = spec.publisher_articles ? "publisher:"
                                : site.public_archive() ? compat::messages::page_keys
                                                        : "document:";
            const auto kind = bind_discovery_validators ? " discovery " : " ";
            page_key = prefix + spec.watch_id + ":" + site.site_id + kind + q.url;
        }
        auto held = state_.page(page_key);
        Headers headers;
        const bool render_html = site.render_html && seed.kind == "list";
        // A page that leads to sections is always read in full: they may have changed though it has not.
        const bool leads_on =
            !site.explore.empty() && (seed.kind == "list" || seed.kind == "json") && q.depth < site.explore_depth;
        if (q.depth && !frontier)
            state_.control_set(section_scope, sha256_hex(site.site_id + "\n" + q.url), std::to_string(pacer_.now()));
        if (held && !(frontier && seed.kind == "list") && !q.backfill && !render_html && !leads_on &&
            (!bind_discovery_validators || held->response_url == q.url)) {
            if (!held->etag.empty()) headers.emplace_back("If-None-Match", held->etag);
            if (!held->last_modified.empty()) headers.emplace_back("If-Modified-Since", held->last_modified);
        }
        if (!reserve_publisher_request(run, site, true)) break;
        if (!q.next_seed.empty()) {
            if (query_pagination) {
                // Scheduling advances even after a refusal. The retained archive cursor advances only on success.
                state_.control_set(seed_scope, site.site_id, q.next_seed);
            } else {
                checkpoints.push_back([this, seed_scope, site_id = site.site_id, next = q.next_seed] {
                    state_.control_set(seed_scope, site_id, next);
                });
            }
        }
        Got got = get(run, site, q.url, headers);
        if (!got.ok) {
            if (q.backfill) complete = false;
            continue;
        }
        const Response& response = got.response;
        {
            std::lock_guard<std::mutex> g(run.mu);
            run.list_pages += 1;
        }
        run.count(site, "list_pages");
        if (response.status == 304) {
            if ((bind_discovery_validators || frontier) && (headers.empty() || !direct_response(response, q.url))) {
                if (q.backfill) complete = false;
                run.refuse(q.url, "list_unavailable", "HTTP 304 without a validator for the effective URL");
            } else {
                run.coverage.mark(q.url, "unchanged");
                run.count(site, "list_not_modified");
            }
            continue;
        }
        if (response.status != 200 || ((bind_discovery_validators || durable_discovery) && response.truncated)) {
            if (q.backfill) complete = false;
            run.refuse(q.url, "list_unavailable",
                       response.truncated ? "discovery document exceeded the response limit"
                                          : "HTTP " + std::to_string(response.status));
            continue;
        }
        std::string body_sha, original;
        bool unchanged;
        std::vector<std::tuple<std::string, std::string, std::string>> links;
        std::optional<Listing> listing;
        std::map<std::string, std::string> relations;
        try {
            auto rendered =
                render_html && renders(site, response) ? render_page(run, site, response).html : std::string{};
            if (site.dynamic && render_html)
                run.coverage.mark(q.url, rendered.empty() ? "route_static" : "route_chromium");
            body_sha = sha256_hex(rendered.empty() ? response.body : rendered);
            original = rendered.empty() ? body_sha : sha256_hex(response.body);
            unchanged = held && !site.dynamic && !(frontier && seed.kind == "list") && held->body_sha256 == body_sha &&
                        !q.backfill && !leads_on &&
                        (!bind_discovery_validators || held->response_url == response.final_url);
            if (!unchanged) {
                auto read = collector.discover(seed, response, rendered);
                if (frontier && seed.kind == "list") {
                    for (const auto& link : published_links(nullptr, response.final_url, response.header("link")))
                        read.relations.emplace_back(link.url, link.relation, "");
                    for (const auto& [url, rel, _] : read.relations) {
                        run.coverage.lead(url, q.url, original);
                        if (!site.allows(url_host(url)) || url_origin(url) != url_origin(response.final_url)) {
                            run.coverage.refuse(url, "out_of_scope");
                            continue;
                        }
                        if (rel == "feed" || rel == "sitemap") {
                            run.coverage.mark(url, "published_" + rel);
                            continue;
                        }
                        run.coverage.mark(url, "relation_" + rel);
                        if (rel == "canonical") continue;
                        if (relations.emplace(url, rel).second) read.links.emplace_back(url, "", "");
                    }
                }
                for (const auto& source : read.feeds) {
                    run.coverage.lead(source, q.url, original);
                    run.coverage.mark(source, "published_feed");
                }
                for (const auto& source : read.sitemaps) {
                    run.coverage.lead(source, q.url, original);
                    run.coverage.mark(source, "published_sitemap");
                }
                links = std::move(read.links);
                listing = std::move(read.listing);
                if (seed.keep_document) emit_listing(run, site, seed, q.url, got, *listing);
            }
        } catch (const BlockedPage&) {
            if (q.backfill) complete = false;
            continue;
        } catch (const std::exception& e) {
            if (q.backfill) complete = false;
            run.refuse(q.url, "list_unreadable", e.what());
            continue;
        }
        const bool use_validators = !bind_discovery_validators || direct_response(response, q.url);
        checkpoints.push_back([this, url = page_key, etag = use_validators ? response.header("etag") : "",
                               modified = use_validators ? response.header("last-modified") : "", body_sha,
                               response_url = bind_discovery_validators ? response.final_url : ""] {
            state_.save_page(url, etag, modified, body_sha, pacer_.now(), response_url);
        });
        if (unchanged) {
            run.coverage.mark(q.url, "unchanged");
            run.count(site, "list_unchanged");
            continue;
        }
        run.coverage.mark(q.url, "parsed");
        std::vector<std::string> page_next;
        if (listing && seed.kind == "json") note_api_relations(run, site, q.url, *listing);
        std::vector<std::pair<double, std::string>> sections;
        const auto page_start = found.size();
        for (const auto& [link, text, date_text] : links) {
            const auto [target, section, article, next] =
                navigation.classify(seed, response.final_url, link, text, spec.publisher_articles, durable_discovery);
            if (frontier && navigation.stopped(link)) {
                run.coverage.refuse(link, "navigation_excluded");
                continue;
            }
            if (target.empty()) {
                run.coverage.refuse(link, "out_of_scope");
                continue;
            }
            run.coverage.lead(target, q.url, site.dynamic && render_html ? body_sha : original);
            if (frontier) {
                if (!navigation_query(target)) {
                    run.coverage.refuse(target, "unsafe_query");
                    continue;
                }
                const auto relation = relations.find(target);
                const bool published_next =
                    relation != relations.end() &&
                    (relation->second == "next" || relation->second == "section" || relation->second == "archives");
                if (seed.kind == "list" && (published_next || next || section || archive_path(target))) {
                    if (q.ancestry.find(original) != std::string::npos)
                        run.coverage.refuse(target, "repeated_content");
                    else
                        frontier->follow(q, target, original, queue);
                    continue;
                }
            }
            if (!article && !next && !(section && leads_on)) run.coverage.refuse(target, "navigation_excluded");
            if (leads_on && section && !visited.count(target)) {
                const auto read = state_.control_get(section_scope, sha256_hex(site.site_id + "\n" + target));
                sections.emplace_back(read ? std::stod(*read) : 0.0, target);
            }
            if (article) {
                auto [position, inserted] = found_urls.emplace(target, found.size());
                auto date = date_text;
                if (durable_discovery && !date.empty() && !parse_date(date, site.extraction.timezone)) date.clear();
                if (inserted) {
                    found.emplace_back(target, text, std::move(date));
                } else {
                    run.coverage.mark(target, "duplicate");
                    auto& lead = found[position->second];
                    auto& [prior_url, prior_title, prior_date] = lead;
                    if (spec.publisher_articles && prior_title.empty()) prior_title = text;
                    if (prior_date.empty() && !date.empty()) {
                        prior_date = std::move(date);
                        if (durable_discovery && position->second < page_start)
                            state_.queue_watch_leads(spec.watch_id, site.site_id, {&lead, 1}, pacer_.now());
                    }
                }
            } else if (next) {
                page_next.push_back(target);
            }
        }
        // Sections not read for longest go first, so a page limit still reaches all of them over time.
        std::stable_sort(sections.begin(), sections.end(),
                         [](const auto& a, const auto& b) { return a.first < b.first; });
        for (const auto& [_, target] : sections)
            queue.push_back({q.seed, target, false, {}, q.depth + 1});
        if (site.max_links_per_page && keep_first_new(run, site, found, found_urls, page_start, forum)) {
            // The rest are still on this page: forget that it was read, so the next run takes them.
            checkpoints.push_back([this, url = page_key] { state_.save_page(url, "", "", "", pacer_.now()); });
        }
        const auto new_leads = std::span(found).subspan(page_start);
        size_t unseen = new_leads.size();
        if (!new_leads.empty()) {
            std::vector<std::string> keys;
            keys.reserve(new_leads.size());
            for (const auto& [url, _, date] : new_leads)
                keys.push_back(page_item_key(spec, site, forum ? forum->thread_url(url) : url));
            const auto known = state_.known_keys(spec.watch_id, keys);
            unseen -= known.size();
            if (durable_discovery && forum) {
                // Retain the reviewed listing URL for rollback. Known threads already have a revisit checkpoint.
                std::vector<State::PublisherLead> pending;
                for (size_t i = 0; i < new_leads.size(); ++i)
                    if (!known.count(keys[i])) pending.push_back(new_leads[i]);
                state_.queue_watch_leads(spec.watch_id, site.site_id, pending, pacer_.now());
                if (site.conversation->follow_growth_seconds)
                    state_.transaction([&] {
                        for (size_t i = 0; i < new_leads.size(); ++i)
                            if (known.count(keys[i])) forum_growth::note(state_, spec, *forum, keys[i], new_leads[i]);
                    });
            } else if (durable_discovery) {
                queue_discoveries(state_, spec, site, new_leads, pacer_.now(), q.url,
                                  site.dynamic && render_html ? body_sha : original, seed.kind);
            }
        }
        const auto& page_url = query_pagination ? response.final_url : q.url;
        std::string following = next_page(page_url, page_next, site.paginate_order, site.paginate_query_parameter);
        if (listing && seed.kind == "json")
            for (const auto& entry : listing->entries)
                if (entry.relation == "pagination" && following.empty() && link_admitted(site, entry.url))
                    following = entry.url;
        if (visited.count(following)) following.clear();
        if (q.backfill) {
            checkpoints.push_back(
                [this, &spec, &site, following] { state_.set_cursor(spec.watch_id, site.site_id, following); });
            if (!following.empty()) queue.push_back({q.seed, following, true});
        } else if (!new_leads.empty() && unseen == new_leads.size() && !following.empty()) {
            queue.push_back({q.seed, following, false});  // every link here is new: catch up
            paged.insert(following);
            if (site.backfill_pages_per_run && !cursor) {
                checkpoints.push_back(
                    [this, &spec, &site, following] { state_.set_cursor(spec.watch_id, site.site_id, following); });
                cursor = following;
            }
        }
    }
    if (frontier) checkpoints.push_back(frontier->checkpoint(queue));
    for (const auto& url : waiting)
        run.coverage.refuse(url, "page_limit");
    if (!waiting.empty() && !spec.publisher_limits)
        run.refuse(waiting.front(), "seeds_skipped",
                   std::to_string(waiting.size()) + " of " + std::to_string(seed_count) +
                       " seeds were not read; raise max_pages_per_run");
    return found;
}

// Keeps the first max_links_per_page addresses of a page that are not known yet. True when some were left.
bool Runner::keep_first_new(Run& run, const Site& site, std::vector<State::PublisherLead>& found,
                            std::map<std::string, size_t>& places, size_t from, const ForumAdapter* forum) {
    std::vector<std::string> keys;
    for (size_t i = from; i < found.size(); ++i) {
        const auto& url = std::get<0>(found[i]);
        keys.push_back(page_item_key(run.spec, site, forum ? forum->thread_url(url) : url));
    }
    const auto known = state_.known_keys(run.spec.watch_id, keys);
    std::vector<State::PublisherLead> kept;
    int room = site.max_links_per_page, left = 0;
    for (size_t i = from; i < found.size(); ++i) {
        const auto& url = std::get<0>(found[i]);
        places.erase(url);
        if (!known.count(keys[i - from]) && room-- <= 0) {
            run.coverage.refuse(url, "link_limit");
            ++left;
            continue;
        }
        places.emplace(url, from + kept.size());
        kept.push_back(std::move(found[i]));
    }
    found.resize(from);
    found.insert(found.end(), std::make_move_iterator(kept.begin()), std::make_move_iterator(kept.end()));
    if (left) run.count(site, "links_left_for_later", left);
    return left > 0;
}

// Which page cites which, as the API says it: kept for the day the page itself is read.
void Runner::note_api_relations(Run& run, const Site& site, const std::string& page, const Listing& listing) {
    const auto scope = "api_relations:" + run.spec.watch_id;
    std::map<std::string, int> counted;
    state_.transaction([&] {
        for (const auto& entry : listing.entries) {
            if (entry.relation == "pagination" || entry.url.empty()) continue;
            ++counted[entry.relation];
            const auto key = page_item_key(run.spec, site, entry.url);
            auto held = json::parse(state_.control_get(scope, key).value_or("[]"));
            auto relation = json::Value::object();
            relation.set("relation", entry.relation);
            relation.set("page", page);
            relation.set("locator", entry.locator);
            const auto same = std::any_of(held.as_array().begin(), held.as_array().end(), [&](const auto& one) {
                return one.str("relation") == entry.relation && one.str("page") == page;
            });
            if (same || held.as_array().size() >= 50) continue;
            held.push(std::move(relation));
            state_.control_set(scope, key, json::dump(held));
        }
    });
    for (const auto& [relation, count] : counted)
        run.count(site, "api_" + relation, count);
}

// The list itself as an item: its summaries stay even when a page behind it can't be read.
void Runner::emit_listing(Run& run, const Site& site, const Seed& seed, const std::string& url, const Got& got,
                          const Listing& listing) {
    const auto& response = got.response;
    if (response.truncated) throw std::runtime_error("the list exceeded the response limit");
    RawBody raw{sha256_hex(response.body), response.content_type(), response.body, run.spec.record_source};
    Extracted content;
    content.title = listing.title.empty() && !seed.title.empty() ? seed.title : listing.reading_title();
    content.body = listing.text();
    content.links = listing.links();
    if (content.links.size() > 1000) content.links.resize(1000);
    content.method = listing.format;
    content.language = !site.extraction.language.empty() ? site.extraction.language : listing.language;
    content.language_source = content.language.empty() ? "undetermined" : "declared";
    EventRecord event;
    event.item_kind = seed.kind == "json" ? "api_page" : "feed";
    event.provider = json::Value::object();
    event.provider.set("listing", listing.evidence());
    event.revision = sha256_hex(canonical_bytes(*event.provider.find("listing")));
    // Not the key a page has, so a revisit never reads the list as an article.
    const auto key = site.site_id + ":listing:" + url;
    if (emit_extracted(run, site, key, state_.item(run.spec.watch_id, key), false, url, "", got, std::move(content),
                       raw, "", &event) &&
        !options_.stage_items) {
        std::lock_guard<std::mutex> lock(run.mu);
        run.raw.push_back(std::move(raw));
    }
}

int Runner::discover_publisher_sitemaps(Run& run, const Site& site, const std::vector<std::string>& roots,
                                        int page_limit) {
    if (roots.empty() || !page_limit) return 0;
    const auto& spec = run.spec;
    const auto pass = state_.begin_publisher_sitemaps(spec.watch_id, site.site_id, roots);
    std::vector<Regex> include, exclude;
    for (const auto& pattern : site.follow)
        include.emplace_back(pattern);
    for (const auto& pattern : site.stop)
        exclude.emplace_back(pattern);
    auto matches = [](const std::vector<Regex>& rules, const std::string& url) {
        return std::any_of(rules.begin(), rules.end(), [&](const Regex& rule) { return rule.search(url).has_value(); });
    };
    auto admitted = [&](const std::string& url) {
        return !url.empty() && site.allows(public_http_host(url)) && !matches(exclude, url);
    };
    std::vector<std::string> terms;
    for (const auto& term : site.terms)
        terms.push_back(ascii_lower(term));
    auto wanted = [&](const std::string& url) {
        if (terms.empty()) return true;
        const auto haystack = ascii_lower(url);
        return std::any_of(terms.begin(), terms.end(),
                           [&](const auto& term) { return haystack.find(term) != std::string::npos; });
    };
    int attempted = 0;
    while (attempted < page_limit && !(options_.cancelled && options_.cancelled())) {
        auto work = state_.next_publisher_sitemap(spec.watch_id, site.site_id, pass);
        if (!work) break;
        auto retry = [&] { state_.retry_publisher_sitemap(spec.watch_id, site.site_id, work->url); };
        if (!admitted(work->url)) {
            ++attempted;
            run.refuse(work->url, "sitemap_out_of_scope", "sitemap leaves the site's discovery scope");
            retry();
            continue;
        }
        Headers headers;
        if (work->validator_binding ==
            http_validator_binding(work->url, work->etag, work->last_modified, work->children)) {
            if (!work->etag.empty()) headers.emplace_back("If-None-Match", work->etag);
            if (!work->last_modified.empty()) headers.emplace_back("If-Modified-Since", work->last_modified);
        }
        if (!reserve_publisher_request(run, site, true)) break;
        ++attempted;
        run.coverage.mark(work->url, "reader_sitemap");
        auto got = get(run, site, work->url, headers);
        if (!got.ok) {
            if (!(options_.cancelled && options_.cancelled())) retry();
            continue;
        }
        const auto& response = got.response;
        run.count(site, "sitemap_pages");
        if ((response.status != 200 && response.status != 304) || response.truncated) {
            run.refuse(work->url, "sitemap_unavailable",
                       response.truncated ? "sitemap exceeded the response limit"
                                          : "HTTP " + std::to_string(response.status));
            retry();
            continue;
        }
        try {
            Sitemap map;
            if (response.status == 304) {
                if (work->children.empty() || headers.empty() || !direct_response(response, work->url))
                    throw std::runtime_error("sitemap returned 304 without a validator for the effective URL");
                const auto cached = json::parse(work->children);
                for (const auto& child : cached.as_array())
                    map.children.push_back(child.as_string());
                run.count(site, "sitemap_not_modified");
            } else {
                constexpr long long max_xml = 8 * 1024 * 1024;
                map = pages_->sitemap(response.body, response.final_url, std::min(max_xml, spec.max_body_bytes),
                                      State::publisher_frontier_limit);
                const bool use_validators = direct_response(response, work->url);
                work->etag = use_validators ? response.header("etag") : "";
                work->last_modified = use_validators ? response.header("last-modified") : "";
            }
            json::Array cached;
            const auto digest = response.status == 200 ? sha256_hex(response.body) : "";
            std::vector<std::string> children;
            std::set<std::string> seen;
            for (const auto& link : map.children) {
                auto url = publisher_url(link);
                if (site.discovery_depth) {
                    run.coverage.lead(url, work->url, digest);
                    if (!admitted(url) || !navigation_query(url)) {
                        run.coverage.refuse(url, admitted(url) ? "unsafe_query" : "sitemap_out_of_scope");
                        continue;
                    }
                }
                if (admitted(url) && seen.insert(url).second) {
                    cached.emplace_back(url);
                    children.push_back(std::move(url));
                }
            }
            work->children = json::dump(cached);
            work->validator_binding =
                http_validator_binding(work->url, work->etag, work->last_modified, work->children);
            seen.clear();
            std::vector<State::PublisherLead> articles;
            run.coverage.mark(work->url, response.status == 304 ? "unchanged" : "parsed");
            for (const auto& [link, published] : map.articles) {
                auto url = spec.publisher_articles ? publisher_url(link) : url_defrag(link);
                run.coverage.lead(url, work->url, digest);
                if (site.discovery_depth && !navigation_query(url)) {
                    run.coverage.refuse(url, "unsafe_query");
                    continue;
                }
                if (!admitted(url) || py_len(url) > 1024 || !wanted(url) ||
                    (!include.empty() && !matches(include, url))) {
                    run.coverage.refuse(url, "navigation_excluded");
                    continue;
                }
                if (!seen.insert(url).second) {
                    run.coverage.mark(url, "duplicate");
                    continue;
                }
                articles.emplace_back(std::move(url), "", publisher_date(published) ? published : "");
            }
            if (!spec.publisher_articles) {
                // An ordinary watch keeps its leads in the queue its feeds and boards use.
                queue_discoveries(state_, spec, site, articles, pacer_.now(), work->url, digest, "sitemap");
                articles.clear();
            }
            state_.finish_publisher_sitemap(spec.watch_id, site.site_id, pass, *work, children, articles);
        } catch (const std::exception& error) {
            retry();
            run.refuse(work->url, "sitemap_unreadable", error.what());
        }
    }
    return attempted;
}

void Runner::discover_index(Run& run, const Site& site, const Seed& seed) {
    const auto& watch = run.spec.watch_id;
    const std::string page_key = "index pointer " + watch + " " + site.site_id + " " + seed.url;
    Headers headers;
    if (auto cached = state_.page(page_key)) {
        if (!cached->etag.empty()) headers.emplace_back("If-None-Match", cached->etag);
        if (!cached->last_modified.empty()) headers.emplace_back("If-Modified-Since", cached->last_modified);
    }
    const auto pointer = get(run, site, seed.url, headers);
    if (pointer.ok) {
        {
            std::lock_guard<std::mutex> g(run.mu);
            ++run.list_pages;
        }
        run.count(site, "list_pages");
        const auto& response = pointer.response;
        if (response.status == 200 && !response.truncated) {
            const auto body_sha = sha256_hex(response.body);
            const auto held = state_.page(page_key);
            if (!held || held->body_sha256 != body_sha) {
                std::vector<IndexWindow> files;
                try {
                    files = index_files(decode_body(response.body, response.header("content-type"), nullptr,
                                                    site.extraction.default_encoding),
                                        seed);
                } catch (const std::exception& error) {
                    run.refuse(seed.url, "list_unreadable", error.what());
                    return;
                }
                std::erase_if(files, [&](const IndexWindow& file) {
                    const auto host = url_host(file.url);
                    return !site.allows(host) && host != url_host(seed.url);
                });
                state_.queue_index_files(watch, site.site_id, seed.url, files);
            } else {
                run.count(site, "list_unchanged");
            }
            state_.save_page(page_key, response.header("etag"), response.header("last-modified"), body_sha,
                             pacer_.now());
        } else if (response.status == 304) {
            run.count(site, "list_not_modified");
        } else {
            run.refuse(seed.url, "list_unavailable",
                       response.truncated ? "index pointer exceeded the byte limit"
                                          : "HTTP " + std::to_string(response.status));
        }
    }
}

void Runner::read_indexes(Run& run, const Site& site, const ForumAdapter* forum) {
    const auto& watch = run.spec.watch_id;
    const auto stopped = [&] { return options_.cancelled && options_.cancelled(); };
    if (stopped()) return;
    std::vector<std::pair<IndexFile, const Seed*>> files;
    for (const auto& seed : site.seeds) {
        if (seed.kind != "index") continue;
        for (auto& file : state_.pending_index_files(watch, site.site_id, seed.url, seed.index_files_per_run))
            files.emplace_back(std::move(file), &seed);
    }
    if (files.empty()) return;
    // All pointer feeds have now been polled. Give newly named archives precedence over
    // backfill windows, with file registration order breaking ties across pointer feeds.
    std::sort(files.begin(), files.end(), [](const auto& a, const auto& b) {
        const auto& x = a.first;
        const auto& y = b.first;
        return std::tuple{x.attempted_at, !x.named, x.id} < std::tuple{y.attempted_at, !y.named, y.id};
    });
    const auto compile = [](const std::vector<std::string>& patterns) {
        std::vector<Regex> result;
        for (const auto& pattern : patterns)
            result.emplace_back(pattern);
        return result;
    };
    const auto follow = compile(site.follow), stop = compile(site.stop);
    const auto matches = [](const auto& patterns, const std::string& url) {
        return std::any_of(patterns.begin(), patterns.end(),
                           [&](const auto& pattern) { return pattern.search(url).has_value(); });
    };
    std::vector<std::string> terms;
    terms.reserve(site.terms.size());
    for (const auto& term : site.terms)
        terms.push_back(ascii_lower(term));
    const auto admitted = [&](const std::string& url) {
        if (!site.allows(url_host(url)) || matches(stop, url) || !matches(follow, url)) return false;
        if (terms.empty()) return true;
        const auto lower = ascii_lower(url);
        return std::any_of(terms.begin(), terms.end(),
                           [&](const auto& term) { return lower.find(term) != std::string::npos; });
    };
    for (const auto& [pending, source] : files) {
        const auto& file = pending.url;
        const auto& seed = *source;
        if (stopped()) break;
        if (state_.index_backlog_full(watch, site.site_id, site.max_items_per_run)) break;
        const double now = pacer_.now();
        state_.attempt_index_file(watch, site.site_id, file, now);
        // The index already named this archive. A same-resource HTTPS upgrade is
        // still that archive when the article exclusions would stop a ZIP link.
        auto got = get(run, site, file, {}, false, nullptr, 0, nullptr, {}, true);
        if (stopped()) break;
        if (!got.ok) continue;
        const auto& response = got.response;
        if (response.status == 404 || response.status == 410) {
            if (!state_.finish_index_file(watch, site.site_id, seed.url, file, "", {}, now, stopped)) break;
            run.count(site, "index_files_absent");
            continue;
        }
        if (response.status != 200 || response.truncated) {
            run.refuse(file, "index_unavailable",
                       response.truncated ? "index file exceeded the byte limit"
                                          : "HTTP " + std::to_string(response.status));
            continue;
        }
        std::optional<std::vector<std::string>> decoded;
        try {
            // ZIP expansion is bounded independently of the compressed response.
            const auto compressed_limit = static_cast<size_t>(std::min<long long>(run.spec.max_body_bytes, 64LL << 20));
            decoded = index_links(response.body, seed, compressed_limit * 8, admitted, stopped);
        } catch (const std::exception& error) {
            run.refuse(file, "index_unreadable", error.what());
            continue;
        }
        if (!decoded) break;
        auto& urls = *decoded;
        const auto source_key = [&](const std::string& url) {
            return item_key(site, forum ? forum->thread_url(url) : url);
        };
        // Release the state lock between lookups so the control socket can accept cancellation.
        constexpr size_t lookup_batch = 512;
        std::vector<std::string> keys;
        keys.reserve(lookup_batch);
        std::set<std::string> queued;
        auto selected = urls.begin();
        for (size_t offset = 0; offset < urls.size(); offset += lookup_batch) {
            if (stopped()) return;
            const auto count = std::min(lookup_batch, urls.size() - offset);
            keys.clear();
            for (size_t i = 0; i < count; ++i)
                keys.push_back(source_key(urls[offset + i]));
            const auto known = state_.known_keys(watch, keys);
            for (size_t i = 0; i < count; ++i) {
                if (known.count(keys[i]) || !queued.insert(std::move(keys[i])).second) continue;
                auto url = urls.begin() + offset + i;
                if (selected != url) *selected = std::move(*url);
                ++selected;
            }
        }
        urls.erase(selected, urls.end());
        if (stopped()) break;
        if (!state_.finish_index_file(watch, site.site_id, seed.url, file, sha256_hex(response.body), urls, now,
                                      stopped))
            break;
        run.count(site, "index_files_read");
    }
}

void Runner::discover_publisher_site(Run& run, const Site& site) {
    const Spec& spec = run.spec;
    std::vector<std::function<void()>> checkpoints;
    bool complete = true;
    int page_limit = site.max_pages_per_run;
    if (run.discovery.limit) {
        std::lock_guard<std::mutex> guard(run.discovery.mu);
        page_limit = std::min(page_limit, run.discovery.allowance.at(site.site_id));
    }
    std::vector<std::string> roots;
    for (const auto& seed : site.seeds)
        if (seed.kind == "sitemap") roots.push_back(publisher_url(seed.url));
    std::string next_turn;
    const auto turn_scope = "publisher_discovery_turn:" + spec.watch_id;
    if (!roots.empty()) {
        const bool mixed = std::any_of(site.seeds.begin(), site.seeds.end(), [&](const Seed& seed) {
            return seed.kind == "list" || seed.kind == "feed" || (seed.kind == "item" && !spec.publisher_limits);
        });
        int map_limit = mixed ? page_limit / 2 : page_limit;
        if (mixed && page_limit == 1) {
            map_limit = state_.control_get(turn_scope, site.site_id) == "list" ? 0 : 1;
            next_turn = map_limit ? "list" : "sitemap";
        }
        page_limit -= discover_publisher_sitemaps(run, site, roots, map_limit);
    }
    auto cands = candidates(run, site, checkpoints, complete, page_limit);
    const bool saved = state_.queue_publisher_leads(spec.watch_id, site.site_id, cands);
    if (!saved)
        run.refuse(site.seeds.front().url, "publisher_frontier_full", "draining the saved article frontier");
    else if (complete && !(options_.cancelled && options_.cancelled()))
        state_.transaction([&] {
            for (const auto& checkpoint : checkpoints)
                checkpoint();
        });
    if (!next_turn.empty() && !(options_.cancelled && options_.cancelled()))
        state_.control_set(turn_scope, site.site_id, next_turn);
}

}  // namespace ghn
