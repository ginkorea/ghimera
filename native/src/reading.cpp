#include "reading.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <map>
#include <unordered_map>
#include <unordered_set>

#include <libxml/tree.h>

#include "html.hpp"
#include "state.hpp"
#include "url.hpp"
#include "util.hpp"

namespace ghn {

std::string binary_kind(const std::string& body, const std::string& content_type) {
    using namespace std::string_literals;
    static const std::vector<std::pair<std::string, const char*>> signatures{
        {"\xD0\xCF\x11\xE0\xA1\xB1\x1A\xE1", "an old Office file (.doc, .xls or .ppt)"},
        {"{\\rtf", "a rich text file (.rtf)"}, {"%PDF-", "a PDF"}, {"%!PS", "a PostScript file"},
        {"Rar!\x1A\x07", "a RAR archive"}, {"7z\xBC\xAF\x27\x1C", "a 7-Zip archive"}, {"\x1F\x8B", "a gzip file"},
        {"\x89PNG\r\n\x1A\n", "a picture"}, {"\xFF\xD8\xFF", "a picture"}, {"GIF87a", "a picture"}, {"GIF89a", "a picture"},
        {"\x7F" "ELF", "a program"}};
    const auto start = body.find_first_not_of(" \t\r\n\f\v");
    if (start == std::string::npos) return "";
    if (body.compare(0, 4, "PK\x03\x04") == 0) {
        for (const auto& [part, name] : {std::pair{"word/", "a Word document (.docx)"}, {"xl/", "an Excel workbook (.xlsx)"},
                                         {"ppt/", "a PowerPoint file (.pptx)"}})
            if (body.find(part) != std::string::npos) return name;
        return "a zip archive";
    }
    for (const auto& [signature, name] : signatures)
        if (body.compare(start, signature.size(), signature) == 0) return name;
    if (ascii_lower(content_type).find("charset=utf-16") != std::string::npos ||
        ascii_lower(content_type).find("charset=utf-32") != std::string::npos) return "";
    // Text holds no such bytes (shifts and escapes of the ISO-2022 encodings aside); a stray one in
    // a page is not the mark of a binary file.
    const auto seen = std::min<size_t>(body.size(), 8192);
    const auto odd = std::count_if(body.begin(), body.begin() + static_cast<long>(seen), [](unsigned char c) {
        return c < 0x09 || (c > 0x0F && c < 0x1B) || (c > 0x1B && c < 0x20);
    });
    return odd >= 3 && static_cast<size_t>(odd) * 50 > seen ? "a binary file" : "";
}

// ── the second reader ──

namespace {

struct TooSlow {};

const std::set<std::string>& void_tags() {
    static const std::set<std::string> s{"area", "base", "br", "col", "embed", "hr", "img", "input", "link", "meta", "param", "source", "track", "wbr"};
    return s;
}

bool cjk(uint32_t cp) { return (cp >= 0x2E80 && cp <= 0x9FFF) || (cp >= 0xAC00 && cp <= 0xD7A3) || (cp >= 0xF900 && cp <= 0xFAFF) || cp >= 0x20000; }

struct Strong {
    struct Size { size_t text = 0, markup = 0, link = 0, words = 0; };
    const StrongReader& rules;
    const std::set<std::string>& excluded;
    const std::string& base;
    std::chrono::steady_clock::time_point deadline;
    std::unordered_map<const xmlNode*, Size> sizes;
    std::unordered_set<const xmlNode*> pruned;
    int steps = 0;

    void tick() {
        if (++steps % 256 == 0 && std::chrono::steady_clock::now() > deadline) throw TooSlow{};
    }
    static bool is_text(const xmlNode* n) { return (n->type == XML_TEXT_NODE || n->type == XML_CDATA_SECTION_NODE) && n->content; }
    static std::string own_text(const xmlNode* n) { return reinterpret_cast<const char*>(n->content); }
    bool skipped(xmlNode* n) const { return n->type != XML_ELEMENT_NODE || excluded.count(tag_of(n)) || pruned.count(n); }

    // Text, markup and direct link text of every element, in characters.
    Size measure(xmlNode* n) {
        tick();
        Size size;
        for (auto* c = n->children; c; c = c->next) {
            if (is_text(c)) {
                const auto text = own_text(c);
                size.text += py_len(py_strip(text));
                size.markup += py_len(text);
                if (rules.min_words)
                    for (const auto& word : py_split(text)) {
                        const auto cps = utf8_decode(word);
                        const auto signs = static_cast<size_t>(std::count_if(cps.begin(), cps.end(), cjk));
                        size.words += signs + (signs < cps.size() ? 1 : 0);  // Chinese and Japanese put no space between words
                    }
            } else if (!skipped(c)) {
                const auto inner = measure(c);
                const auto tag = tag_of(c);
                size.text += inner.text;
                size.words += inner.words;
                size.markup += inner.markup + tag.size() + 2 + (void_tags().count(tag) ? 0 : tag.size() + 3);
                for (auto* a = c->properties; a; a = a->next) {
                    const std::string name = reinterpret_cast<const char*>(a->name);
                    size.markup += name.size() + 4 + py_len(attr(c, name.c_str()));
                }
                if (tag == "a") size.link += inner.text;
            }
        }
        return sizes[n] = size;
    }

    bool clutter(xmlNode* n) const {
        static const std::map<std::string, double> weights{{"div", 0.5}, {"p", 1.0}, {"article", 1.5}, {"section", 1.0}, {"span", 0.3}, {"li", 0.5},
            {"ul", 0.5}, {"ol", 0.5}, {"h1", 1.2}, {"h2", 1.1}, {"h3", 1.0}, {"h4", 0.9}, {"h5", 0.8}, {"h6", 0.7}};
        static const std::set<std::string> important{"article", "main", "section", "p", "h1", "h2", "h3"};
        // A line break holds no text, and a cell or row that goes missing shifts its table.
        static const std::set<std::string> structure{"br", "hr", "thead", "tbody", "tfoot", "tr", "td", "th"};
        const auto tag = tag_of(n);
        if (structure.count(tag)) return false;
        const auto& size = sizes.at(n);
        if (rules.min_words && size.words < static_cast<size_t>(rules.min_words)) return true;
        const double text = static_cast<double>(size.text);
        const double density = size.markup ? text / static_cast<double>(size.markup) : 0;
        const double linked = size.text ? static_cast<double>(size.link) / text : 0;
        const auto weight = weights.find(tag);
        const double score = 0.4 * density + 0.2 * (1 - linked) + 0.2 * (weight == weights.end() ? 0.5 : weight->second) + 0.1 * std::log(text + 1);
        double threshold = rules.threshold;
        if (rules.dynamic) {
            if (important.count(tag)) threshold *= 0.8;
            if (density > 0.4) threshold *= 0.9;
            if (linked > 0.6 || !size.text) threshold *= 1.2;
        }
        return score < threshold;
    }
    void prune(xmlNode* n) {
        tick();
        if (clutter(n)) { pruned.insert(n); return; }
        for (auto* c = n->children; c; c = c->next) if (!skipped(c)) prune(c);
    }

    static bool is_block(const std::string& tag) {
        static const std::set<std::string> more{"body", "center", "details", "summary", "dialog", "fieldset", "tbody", "thead", "tfoot"};
        return block_tags().count(tag) || more.count(tag);
    }
    bool holds_block(xmlNode* n) const {
        for (auto* c = n->children; c; c = c->next)
            if (!skipped(c) && tag_of(c) != "br" && (is_block(tag_of(c)) || holds_block(c))) return true;
        return false;
    }
    // Spaces at the edges stay outside the marks, or Markdown reads them as plain signs.
    static std::string marked(const std::string& text, const std::string& open, const std::string& close) {
        const auto core = py_strip(text);
        if (core.empty()) return text;
        const auto at = text.find(core);
        return text.substr(0, at) + open + core + close + text.substr(at + core.size());
    }
    std::string words(xmlNode* n) {
        tick();
        if (is_text(n)) return replace_all(replace_all(own_text(n), "\r", " "), "\n", " ");
        if (skipped(n)) return "";
        const auto tag = tag_of(n);
        if (tag == "br") return "\n";
        std::string out;
        for (auto* c = n->children; c; c = c->next) out += words(c);
        if (tag == "strong" || tag == "b") return marked(out, "**", "**");
        if (tag == "em" || tag == "i") return marked(out, "_", "_");
        if (tag == "code" || tag == "kbd" || tag == "tt") return marked(out, "`", "`");
        if (tag == "a" && rules.keep_links) {
            const auto href = py_strip(attr(n, "href"));
            const auto link = url_join(base, href);
            if (!href.empty() && href[0] != '#' && is_authored_http_url(link)) return marked(out, "[", "](" + link + ")");
        }
        return out;
    }
    static std::string lines(const std::string& text) {
        std::vector<std::string> kept;
        for (const auto& line : split(text, '\n')) if (auto c = collapse(line); !c.empty()) kept.push_back(std::move(c));
        return join(kept, "\n");
    }
    static std::string indented(const std::string& text, const std::string& first, const std::string& rest) {
        std::string out;
        for (const auto& line : split(text, '\n')) out += (out.empty() ? first : "\n" + (line.empty() ? std::string() : rest)) + line;
        return out;
    }
    std::string list(xmlNode* n) {
        const bool ordered = tag_of(n) == "ol";
        int number = 1;
        if (const auto start = attr(n, "start"); ordered && !start.empty() && start.size() < 9 && start.find_first_not_of("0123456789") == std::string::npos)
            number = std::stoi(start);
        std::vector<std::string> items;
        for (auto* c = n->children; c; c = c->next) {
            if (skipped(c)) continue;
            const auto text = join(blocks(c), "\n");
            if (text.empty()) continue;
            const auto mark = ordered ? std::to_string(number++) + ". " : std::string("- ");
            items.push_back(tag_of(c) == "li" ? indented(text, mark, std::string(mark.size(), ' ')) : indented(text, "  ", "  "));
        }
        return join(items, "\n");
    }
    void rows_of(xmlNode* n, std::vector<xmlNode*>& rows, bool& nested) const {
        for (auto* c = n->children; c; c = c->next) {
            if (skipped(c)) continue;
            const auto tag = tag_of(c);
            if (tag == "table") nested = true;
            if (tag == "tr") rows.push_back(c);
            rows_of(c, rows, nested);
        }
    }
    void table(xmlNode* n, std::vector<std::string>& out) {
        std::vector<xmlNode*> rows;
        bool nested = false;
        rows_of(n, rows, nested);
        for (auto* c = n->children; c; c = c->next)
            if (!skipped(c) && tag_of(c) == "caption") if (auto t = lines(words(c)); !t.empty()) out.push_back(std::move(t));
        std::vector<std::vector<std::string>> cells;
        size_t columns = 0;
        for (auto* row : rows) {
            std::vector<std::string> line;
            for (auto* c = row->children; c; c = c->next) {
                if (skipped(c) || (tag_of(c) != "td" && tag_of(c) != "th")) continue;
                if (nested) for (auto& block : blocks(c)) out.push_back(std::move(block));
                else line.push_back(replace_all(collapse(join(blocks(c), " ")), "|", "\\|"));
                const auto span = attr(c, "colspan");
                if (span.size() == 1 && span[0] > '1' && span[0] <= '9') line.resize(line.size() + static_cast<size_t>(span[0] - '1'));
            }
            if (std::any_of(line.begin(), line.end(), [](const auto& cell) { return !cell.empty(); })) cells.push_back(line);
            columns = std::max(columns, line.size());
        }
        if (nested || cells.empty()) return;  // a table that holds tables is a layout, not data
        if (columns < 2) {
            for (auto& row : cells) out.push_back(std::move(row.front()));
            return;
        }
        std::string text;
        for (size_t r = 0; r < cells.size(); ++r) {
            cells[r].resize(columns);
            text += (r ? "\n| " : "| ") + join(cells[r], " | ") + " |";
            if (!r) text += "\n|" + replace_all(std::string(columns, '-'), "-", " --- |");
        }
        out.push_back(std::move(text));
    }
    std::vector<std::string> blocks(xmlNode* n) { return blocks_from(n->children, false); }
    std::vector<std::string> blocks_from(xmlNode* first, bool alone) {
        std::vector<std::string> out;
        std::string run;
        const auto flush = [&] {
            if (auto text = lines(run); !text.empty()) out.push_back(std::move(text));
            run.clear();
        };
        for (auto* c = first; c; c = alone ? nullptr : c->next) {
            tick();
            const auto tag = tag_of(c);
            if (is_text(c) || (!skipped(c) && (tag == "br" || (!is_block(tag) && !holds_block(c))))) { run += words(c); continue; }
            if (skipped(c)) continue;
            flush();
            if (tag.size() == 2 && tag[0] == 'h' && tag[1] >= '1' && tag[1] <= '6') {
                if (const auto text = collapse(words(c)); !text.empty()) out.push_back(std::string(static_cast<size_t>(tag[1] - '0'), '#') + " " + text);
            } else if (tag == "ul" || tag == "ol") {
                if (auto text = list(c); !text.empty()) out.push_back(std::move(text));
            } else if (tag == "table") {
                table(c, out);
            } else if (tag == "blockquote") {
                if (const auto text = join(blocks(c), "\n\n"); !text.empty()) out.push_back(replace_all("> " + text, "\n", "\n> "));
            } else if (tag == "pre") {
                if (const auto text = text_content(c); !py_strip(text).empty()) out.push_back("```\n" + text + (ends_with(text, "\n") ? "```" : "\n```"));
            } else if (tag == "hr") {
                out.push_back("---");
            } else {
                for (auto& block : blocks(c)) out.push_back(std::move(block));
            }
        }
        flush();
        return out;
    }
    std::string markdown(const std::vector<xmlNode*>& elements) {
        std::vector<std::string> out;
        for (auto* n : elements) for (auto& block : blocks_from(n, true)) out.push_back(std::move(block));
        return join(out, "\n\n");
    }
};

}  // namespace

StrongText strong_text(const std::vector<xmlNode*>& elements, const StrongReader& rules, const std::set<std::string>& excluded,
                       const std::string& base_url) {
    const auto budget = std::chrono::duration_cast<std::chrono::steady_clock::duration>(std::chrono::duration<double>(rules.timeout_seconds));
    Strong reader{rules, excluded, base_url, std::chrono::steady_clock::now() + budget, {}, {}};
    StrongText out;
    try {
        out.unpruned = reader.markdown(elements);
        for (auto* n : elements) if (!reader.skipped(n)) { reader.measure(n); reader.prune(n); }
        out.text = reader.markdown(elements);
        if (std::chrono::steady_clock::now() > reader.deadline) throw TooSlow{};
    } catch (const TooSlow&) {
        out.text.clear();
        out.timed_out = true;
    }
    return out;
}

// ── a field found again ──

namespace {

// difflib.SequenceMatcher(None, a, b).ratio(), without its shortcut for long inputs.
template <typename T>
double ratio(const std::vector<T>& a, const std::vector<T>& b) {
    if (a.empty() && b.empty()) return 1;
    size_t matched = 0;
    std::vector<std::array<size_t, 4>> todo{{0, a.size(), 0, b.size()}};
    std::vector<size_t> run(b.size() + 1), next(b.size() + 1);
    while (!todo.empty()) {
        const auto [alo, ahi, blo, bhi] = todo.back();
        todo.pop_back();
        size_t ai = alo, bi = blo, size = 0;
        std::fill(run.begin(), run.end(), 0);
        for (size_t i = alo; i < ahi; ++i) {
            for (size_t j = blo; j < bhi; ++j) {
                next[j + 1] = a[i] == b[j] ? run[j] + 1 : 0;
                if (next[j + 1] > size) { size = next[j + 1]; ai = i + 1 - size; bi = j + 1 - size; }
            }
            next[blo] = 0;
            run.swap(next);
        }
        if (!size) continue;
        matched += size;
        todo.push_back({alo, ai, blo, bi});
        todo.push_back({ai + size, ahi, bi + size, bhi});
    }
    return 2.0 * static_cast<double>(matched) / static_cast<double>(a.size() + b.size());
}

constexpr size_t kCompared = 200;  // characters of a text that decide whether it is the same

double text_ratio(const std::string& a, const std::string& b) { return ratio(utf8_decode(a), utf8_decode(b)); }

std::vector<std::string> strings(const json::Value& print, const char* key) {
    std::vector<std::string> out;
    if (const auto* list = print.find(key)) for (const auto& one : list->as_array()) out.push_back(one.as_string());
    return out;
}

double attributes_ratio(const json::Value& a, const json::Value& b) {
    std::array<std::vector<std::string>, 4> sides;
    for (const auto& [k, v] : a.members()) { sides[0].push_back(k); sides[2].push_back(v.as_string()); }
    for (const auto& [k, v] : b.members()) { sides[1].push_back(k); sides[3].push_back(v.as_string()); }
    return 0.5 * ratio(sides[0], sides[1]) + 0.5 * ratio(sides[2], sides[3]);
}

json::Value attributes_of(xmlNode* n) {
    auto out = json::Value::object();
    for (auto* a = n->properties; a; a = a->next) {
        const std::string name = reinterpret_cast<const char*>(a->name);
        if (auto value = py_strip(attr(n, name.c_str())); !value.empty()) out.set(name, py_prefix(value, kCompared));
    }
    return out;
}

std::string leading_text(xmlNode* n) {
    std::string out;
    for (auto* c = n->children; c && c->type != XML_ELEMENT_NODE; c = c->next)
        if (c->type == XML_TEXT_NODE && c->content) out += reinterpret_cast<const char*>(c->content);
    return py_prefix(py_strip(out), kCompared);
}

std::string own_selectors(const Site& site) {
    const auto& x = site.extraction;
    json::Array rules;
    for (const auto* list : {&x.title, &x.published, &x.body, &x.author}) {
        auto one = json::Value::array();
        for (const auto& selector : *list) one.push(selector);
        rules.push_back(std::move(one));
    }
    return sha256_hex(json::dump(rules));
}

}  // namespace

SelectorHealth selector_health(State& state, const std::string& watch, const Site& site) {
    SelectorHealth health;
    const auto held = state.control_get("selector_health:" + watch, site.site_id);
    if (!held) return health;
    const auto value = json::parse(*held);
    if (value.str("selectors_sha256") != own_selectors(site)) return health;
    health.pages = static_cast<int>(value.integer("pages"));
    health.misses = static_cast<int>(value.integer("misses"));
    health.set_aside = value.find("set_aside")->as_bool();
    health.fields = strings(value, "fields");
    health.last_url = value.str("last_url");
    return health;
}

void save_selector_health(State& state, const std::string& watch, const Site& site, const SelectorHealth& health) {
    auto value = json::Value::object();
    value.set("selectors_sha256", own_selectors(site));
    value.set("pages", health.pages);
    value.set("misses", health.misses);
    value.set("set_aside", health.set_aside);
    auto fields = json::Value::array();
    for (const auto& field : health.fields) fields.push(field);
    value.set("fields", std::move(fields));
    value.set("last_url", health.last_url);
    state.control_set("selector_health:" + watch, site.site_id, json::dump(value));
}

void reset_selector_health(State& state, const std::string& watch, const Site& site) {
    state.control_erase("selector_health:" + watch, site.site_id);
}

json::Value fingerprint(xmlNode* n) {
    auto print = json::Value::object();
    print.set("tag", tag_of(n));
    print.set("attributes", attributes_of(n));
    print.set("text", leading_text(n));
    std::vector<std::string> path;
    for (auto* up = n; up && up->type == XML_ELEMENT_NODE; up = up->parent) path.push_back(tag_of(up));
    auto list = json::Value::array();
    for (auto it = path.rbegin(); it != path.rend(); ++it) list.push(*it);
    print.set("path", std::move(list));
    if (auto* parent = n->parent; parent && parent->type == XML_ELEMENT_NODE) {
        print.set("parent", tag_of(parent));
        print.set("parent_attributes", attributes_of(parent));
        print.set("parent_text", leading_text(parent));
        auto siblings = json::Value::array();
        for (auto* c = parent->children; c && siblings.size() < kCompared; c = c->next)
            if (c != n && c->type == XML_ELEMENT_NODE) siblings.push(tag_of(c));
        print.set("siblings", std::move(siblings));
    }
    return print;
}

double similarity(const json::Value& held, const json::Value& candidate) {
    double score = held.str("tag") == candidate.str("tag") ? 1 : 0;
    int checks = 1;
    const auto add = [&](double one) { score += one; ++checks; };
    if (!held.str("text").empty()) add(text_ratio(held.str("text"), candidate.str("text")));
    const auto &mine = *held.find("attributes"), &theirs = *candidate.find("attributes");
    add(attributes_ratio(mine, theirs));
    for (const char* name : {"class", "id", "href", "src"})
        if (mine.has(name)) add(text_ratio(mine.str(name), theirs.str(name)));
    add(ratio(strings(held, "path"), strings(candidate, "path")));
    if (held.has("parent") && candidate.has("parent")) {
        add(text_ratio(held.str("parent"), candidate.str("parent")));
        add(attributes_ratio(*held.find("parent_attributes"), *candidate.find("parent_attributes")));
        if (!held.str("parent_text").empty()) add(text_ratio(held.str("parent_text"), candidate.str("parent_text")));
    }
    if (const auto siblings = strings(held, "siblings"); !siblings.empty()) add(ratio(siblings, strings(candidate, "siblings")));
    return 100 * score / checks;
}

xmlNode* find_again(xmlNode* root, const json::Value& held, int min_percent) {
    xmlNode* best = nullptr;
    double highest = 0;
    int left = 20000;  // elements looked at
    std::vector<xmlNode*> todo;
    if (root) todo.push_back(root);
    while (!todo.empty() && left > 0) {
        auto* n = todo.back();
        todo.pop_back();
        if (n->type == XML_ELEMENT_NODE && n != root) {
            --left;
            const auto score = similarity(held, fingerprint(n));
            if (score > highest) { highest = score; best = n; }
        }
        for (auto* c = n->last; c; c = c->prev) if (c->type == XML_ELEMENT_NODE) todo.push_back(c);
    }
    return highest >= min_percent ? best : nullptr;
}

}  // namespace ghn
