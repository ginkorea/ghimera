#include "page_reader.hpp"

#include <algorithm>
#include "ability_context.hpp"
#include "comments.hpp"
#include "documents.hpp"
#include "item_evidence.hpp"
#include "page_collector.hpp"
#include "publisher.hpp"
#include "reader_policy.hpp"
#include "reading.hpp"
#include "registry.hpp"
#include "run_context.hpp"
#include "url.hpp"
#include "util.hpp"
#include "worker.hpp"

namespace ghn {

std::string publication_discovery_scope(const Spec& spec, const Site& site) {
    return (site.keeps_discovery_url() ? "publisher_discovery:" : "watch_discovery_date:") + spec.watch_id;
}

std::string article_validator_binding(const std::string& url, const SeenItem& item) {
    // A cached response cannot attest link evidence extracted under a previous policy.
    return http_validator_binding(url, item.etag, item.last_modified, "article-link-evidence/1:" + item.content_sha256);
}

// A selector that used to match and has stopped is how a redesigned site shows itself.
void Runner::note_selectors(Run& run, const Site& site, const std::string& url, const Extracted& read) {
    constexpr int alarm = 10;
    const auto scope = "selector_misses:" + run.spec.watch_id;
    const auto note = [&](const char* field, const std::vector<std::string>& configured) {
        if (configured.empty()) return;
        const auto key = site.site_id + ":" + field;
        const auto before = state_.control_get(scope, key);
        if (std::find(read.missed.begin(), read.missed.end(), field) == read.missed.end()) {
            if (before) state_.control_erase(scope, key);
            return;
        }
        const int misses = (before ? std::stoi(*before) : 0) + 1;
        state_.control_set(scope, key, std::to_string(misses));
        run.count(site, (std::string("selector_missed_") + field).c_str());
        if (misses % alarm == 0)
            run.refuse(url, "selector_stopped_matching",
                       std::string("extraction.") + field + " found nothing on the last " + std::to_string(misses) +
                           " pages; the site may have changed");
    };
    note("title", site.extraction.title);
    note("published", site.extraction.published);
    note("body", site.extraction.body);
    for (const auto& field : read.missed)
        run.coverage.mark(url, "missing_" + field);
    if (!site.extraction.body.empty()) {
        if (read.body.empty())
            run.coverage.mark(url, "empty_body");
        else if (site.discovery_depth || site.extraction.selector_miss_limit) {
            // Compare independent observations without retaining text or addresses.
            const auto where = "last_extraction:" + run.spec.watch_id;
            const auto prior = state_.control_get(where, site.site_id);
            const auto body = sha256_hex(site.extraction.revision + "\n" + read.body);
            const auto address = sha256_hex(url_defrag(url));
            if (prior && prior->starts_with(body) && prior->substr(body.size()) != address) {
                run.coverage.mark(url, "repeated_body");
                run.count(site, "repeated_body");
            }
            state_.control_set(where, site.site_id, body + address);
        }
    }
    const auto& x = site.extraction;
    if (!x.selector_miss_limit || (x.title.empty() && x.published.empty() && x.body.empty() && x.author.empty()))
        return;
    auto health = selector_health(state_, run.spec.watch_id, site);
    ++health.pages;
    health.misses = read.missed.empty() ? 0 : health.misses + 1;
    health.fields = read.missed;
    health.last_url = url;
    if (health.misses >= x.selector_miss_limit) {
        health.set_aside = true;
        run.refuse(url, "selectors_set_aside",
                   "extraction." + join(read.missed, " and extraction.") + " found nothing on " +
                       std::to_string(health.misses) + " pages in a row, so " + site.site_id +
                       " is read by the general reader until its selectors change or are reset");
    }
    save_selector_health(state_, run.spec.watch_id, site, health);
}

namespace {

void append_worker_links(Extracted& article, const json::Value& result) {
    const auto* listed = result.find("links");
    if (!listed || !listed->is_array()) return;
    std::vector<std::string> candidates;
    for (const auto& link : listed->as_array()) {
        if (link.is_string()) candidates.push_back(link.as_string());
        if (candidates.size() == 200) break;
    }
    append_http_links(article.links, candidates, 200);
}

std::string element_position(json::Value field) {
    field.erase("text");
    field.erase("parent_text");
    return json::dump(field);
}

FieldMemory field_memory(State& state, const Site& site, const Spec& spec) {
    const auto scope = "field_prints:" + spec.watch_id;
    auto load = [&state, &site, scope](const std::string& name) -> std::optional<json::Value> {
        const auto prior = state.control_get(scope, site.site_id + ":" + name);
        return prior ? std::optional(json::parse(*prior)) : std::nullopt;
    };
    auto save = [&state, &site, scope, load](const std::string& name, const json::Value& field) {
        // A page's words can change without moving the field.
        const auto prior = load(name);
        if (!prior || element_position(*prior) != element_position(field))
            state.control_set(scope, site.site_id + ":" + name, json::dump(field));
    };
    return {std::move(load), std::move(save)};
}

constexpr auto max_document_size = 32 * 1024 * 1024;

json::Value read_document(Visit::RunState& run, const RunnerOptions& options, const Site& site,
                          const Response& response, const RawBody& raw, bool docx, Extracted& extracted) {
    const bool own = options.documents && options.documents->digest() == site.document_config_sha256;
    Worker* worker = options.worker;
    if (!own && (!worker || !worker->supports("read_document")))
        throw std::runtime_error("offline document worker is unavailable");
    if (response.truncated || response.body.size() > max_document_size)
        throw std::runtime_error("document exceeds worker input limit");
    auto content_type = response.header("content-type");
    if (content_type.empty()) content_type = "application/octet-stream";
    json::Value result;
    if (own) {
        result = options.documents->read({response.final_url, content_type, response.body}, options.cancelled);
    } else {
        auto args = json::Value::object();
        args.set("body_b64", base64_encode(response.body));
        args.set("source_sha256", raw.sha256);
        args.set("url", response.url);
        args.set("final_url", response.final_url);
        args.set("status", response.status);
        args.set("content_type", content_type);
        args.set("config_digest", site.document_config_sha256);
        result = run.call_worker(*worker, "read_document", std::move(args), 0, options.cancelled);
    }
    const auto* evidence = result.find("document_parse");
    auto text = result.str("text");
    auto title = result.str("title");
    auto pipeline = evidence ? evidence->str("pipeline") : "";
    if (!evidence || !evidence->is_object() || py_strip(text).empty() || py_strip(title).empty() ||
        (evidence->str("schema") != "chimera.document-parse/1" &&
         evidence->str("schema") != "chimera.document-parse/2") ||
        evidence->str("source_sha256") != raw.sha256 || evidence->str("source_url") != response.final_url ||
        evidence->str("text_sha256") != sha256_hex(text) ||
        evidence->str("config_digest") != site.document_config_sha256 ||
        (docx ? pipeline != "docx" : pipeline != "native" && pipeline != "standard"))
        throw std::runtime_error("offline document evidence does not match the acquired response");
    extracted.body = std::move(text);
    extracted.title = std::move(title);
    extracted.language = site.extraction.language.empty() ? result.str("language") : site.extraction.language;
    extracted.language_source = !site.extraction.language.empty()    ? "declared"
                                : !bcp47(extracted.language).empty() ? "detected"
                                                                     : "undetermined";
    extracted.method = "document_worker";
    if (run.spec.output().links_from_text()) append_worker_links(extracted, result);
    return *evidence;
}

std::optional<json::Value> pdf(Visit::RunState& run, const RunnerOptions& options, const Response& response,
                               const std::string& operation) {
    if (options.worker && options.worker->supports(operation)) {
        auto args = json::Value::object();
        args.set("body_b64", base64_encode(response.body));
        return run.call_worker(*options.worker, operation, std::move(args), 0, options.cancelled);
    }
    if (options.documents && options.documents->reads_pdf())
        return options.documents->pdf_text(response.body, options.cancelled);
    return std::nullopt;
}

void read_article_pdf(Visit::RunState& run, const RunnerOptions& options, const Response& response, const Site& site,
                      const std::string& title, const std::string& published, Extracted& article, EventRecord& event) {
    if (response.truncated || response.body.size() > max_document_size)
        throw std::runtime_error("publisher PDF exceeds worker input limit");
    const auto read = pdf(run, options, response, "publisher_pdf");
    if (!read) throw std::runtime_error("publisher PDF requires --documents with PDFium or a publisher_pdf worker");
    const auto& result = *read;
    article.body = result.str("text");
    if (run.spec.output().links_from_text()) append_worker_links(article, result);
    article.title = result.str("title", title);
    article.language = result.str("language", site.extraction.language);
    article.language_source = article.language.empty() ? "undetermined" : "declared";
    article.published = publisher_date(published);
    article.method = "publisher_pdf";
    if (auto* detail = result.find("extraction")) event.provider.set("extraction", *detail);
}

void describe_edition(EventRecord& event, const Site& site, const std::string& url, const std::string& published) {
    event.item_id = publisher_url(url);
    if (event.item_id.empty()) throw std::runtime_error("publisher URL is invalid");
    event.community = json::Value::object();
    event.community.set("id", site.site_id);
    event.community.set("name", site.site_id);
    event.community.set("kind", "outlet");
    event.provider = json::Value::object();
    event.provider.set("discovery_url", event.item_id);

    event.provider.set("discovery_published_at", published);
}

void note_byline(EventRecord& event, const Extracted& article) {
    event.language = bcp47(article.language);
    if (!article.author.empty()) {
        event.author = json::Value::object();
        event.author.set("name", article.author);
    }
}
}  // namespace

void read_pdf_text(Visit::RunState& run, const RunnerOptions& options, const Site& site, const Response& response,
                   const std::string& url, Extracted& article) {
    try {
        auto result = pdf(run, options, response, "pdf_text");
        if (!result) return;
        if (auto text = result->str("text"); !text.empty()) {
            article.body = std::move(text);
            article.method = "pdf";
            if (!article.published)
                article.published = parse_date(py_prefix(article.body, 2000), site.extraction.timezone);
        }
        if (run.spec.output().links_from_text()) append_worker_links(article, *result);
    } catch (const std::exception& e) {
        run.refuse(url, "worker_failed", e.what());
    }
}

void Runner::emit_page(Run& run, const Site& site, const std::string& key, const std::optional<SeenItem>& known,
                       bool revisit, const std::string& url, const std::string& link_text, const Response& response,
                       const Got& got, const IndexLink* index, const GroundedPage* grounding,
                       const std::string& date_hint, bool publisher_link_refresh, int* publisher_comments_room) {
    std::string charset;
    decode_body(response.body.substr(0, 4096), response.header("content-type"), &charset,
                site.extraction.default_encoding);
    RawBody raw{sha256_hex(response.body), response.content_type(), response.body, run.spec.record_source};
    const bool docx =
        response.content_type() == "application/vnd.openxmlformats-officedocument.wordprocessingml.document";
    const bool document =
        !site.document_config_sha256.empty() && (docx || publisher_pdf(response.body, response.content_type()));
    if (!document && !publisher_pdf(response.body, response.content_type())) {
        if (const auto kind = binary_kind(response.body, response.header("content-type")); !kind.empty()) {
            const auto why = "the address holds " + kind + ", not a page" +
                             (starts_with(kind, "a Word") && site.document_config_sha256.empty()
                                  ? "; document_config_sha256 names the document reader for it"
                                  : "");
            if (site.keeps_discovery_url()) throw std::runtime_error(why);
            run.refuse(url, "binary_document", why);
            if (known && site.adaptive_revisit) return;
            // Remembered without a version, so it is not downloaded again on every run.
            if (known && known->version)
                state_.touch_item(run.spec.watch_id, key, pacer_.now(), revisit);
            else
                state_.save_item(run.spec.watch_id, key, item_identity(run.spec, key), url, response.header("etag"),
                                 response.header("last-modified"), "binary:" + raw.sha256, 0, pacer_.now(), true,
                                 revisit);
            return;
        }
    }

    const auto& spec = run.spec;
    const bool edition = site.keeps_discovery_url();
    const bool render = !document && renders(site, response);
    const auto& zone = site.extraction.timezone;
    const auto date_scope = publication_discovery_scope(spec, site);
    const auto final_url = edition ? publisher_url(response.final_url) : url;
    EventRecord event;
    auto discovery = json::Value::object();
    auto title = link_text, published = date_hint;
    bool remember_date = false;
    if (edition) {
        if (final_url.empty()) throw std::runtime_error("publisher URL is invalid");
        if (auto prior = state_.control_get(date_scope, key)) discovery = json::parse(*prior);
        if (!title.empty()) discovery.set("title", title);
        if (publisher_date(published)) discovery.set("published", published);
        title = discovery.str("title");
        published = discovery.str("published");
        describe_edition(event, site, url, published);
    } else {
        if (std::ranges::any_of(site.seeds, [](const auto& seed) { return seed.lists_entries(); })) {
            remember_date = parse_date(date_hint, zone).has_value();
            if (!remember_date && known) published = state_.control_get(date_scope, key).value_or(date_hint);
        }
        if (document || render) event.provider = json::Value::object();
    }

    PublisherPage page;
    auto& article = page.article;
    std::optional<RenderedPage> rendered;
    if (document) {
        event.provider.set("document_parse", read_document(run, options_, site, response, raw, docx, article));
        if (edition)
            article.published = publisher_date(published);
        else {
            article.published = parse_date(link_text, zone);
            if (!article.published) article.published = parse_date(published, zone);
            if (!article.published) article.published = date_in_url(response.final_url, zone);
        }
    } else if (edition && publisher_pdf(response.body, response.content_type())) {
        read_article_pdf(run, options_, response, site, title, published, article, event);
    } else {
        if (render) {
            rendered.emplace(render_page(run, site, response));
            event.provider.set("render", rendered->evidence);
        }
        const auto* html = rendered ? &rendered->html : nullptr;
        if (edition) {
            page = pages_->article(spec, site,
                                   {html ? *html : response.body,
                                    html ? "text/html; charset=utf-8" : response.header("content-type"), final_url,
                                    title, published});
            if (rendered) {
                article.method = "publisher_rendered_html";
                const auto& proof = rendered->evidence;
                event.revision = json::dump(
                    json::Array{proof.str("config_digest"), proof.str("browser_sha256"), proof.str("driver_revision")});
            }
            note_selectors(run, site, url, article);
        } else {
            const bool drifted =
                site.extraction.selector_miss_limit && selector_health(state_, run.spec.watch_id, site).set_aside;
            std::optional<FieldMemory> memory;
            if (site.extraction.relocate_min_percent) memory = field_memory(state_, site, spec);
            article = PageCollector(spec, site, *pages_)
                          .article(response, html, title, published, drifted, memory ? &*memory : nullptr);
            if (drifted) {
                if (article.reading.is_object()) article.reading.set("selectors_set_aside", true);
            } else if (article.method == "selectors" || article.method == "generic")
                note_selectors(run, site, url, article);
        }
    }
    if (edition) {
        if (article.body.empty()) throw std::runtime_error("publisher article has no complete text");
        note_byline(event, article);
    }

    const bool direct = direct_response(response, edition ? event.item_id : url);
    auto bind_validators = [&] {
        if (edition) {
            if (direct) {
                const auto accepted = state_.item(spec.watch_id, key);
                if (accepted) discovery.set("validator_binding", article_validator_binding(event.item_id, *accepted));
            } else
                discovery.erase("validator_binding");
            state_.control_set(date_scope, key, canonical_bytes(discovery));
            return;
        }
        if (remember_date) state_.control_set(date_scope, key, published);
        if (!plain_article_source(spec, site)) return;
        const auto scope = "article_validators:" + run.spec.watch_id;
        const auto prior = state_.control_get(scope, key);
        const auto accepted = state_.item(run.spec.watch_id, key);
        const auto binding = accepted && !response.truncated && direct ? article_validator_binding(url, *accepted) : "";
        if (!binding.empty() && prior != binding)
            state_.control_set(scope, key, binding);
        else if (binding.empty() && prior)
            state_.control_erase(scope, key);
    };
    const bool inline_comments =
        !edition && site.publisher_comments && publisher_comments_room && !document && !response.truncated &&
        (response.content_type() == "text/html" || response.content_type() == "application/xhtml+xml");
    const bool mapped = edition && site.publisher_comments && publisher_comments_room;
    const auto cursor_scope = mapped ? "publisher_comment_cursor:" + spec.watch_id : std::string{};
    const bool missing = mapped &&
                         (article.method == "publisher_html" || article.method == "publisher_rendered_html") &&
                         Comments::resumed_html_comments_missing(page.comments, state_, cursor_scope, key);
    const bool pending = mapped && (missing || !page.comments.rows.empty() || !page.comments.next.empty());
    if (edition) event.defer_validators = pending || !direct;
    std::function<void()> checkpoint;
    if (edition || inline_comments || plain_article_source(spec, site) || remember_date)
        checkpoint = [&] {
            bind_validators();
            if (edition) {
                if (!pending) state_.finish_publisher_lead(spec.watch_id, site.site_id, event.item_id);
                if (publisher_link_refresh) state_.control_set("publisher_links_checked:" + spec.watch_id, key, "1");
            } else if (inline_comments) {
                const auto accepted = state_.item(spec.watch_id, key);
                if (accepted && accepted->version > 0) Comments(*this).mark_pending(spec, site, key, url);
            }
        };
    const auto* evidence = edition || rendered || document ? &event : nullptr;
    const bool kept =
        emit_extracted(run, site, key, known, revisit && !pending, final_url, link_text, got, std::move(article), raw,
                       charset, evidence, index, grounding, checkpoint, publisher_link_refresh);
    if (!mapped && !kept && !(known && known->version > 0)) return;
    std::optional<ArticleDiscussion> replies;
    if (mapped)
        replies.emplace(ArticleDiscussion{page.comments, cursor_scope, final_url, missing, pending, direct, revisit,
                                          bind_validators});
    apply_abilities(site,
                    RelatedItems{*this, run, site, got, raw, charset, key, known, rendered ? &rendered->html : nullptr,
                                 evidence, inline_comments || mapped ? publisher_comments_room : nullptr,
                                 replies ? &*replies : nullptr});
}

}  // namespace ghn
