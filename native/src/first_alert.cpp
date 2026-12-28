#include "compat/events.hpp"
#include "first_alert.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <libxml/parser.h>
#include <libxml/tree.h>
#include <memory>
#include <set>

#include "html.hpp"
#include "item.hpp"
#include "pageviews.hpp"
#include "rx.hpp"
#include "url.hpp"
#include "util.hpp"
#include "names.hpp"

namespace ghn {
namespace {

using json::Value;

void require(bool condition, const char* explanation) {
    if (!condition) throw std::invalid_argument(explanation);
}

const Value& field(const Value& row, const char* key) {
    static const Value absent;
    if (const auto* value = row.find(key)) return *value;
    return absent;
}

double number(const Value& value) {
    require(value.is_number() && std::isfinite(value.as_number()), "First Alert requires a finite number");
    return value.as_number();
}

std::string format_number(double value) {
    char buffer[40];
    std::snprintf(buffer, sizeof buffer, "%g", value);
    return buffer;
}

ParsedDate utc_date(double epoch, const std::string& raw) {
    require(std::isfinite(epoch) && epoch >= -62135596800.0 && epoch < 253402300800.0,
            "First Alert instant is out of range");
    auto iso = utc_iso(epoch);
    iso.replace(iso.size() - 1, 1, "+00:00");
    return {std::move(iso), raw, "second", epoch};
}

ParsedDate timestamp(const Value& value, bool rfc = false) {
    if (value.is_number()) return utc_date(number(value), json::dump(value));
    const auto raw = value.as_string();
    static const Regex iso(
        R"(\A[0-9]{4}-[0-9]{2}-[0-9]{2}[T ][0-9]{2}:[0-9]{2}(?::[0-9]{2}(?:\.[0-9]{1,6})?)?(?:Z|[+-][0-9]{2}:?[0-9]{2})\z)");
    if (iso.search(raw)) {
        // The general date reader checks invalid calendar fields before parsing the offset and fraction.
        if (parse_date(raw))
            if (const auto seconds = parse_instant(raw)) return utc_date(*seconds, raw);
    }
    static const Regex dated(
        R"(\A(?:[A-Za-z]{3},\s*)?[0-9]{1,2}\s+[A-Za-z]{3}\s+[0-9]{4}\s+[0-9]{1,2}:[0-9]{2}(?::[0-9]{2})?\s+(?:GMT|UTC|UT|Z|[+-][0-9]{4})\z)");
    if (rfc && dated.search(raw)) {
        const auto with_weekday = raw.find(',') != std::string::npos ? raw : "Mon, " + raw;
        if (const auto date = parse_date(with_weekday)) return utc_date(date->epoch, raw);
    }
    throw std::invalid_argument("First Alert requires a timezone-aware event time");
}

Value place(const std::string& name = "", const std::string& country = "", std::optional<double> lat = {},
            std::optional<double> lon = {}) {
    auto where = Value::object();
    if (!name.empty()) where.set("name", name);
    if (!country.empty()) {
        static const Regex alpha2(R"(\A[A-Z]{2}\z)");
        require(alpha2.search(country).has_value(), "First Alert country is not an ISO alpha-2 code");
        where.set("country", country);
    }
    if (lat && lon) {
        require(std::isfinite(*lat) && std::isfinite(*lon) && std::abs(*lat) <= 90 && std::abs(*lon) <= 180,
                "First Alert place coordinates are out of range");
        where.set("lat", *lat);
        where.set("lon", *lon);
    }
    return where;
}

EventRecord event(const FirstAlertRecipe& recipe, const std::string& category, const std::string& id, ParsedDate date,
                  const std::string& title, const std::string& summary, const std::string& url,
                  const std::string& language, Value evidence, Value where, const std::string& entity = "") {
    require(!id.empty() && !title.empty(), "First Alert requires stable identity and title");
    require(url.empty() || !public_http_host(url).empty(), "First Alert event has an invalid public URL");
    const auto provider = first_alert_event_provider(recipe);
    EventRecord out;
    out.item_id = provider + ":" + id;
    out.url = url;
    out.published = std::move(date);
    out.title = category + ": " + title;
    out.body = summary + "\nProvider: " + provider;
    out.language = language;
    out.author = Value::object();
    out.author.set("id", entity.empty() ? provider : entity);
    out.author.set("scope", provider);
    out.author.set("kind", "unknown");
    out.community = Value::object();
    out.community.set("id", provider);
    out.community.set("name", provider);
    out.community.set("kind", "channel");
    if (where.size()) out.place = std::move(where);
    out.collected_via = "watchlist";
    out.provider = Value::object();
    out.provider.set("schema", format_name("first-alert-event/1"));
    out.provider.set("provider", provider);
    out.provider.set("category", category);
    out.provider.set("event_id", id);
    out.provider.set("event_time", out.published->iso);
    out.provider.set("evidence", std::move(evidence));

    auto legacy = Value::object();
    legacy.set("schema", format_name("external-item/1"));
    legacy.set("record_source", "first_alert");
    legacy.set("item_id", out.item_id);
    legacy.set("version", 1);
    legacy.set("url", out.url);
    legacy.set("title", out.title);
    legacy.set("text", out.body);
    legacy.set("language", out.language);
    legacy.set("published_at", out.published->iso);
    legacy.set("author", out.author);
    legacy.set("community", out.community);
    if (!out.place.is_null()) legacy.set("place", out.place);
    legacy.set("collected_via", out.collected_via);
    legacy.set("provider_record", out.provider);
    out.revision = sha256_hex(canonical_bytes(legacy));
    out.links = plain_http_links(summary);
    return out;
}

using Namespaces = std::map<std::string, std::string>;

std::string xml_string(const xmlChar* value) {
    return value ? reinterpret_cast<const char*>(value) : "";
}

std::string escape_xml(std::string value, bool attribute) {
    value = replace_all(std::move(value), "&", "&amp;");
    value = replace_all(std::move(value), "<", "&lt;");
    value = replace_all(std::move(value), ">", "&gt;");
    if (attribute) {
        value = replace_all(std::move(value), "\"", "&quot;");
        value = replace_all(std::move(value), "\t", "&#09;");
        value = replace_all(std::move(value), "\n", "&#10;");
        value = replace_all(std::move(value), "\r", "&#13;");
    }
    return value;
}

void add_namespace(const xmlNs* ns, Namespaces& used) {
    if (!ns || !ns->href) return;
    static const Namespaces named{{"http://www.w3.org/XML/1998/namespace", "xml"},
                                  {"http://www.w3.org/1999/xhtml", "html"},
                                  {"http://www.w3.org/1999/02/22-rdf-syntax-ns#", "rdf"},
                                  {"http://schemas.xmlsoap.org/wsdl/", "wsdl"},
                                  {"http://www.w3.org/2001/XMLSchema", "xs"},
                                  {"http://www.w3.org/2001/XMLSchema-instance", "xsi"},
                                  {"http://purl.org/dc/elements/1.1/", "dc"}};
    const auto uri = xml_string(ns->href);
    if (used.count(uri)) return;
    auto it = named.find(uri);
    used.emplace(uri, it == named.end() ? "ns" + std::to_string(used.size()) : it->second);
}

void collect_namespaces(const xmlNode* node, Namespaces& used) {
    if (node->type != XML_ELEMENT_NODE) return;
    add_namespace(node->ns, used);
    for (auto* attr = node->properties; attr; attr = attr->next)
        add_namespace(attr->ns, used);
    for (auto* child = node->children; child; child = child->next)
        collect_namespaces(child, used);
}

std::string qualified(const xmlChar* name, const xmlNs* ns, const Namespaces& used) {
    return (ns && ns->href ? used.at(xml_string(ns->href)) + ":" : "") + xml_string(name);
}

void serialize_xml(const xmlNode* node, const Namespaces& used, std::string& out, bool root = false) {
    if (node->type == XML_TEXT_NODE || node->type == XML_CDATA_SECTION_NODE) {
        out += escape_xml(xml_string(node->content), false);
        return;
    }
    if (node->type != XML_ELEMENT_NODE) return;
    const auto name = qualified(node->name, node->ns, used);
    out += "<" + name;
    if (root) {
        Namespaces prefixes;
        for (const auto& [uri, prefix] : used)
            if (prefix != "xml") prefixes.emplace(prefix, uri);
        for (const auto& [prefix, uri] : prefixes)
            out += " xmlns:" + prefix + "=\"" + escape_xml(uri, true) + "\"";
    }
    for (auto* attr = node->properties; attr; attr = attr->next) {
        const std::unique_ptr<xmlChar, decltype(xmlFree)> text(xmlNodeListGetString(node->doc, attr->children, 1),
                                                               xmlFree);
        out += " " + qualified(attr->name, attr->ns, used) + "=\"" + escape_xml(xml_string(text.get()), true) + "\"";
    }
    std::string content;
    for (auto* child = node->children; child; child = child->next)
        serialize_xml(child, used, content);
    if (content.empty())
        out += " />";
    else
        out += ">" + content + "</" + name + ">";
}

std::string legacy_xml(const xmlNode* entry) {
    Namespaces used;
    collect_namespaces(entry, used);
    std::string output;
    serialize_xml(entry, used, output, true);
    for (auto* tail = entry->next; tail && tail->type != XML_ELEMENT_NODE; tail = tail->next)
        serialize_xml(tail, used, output);
    return output;
}

const xmlNode* xml_field(const xmlNode* node, const char* name) {
    if (node->type != XML_ELEMENT_NODE) return nullptr;
    if (xml_string(node->name) == name) return node;
    for (auto* child = node->children; child; child = child->next)
        if (const auto* match = xml_field(child, name)) return match;
    return nullptr;
}

std::string entry_text(const xmlNode* node) {
    if (!node) return {};
    const std::unique_ptr<xmlChar, decltype(xmlFree)> content(xmlNodeGetContent(node), xmlFree);
    return py_strip(xml_string(content.get()));
}

std::string entry_text(const xmlNode* node, const char* name) {
    return entry_text(xml_field(node, name));
}

std::string feed_base(const xmlNode* node, const std::string& fallback) {
    const std::unique_ptr<xmlChar, decltype(xmlFree)> base(xmlNodeGetBase(node->doc, node), xmlFree);
    return base ? url_join(fallback, xml_string(base.get())) : fallback;
}

void collect_summary_anchors(const xmlNode* node, const std::string& base, std::set<std::string>& seen,
                             std::vector<std::string>& links) {
    if (!node || node->type != XML_ELEMENT_NODE || links.size() >= 200) return;
    if (xml_string(node->name) == "a") {
        const std::unique_ptr<xmlChar, decltype(xmlFree)> href(xmlGetProp(node, BAD_CAST "href"), xmlFree);
        const auto target = py_strip(xml_string(href.get()));
        if (!target.empty() && !starts_with(target, "#")) {
            auto absolute = url_join(feed_base(node, base), target);
            if (is_authored_http_url(absolute) && seen.insert(absolute).second) links.push_back(std::move(absolute));
        }
    }
    for (auto* child = node->children; child && links.size() < 200; child = child->next)
        collect_summary_anchors(child, base, seen, links);
}

void collect_summary_links(EventRecord& item, const xmlNode* summary_node, const std::string& summary,
                           const std::string& response_url, bool rss) {
    item.authored_links_revision = "";
    if (!summary_node) return;
    const auto plain_count = item.links.size();
    std::set<std::string> seen(item.links.begin(), item.links.end());
    collect_summary_anchors(summary_node, response_url, seen, item.links);
    const std::unique_ptr<xmlChar, decltype(xmlFree)> type(xmlGetProp(summary_node, BAD_CAST "type"), xmlFree);
    if ((rss || xml_string(type.get()) == "html") && summary.find('<') != std::string::npos) {
        try {
            HtmlDoc html(summary);
            collect_summary_anchors(html.root(), feed_base(summary_node, response_url), seen, item.links);
        } catch (const std::runtime_error&) {
            // A malformed HTML fragment does not invalidate the bulletin text.
        }
    }
    if (item.links.size() > plain_count) {
        auto authored = json::Value::array();
        for (size_t i = plain_count; i < item.links.size(); ++i)
            authored.push(item.links[i]);
        item.authored_links_revision = sha256_hex(canonical_bytes(authored));
    }
}

std::string alternate_url(const xmlNode* node) {
    if (node->type != XML_ELEMENT_NODE) return {};
    if (xml_string(node->name) == "link") {
        const std::unique_ptr<xmlChar, decltype(xmlFree)> rel(xmlGetProp(node, BAD_CAST "rel"), xmlFree);
        if (!rel || xml_string(rel.get()) == "alternate") {
            const std::unique_ptr<xmlChar, decltype(xmlFree)> href(xmlGetProp(node, BAD_CAST "href"), xmlFree);
            return xml_string(href.get());
        }
    }
    for (auto* child = node->children; child; child = child->next)
        if (auto link = alternate_url(child); !link.empty()) return link;
    return {};
}

void syndication(FirstAlertPage& page, const FirstAlertRecipe& recipe, const xmlNode* entry,
                 const std::string& response_url) {
    if (entry->type != XML_ELEMENT_NODE) return;
    const auto type = xml_string(entry->name);
    if (type == "entry" || type == "item") {
        auto url = entry_text(entry, "link");
        if (url.empty()) url = alternate_url(entry);
        auto key = entry_text(entry, "id");
        if (key.empty()) key = entry_text(entry, "guid");
        if (key.empty()) key = url;
        auto date = entry_text(entry, "updated");
        if (date.empty()) date = entry_text(entry, "pubDate");
        if (date.empty()) date = entry_text(entry, "published");
        auto title = entry_text(entry, "title");
        const auto* summary_node = xml_field(entry, "summary");
        auto summary = entry_text(summary_node);
        if (summary.empty()) {
            if (const auto* description = xml_field(entry, "description")) {
                summary_node = description;
                summary = entry_text(description);
            }
        }
        static const Regex tag(R"(<[^>]*>)");
        auto summary_text = py_strip(tag.sub(" ", summary.empty() ? title : summary));
        auto where = Value::object();
        if (const auto point = split(collapse(entry_text(entry, "point")), ' '); point.size() == 2) {
            auto coordinate = [](const std::string& raw) {
                size_t end = 0;
                const double value = std::stod(raw, &end);
                require(end == raw.size(), "invalid hazard feed position");
                return value;
            };
            where = place("", "", coordinate(point[0]), coordinate(point[1]));
        }
        auto evidence = Value::object();
        evidence.set("entry_xml", legacy_xml(entry));
        evidence.set("provider_id", key);
        require(!key.empty(), "hazard entry lacks identity");
        auto item = event(recipe, "hazard", sha256_hex(canonical_bytes(Value(key))), timestamp(Value(date), true),
                          title, summary_text, url, recipe.language, std::move(evidence), std::move(where));
        collect_summary_links(item, summary_node, summary, response_url, type == "item");
        page.events.push_back(std::move(item));
        ++page.rows;
    }
    for (auto* child = entry->children; child; child = child->next)
        syndication(page, recipe, child, response_url);
}

}  // namespace

FirstAlertPage first_alert_page(const FirstAlertRecipe& recipe, const std::string& body,
                                const std::string& response_url) {
    FirstAlertPage page;
    if (recipe.format == EventFormat::hazard_feed) {
        require(ascii_lower(body).find("<!doctype") == std::string::npos,
                "First Alert does not accept document type declarations");
        const std::unique_ptr<xmlDoc, decltype(&xmlFreeDoc)> doc(
            xmlReadMemory(body.data(), static_cast<int>(body.size()), response_url.c_str(), nullptr,
                          XML_PARSE_NONET | XML_PARSE_NOERROR | XML_PARSE_NOWARNING),
            xmlFreeDoc);
        require(doc && !doc->intSubset && !doc->extSubset && xmlDocGetRootElement(doc.get()),
                "invalid First Alert XML");
        syndication(page, recipe, xmlDocGetRootElement(doc.get()), response_url);
        return page;
    }
    const auto payload = json::parse(body);
    if (recipe.format == EventFormat::earthquake_geojson) {
        require(payload.str("type") == "FeatureCollection", "expected a seismic FeatureCollection");
        for (const auto& feature : field(payload, "features").as_array()) {
            const auto& props = field(feature, "properties");
            const auto& geometry = field(feature, "geometry");
            const auto& coords = field(geometry, "coordinates");
            require(geometry.str("type") == "Point" && coords.is_array() && coords.size() >= 2,
                    "invalid seismic GeoJSON point");
            const auto title = props.str("title").empty() ? "Earthquake" : props.str("title");
            page.events.push_back(
                event(recipe, "hazard", feature.str("id"),
                      utc_date(number(field(props, "time")) / 1000, json::dump(field(props, "time"))), title, title,
                      props.str("url"), "en", feature,
                      place(props.str("place"), "", number(coords.as_array()[1]), number(coords.as_array()[0]))));
        }
        page.rows = page.events.size();
    } else if (recipe.format == EventFormat::connectivity) {
        for (const auto& row : field(payload, "data").as_array()) {
            const auto& entity = field(row, "entity");
            require(entity.is_object(), "invalid connectivity entity");
            auto date = timestamp(field(row, "start"));
            const auto key = sha256_hex(canonical_bytes(
                Value(json::Array{field(entity, "type"), field(entity, "code"), date.iso, field(row, "datasource")})));
            auto name = entity.str("name");
            if (name.empty()) name = entity.str("code");
            if (name.empty()) name = "Internet disruption";
            auto country = entity.str("type") == "country" ? entity.str("code") : "";
            for (auto& ch : country)
                if (ch >= 'a' && ch <= 'z') ch -= 'a' - 'A';
            const auto summary = (recipe.legacy ? std::string(compat::events::connectivity_intro)
                                                : recipe.provider + " reported connectivity event; score ") +
                                 format_number(number(field(row, "score"))) + "; duration " +
                                 format_number(number(field(row, "duration"))) + " seconds";
            page.events.push_back(event(recipe, "outage", key, std::move(date), name, summary, recipe.reference_url,
                                        "en", row, place(name, country)));
        }
        page.rows = page.events.size();
    } else {
        require(recipe.format == EventFormat::annotations && field(payload, "success") == Value(true),
                "unsuccessful outage annotation response");
        const auto& rows = field(field(payload, "result"), "annotations").as_array();
        page.rows = rows.size();
        for (const auto& row : rows) {
            require(row.is_object(), "invalid outage annotation");
            const auto type = row.str("eventType");
            if (type != "OUTAGE" && type != "TRAFFIC_ANOMALY") continue;
            auto date = timestamp(field(row, "startDate"));
            auto scope = row.str("scope");
            if (scope.empty()) scope = "Internet disruption";
            const auto locations = row.has("locations") ? *row.find("locations") : Value::array();
            std::string country;
            if (locations.is_array() && locations.size() == 1 && locations.as_array()[0].is_string() &&
                locations.as_array()[0].as_string().size() == 2)
                country = locations.as_array()[0].as_string();
            auto key = row.str("id");
            if (key.empty())
                key = sha256_hex(canonical_bytes(Value(json::Array{date.iso, locations, field(row, "asns"), scope})));
            const auto description = row.str("description");
            page.events.push_back(event(recipe, "outage", key, std::move(date), scope,
                                        description.empty() ? scope : description, row.str("linkedUrl"), "en", row,
                                        place(scope, country)));
        }
    }
    return page;
}

bool first_alert_selected(const FirstAlertRecipe& recipe, const EventRecord& event) {
    const auto folded_author = utf8_casefold(py_strip(event.author.str("id")));
    const auto author_start = folded_author.find_first_not_of('@');
    if (!recipe.watchlist.empty() &&
        std::none_of(recipe.watchlist.begin(), recipe.watchlist.end(), [&](const auto& value) {
            auto folded = utf8_casefold(py_strip(value));
            const auto start = folded.find_first_not_of('@');
            return start != std::string::npos &&
                   (folded.substr(start) == event.community.str("id") ||
                    (author_start != std::string::npos && folded.substr(start) == folded_author.substr(author_start)));
        }))
        return false;
    if (!recipe.languages.empty() &&
        std::none_of(recipe.languages.begin(), recipe.languages.end(),
                     [&](const auto& value) { return ascii_lower(split(value, '-')[0]) == event.language; }))
        return false;
    if (!recipe.countries.empty() &&
        std::none_of(recipe.countries.begin(), recipe.countries.end(), [&](const auto& value) {
            const auto country = event.place.str("country");
            return !country.empty() && ascii_lower(value) == ascii_lower(country);
        }))
        return false;
    if (!recipe.bbox.empty()) {
        const auto& bbox = recipe.bbox;
        const auto* lat = event.place.find("lat");
        const auto* lon = event.place.find("lon");
        if (!lat || !lon || lat->as_number() < bbox[0] || lat->as_number() > bbox[2] || lon->as_number() < bbox[1] ||
            lon->as_number() > bbox[3])
            return false;
    }
    if (std::none_of(recipe.keywords.begin(), recipe.keywords.end(), [](const auto& value) { return !value.empty(); }))
        return true;
    const auto combined = utf8_casefold(event.title + "\n" + event.body);
    return std::any_of(recipe.keywords.begin(), recipe.keywords.end(), [&](const auto& value) {
        return !value.empty() && combined.find(utf8_casefold(value)) != std::string::npos;
    });
}

EventRecord first_alert_movement_event(const FirstAlertRecipe& recipe, const MovementAlert& alert) {
    auto at = utc_date(static_cast<double>(alert.sample_us) / 1000000, "");
    at.raw = at.iso;
    const auto key = sha256_hex(canonical_bytes(Value(json::Array{alert.entity, at.iso, alert.kind, alert.region})));
    auto evidence = Value::object();
    evidence.set("kind", alert.kind);
    evidence.set("entity", alert.entity);
    evidence.set("region", alert.region);
    evidence.set("basis", alert.kind == "region_presence"      ? "first_observation"
                          : starts_with(alert.kind, "region_") ? "consecutive_observations"
                                                               : "reported_signal");
    evidence.set("license", recipe.license);
    evidence.set("attribution", recipe.attribution);
    const auto title = alert.kind + " in " + alert.region;
    return event(recipe, recipe.maritime ? "maritime" : "aircraft", key, std::move(at), title,
                 alert.entity + ": " + title, recipe.reference_url, "en", std::move(evidence),
                 place(alert.region, alert.country), alert.entity);
}

namespace {

void append_spikes(FirstAlertPage& output, const FirstAlertRecipe& recipe, const FirstAlertRecipe::SpikeRule& plan,
                   const std::string& metric, long long at, int duration, const std::vector<long long>& counts,
                   const json::Array& baseline) {
    if (baseline.size() < static_cast<size_t>(plan.baseline_windows)) return;
    auto date = utc_date(static_cast<double>(at), "");
    date.raw = date.iso;
    for (size_t index = 0; index < counts.size(); ++index) {
        const auto count = counts[index];
        if (count < plan.absolute_floor) continue;
        long double total = 0;
        for (const auto& values : baseline)
            total += values.as_array()[index].as_int();
        const auto mean = static_cast<double>(total / baseline.size());
        if (static_cast<double>(count) < std::max(1.0, mean) * plan.multiplier) continue;
        const auto& [language, title] = plan.pages[index];
        auto evidence = Value::object();
        evidence.set("metric", metric);
        evidence.set("page", title);
        evidence.set("language", language);
        evidence.set("count", count);
        evidence.set("baseline_mean", mean);
        evidence.set("baseline_windows", baseline.size());
        evidence.set("window_seconds", duration);
        const auto key = sha256_hex(canonical_bytes(Value(json::Array{metric, language, title, date.iso})));
        const auto summary = std::to_string(count) + " " + metric + " in " + std::to_string(duration) +
                             " seconds; prior-window mean " + format_number(mean);
        output.events.push_back(event(recipe, recipe.legacy ? compat::events::spike : "activity_spike", key, date,
                                      title + " (" + language + ") " + metric + " spike", summary,
                                      pageview_article_url(plan.article_url, language, title), language,
                                      std::move(evidence), {}, title));
    }
    output.rows = output.events.size();
}

}  // namespace

FirstAlertPage first_alert_pageview_events(const FirstAlertRecipe& recipe, long long hour,
                                           const std::vector<long long>& counts, const json::Array& baseline) {
    FirstAlertPage output;
    append_spikes(output, recipe, *recipe.pageviews, "pageviews", hour, 3600, counts, baseline);
    return output;
}

void EditWindows::begin(double started) {
    require(std::isfinite(started) && started >= 0 && started < 253402214400.0, "invalid edit stream start");
    const auto duration = recipe_.window_seconds;
    first_ = (static_cast<long long>(started) / duration + 1) * duration;
    const auto slots = static_cast<size_t>((started + recipe_.stream_seconds - static_cast<double>(first_)) / duration);
    windows_.assign(slots, Window{std::vector<long long>(recipe_.pages.size(), 0), {}});
}

void EditWindows::observe(const std::string& frame) {
    require(utf8_sanitize(frame) == frame, "invalid UTF-8 in edit stream frame");
    const auto row = json::parse(frame);
    require(row.is_object(), "invalid edit stream frame");
    const auto type = row.str("type");
    const auto& space = field(row, "namespace");
    if ((type != "edit" && type != "new") || !space.is_number() || space.as_number() != 0 ||
        field(row, "bot") == Value(true))
        return;
    auto language = row.str("wiki");
    if (language.ends_with("wiki")) language.resize(language.size() - 4);
    const auto pin = std::make_pair(language, replace_all(row.str("title"), "_", " "));
    const auto page = std::lower_bound(recipe_.pages.begin(), recipe_.pages.end(), pin);
    if (page == recipe_.pages.end() || *page != pin) return;
    const auto epoch = timestamp(field(row, "timestamp")).epoch;
    const auto start = static_cast<double>(first_);
    const auto duration = recipe_.window_seconds;
    if (epoch < start || epoch >= start + static_cast<double>(windows_.size()) * duration) return;
    auto& window = windows_[static_cast<size_t>((epoch - start) / duration)];
    const auto& id = field(row, "id");
    require(id.is_int(), "published edit lacks its change ID");
    const auto rank = static_cast<size_t>(page - recipe_.pages.begin());
    const auto digest = sha256_hex(std::to_string(rank) + ":" + std::to_string(id.as_int()));
    if (!window.seen.insert(digest).second) return;
    require(window.seen.size() <= static_cast<size_t>(recipe_.max_window_events),
            "published edit window exceeds its event bound");
    ++window.counts[rank];
}

FirstAlertPage EditWindows::events(const FirstAlertRecipe& recipe) const {
    FirstAlertPage output;
    json::Array baseline;
    auto at = first_;
    for (const auto& window : windows_) {
        append_spikes(output, recipe, recipe_, "edits", at, recipe_.window_seconds, window.counts, baseline);
        if (baseline.size() == static_cast<size_t>(recipe_.baseline_windows)) baseline.erase(baseline.begin());
        auto counts = Value::array();
        for (const auto count : window.counts)
            counts.push(count);
        baseline.push_back(std::move(counts));
        at += recipe_.window_seconds;
    }
    return output;
}

std::string first_alert_url(const FirstAlertRecipe& recipe, const std::string& endpoint, double now, int page) {
    if (recipe.format == EventFormat::connectivity)
        return replace_all(
            replace_all(endpoint, "{since}", std::to_string(static_cast<long long>(now - recipe.lookback_seconds))),
            "{until}", std::to_string(static_cast<long long>(now)));
    if (recipe.format != EventFormat::annotations) return endpoint;
    const auto query = endpoint.find('?');
    std::vector<std::string> fields;
    if (query != std::string::npos)
        for (const auto& part : split(endpoint.substr(query + 1), '&'))
            if (!part.empty() && !starts_with(part, "limit=") && !starts_with(part, "offset=")) fields.push_back(part);
    fields.push_back("limit=" + std::to_string(recipe.page_size));
    fields.push_back("offset=" + std::to_string(page * recipe.page_size));
    return endpoint.substr(0, query) + "?" + join(fields, "&");
}

std::string first_alert_counter(const std::string& provider) {
    return "first_alert:" + provider;
}

std::string first_alert_event_provider(const FirstAlertRecipe& recipe) {
    return recipe.legacy && (recipe.pageviews || recipe.edit_stream) ? compat::events::view_events : recipe.provider;
}

json::Value first_alert_delivery_checkpoint(const json::Value& item) {
    const auto* watch = item.find("watch");
    if (!watch || watch->str("extraction") != "first_alert_http") return {};
    auto proof = Value::object();
    proof.set("watch", watch->str("watch_id"));
    proof.set("key", item.str("item_id"));
    proof.set("digest", watch->str("content_sha256"));
    proof.set("version", item.integer("version"));
    return proof;
}

}  // namespace ghn
