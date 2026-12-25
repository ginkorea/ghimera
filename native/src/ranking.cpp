#include "ranking.hpp"

#include <charconv>
#include <map>
#include <stdexcept>

#include <libxml/tree.h>

#include "html.hpp"
#include "url.hpp"
#include "util.hpp"

namespace ghn {

namespace {

std::string field(const HtmlDoc& doc, const std::string& selector, xmlNode* row) {
    if (selector.empty()) return {};
    auto hits = doc.select(selector, row);
    if (hits.empty()) return {};
    if (hits.size() != 1) throw std::invalid_argument("chart field matched more than once");
    const auto& hit = hits.front();
    return join(py_split(hit.node ? text_of(hit.node) : hit.text), " ");
}

bool inside(xmlNode* node, const xmlNode* row) {
    for (; node; node = node->parent)
        if (node == row) return true;
    return false;
}

int read_rank(std::string rank) {
    if (rank.ends_with('.')) rank.pop_back();
    int value = 0;
    auto [end, error] = std::from_chars(rank.data(), rank.data() + rank.size(), value);
    if (error != std::errc{} || end != rank.data() + rank.size() || value <= 0)
        throw std::invalid_argument("chart row has an invalid rank");
    return value;
}

}  // namespace

RankedChart read_ranked_chart(const HtmlDoc& doc, const RankedChartMapping& mapping, const std::string& url,
                              const std::string& observation_day) {
    auto selected = doc.select(mapping.rows);
    if (selected.size() < static_cast<size_t>(mapping.min_rows) || selected.size() > 500)
        throw std::invalid_argument("chart row count is outside its configured bounds");
    RankedChart chart;
    chart.day = observation_day;
    if (!mapping.date.empty()) {
        chart.day = field(doc, mapping.date, nullptr);
        auto date = parse_date(chart.day);
        if (chart.day.size() != 10 || !date || date->precision != "day" || date->iso.substr(0, 10) != chart.day)
            throw std::invalid_argument("chart date must be a calendar day in YYYY-MM-DD form");
    }

    std::map<int, json::Value> ranked;
    for (const auto& hit : selected) {
        if (!hit.node) throw std::invalid_argument("chart rows must be HTML elements");
        const int rank = read_rank(field(doc, mapping.rank, hit.node));
        auto link = doc.select(mapping.headline, hit.node);
        if (link.size() != 1 || !inside(link.front().node, hit.node) || tag_of(link.front().node) != "a")
            throw std::invalid_argument("chart row must contain a single headline anchor");
        const auto href = py_strip(attr(link.front().node, "href"));
        const auto title = join(py_split(text_of(link.front().node)), " ");
        const auto article = url_split(href).scheme.empty() ? url_join(url, href) : href;
        if (href.empty() || href.front() == '#' || !is_authored_http_url(article) || title.empty())
            throw std::invalid_argument("chart row must name a headline and HTTP(S) link");
        auto row = json::Value::object();
        row.set("rank", rank);
        row.set("headline", title);
        row.set("url", article);
        auto platform = field(doc, mapping.platform, hit.node);
        if (!platform.empty()) row.set("platform", std::move(platform));
        auto heat = field(doc, mapping.heat, hit.node);
        if (!heat.empty()) row.set("heat", std::move(heat));
        if (!ranked.emplace(rank, std::move(row)).second)
            throw std::invalid_argument("chart contains a duplicate rank");
    }
    std::vector<std::string> links;
    links.reserve(ranked.size());
    for (auto& [rank, row] : ranked) {
        if (!chart.text.empty()) chart.text += '\n';
        chart.text += std::to_string(rank) + ". " + row.str("headline");
        links.push_back(row.str("url"));
        chart.rows.push_back(std::move(row));
    }
    append_http_links(chart.links, links, 200);
    return chart;
}

}  // namespace ghn
