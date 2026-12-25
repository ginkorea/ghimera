#include "doc_tree.hpp"

#include <algorithm>
#include <set>

#include "chars.hpp"
#include "record_json.hpp"
#include "rx.hpp"
#include "url.hpp"
#include "util.hpp"

namespace ghn::docs {

using ai::fields;

void Box::add(const Box& other) {
    left = std::min(left, other.left);
    top = std::min(top, other.top);
    right = std::max(right, other.right);
    bottom = std::max(bottom, other.bottom);
}

double Box::overlap(const Box& other) const {
    return Box{std::max(left, other.left), std::max(top, other.top), std::min(right, other.right), std::min(bottom, other.bottom)}.area();
}

namespace {

bool furniture(Part part) { return part == Part::page_header || part == Part::page_footer; }
bool textual(const Item& item) { return item.part != Part::table && item.part != Part::picture; }

std::string cell_text(const Cell& cell) { return replace_all(collapse(cell.text), "|", "\\|"); }

std::string table_text(const Item& table) {
    std::vector<std::vector<std::string>> grid(static_cast<size_t>(table.rows), std::vector<std::string>(static_cast<size_t>(table.columns)));
    for (const auto& cell : table.cells) grid.at(static_cast<size_t>(cell.row)).at(static_cast<size_t>(cell.column)) = cell_text(cell);
    std::string out;
    for (size_t row = 0; row < grid.size(); ++row) {
        out += (row ? "\n| " : "| ") + join(grid[row], " | ") + " |";
        if (!row) out += "\n|" + [&] { std::string rule; for (int c = 0; c < table.columns; ++c) rule += "---|"; return rule; }();
    }
    return out;
}

std::string linked(const std::string& text, const std::string& link) {
    return link.empty() ? text : "[" + text + "](" + link + ")";
}

std::string line_text(const Item& item) {
    if (item.words.empty()) return linked(item.text, item.link);
    std::string out;
    for (const auto& one : item.words) out += linked(one.text, one.link);
    return out;
}

std::string label(Part part) {
    switch (part) {
        case Part::title: return "title";
        case Part::heading: return "section_header";
        case Part::list_item: return "list_item";
        case Part::caption: return "caption";
        case Part::footnote: return "footnote";
        case Part::page_header: return "page_header";
        case Part::page_footer: return "page_footer";
        default: return "text";
    }
}

json::Value ref(const std::string& to) { return fields({{"cref", to}}); }

json::Value box_json(const Box& box) {
    return fields({{"l", box.left}, {"t", box.top}, {"r", box.right}, {"b", box.bottom}, {"coord_origin", "TOPLEFT"}});
}

class Layout {
public:
    Layout(const Tree& tree, const std::string& source_sha256) : tree_(tree) {
        name_ = source_sha256;
        for (size_t i = 0; i < tree.items.size(); ++i)
            for (const auto caption : tree.items[i].captions) owner_[caption] = i;
        for (size_t i = 0; i < tree.items.size(); ++i) {
            const auto& item = tree.items[i];
            if (item.part != Part::list_item) lists_.clear();
            if (!textual(item) && !refs_.count(i)) reserve(i);
            if (textual(item)) text_item(i);
            else if (item.part == Part::table) table(i);
            else picture(i);
        }
    }

    std::string json() const {
        const auto extension = tree_.media_type == "application/pdf" ? ".pdf" : ".docx";
        auto pages = json::Value::object();
        for (const auto& [number, size] : tree_.pages)
            pages.set(std::to_string(number), fields({{"size", fields({{"width", size.first}, {"height", size.second}})}, {"image", {}}, {"page_no", number}}));
        const auto root = [](const char* self, const char* layer, json::Array children) {
            return fields({{"self_ref", self}, {"parent", {}}, {"children", std::move(children)}, {"content_layer", layer}, {"meta", {}}, {"name", "_root_"}, {"label", "unspecified"}});
        };
        return json::dump(fields({{"schema_name", "DoclingDocument"}, {"version", "1.10.0"}, {"name", name_},
                                  // The format keeps 64 bits of the source's digest; the whole one is in document_parse.
                                  {"origin", fields({{"mimetype", tree_.media_type}, {"binary_hash", static_cast<long long>(std::stoull(name_.substr(0, 15), nullptr, 16))}, {"filename", name_ + extension}, {"uri", {}}})},
                                  {"furniture", root("#/furniture", "furniture", {})}, {"body", root("#/body", "body", body_)}, {"groups", groups_}, {"texts", texts_},
                                  {"pictures", pictures_}, {"tables", tables_}, {"key_value_items", json::Array{}}, {"form_items", json::Array{}}, {"pages", pages}}));
    }

    struct Observed { size_t index; std::string link, words; };
    std::vector<Observed> links;

private:
    void reserve(size_t i) {
        refs_[i] = tree_.items[i].part == Part::table ? "#/tables/" + std::to_string(tables_reserved_++) : "#/pictures/" + std::to_string(pictures_reserved_++);
    }

    json::Value provenance(const Item& item) const {
        auto out = json::Value::array();
        if (item.page) out.push(fields({{"page_no", item.page}, {"bbox", box_json(item.box)}, {"charspan", json::Array{0, static_cast<long long>(py_len(item.text))}}}));
        return out;
    }

    std::string add_text(const Item& item, const Words& words, const std::string& parent, const json::Value& prov, bool formatted) {
        const auto self = "#/texts/" + std::to_string(texts_.size());
        auto one = fields({{"self_ref", self}, {"parent", ref(parent)}, {"children", json::Array{}}, {"content_layer", furniture(item.part) ? "furniture" : "body"}, {"meta", {}},
                           {"label", label(item.part)}, {"prov", prov}, {"orig", words.text}, {"text", words.text},
                           {"formatting", formatted ? fields({{"bold", words.bold}, {"italic", words.italic}, {"underline", false}, {"strikethrough", false}, {"script", "baseline"}}) : json::Value()},
                           {"hyperlink", {}}});
        if (!words.link.empty()) {
            links.push_back({texts_.size(), words.link, words.text});
            one.set("hyperlink", words.link);
        }
        texts_.push_back(std::move(one));
        return self;
    }

    std::string add_group(const std::string& name, const std::string& parent) {
        const auto self = "#/groups/" + std::to_string(groups_.size());
        groups_.push_back(fields({{"self_ref", self}, {"parent", ref(parent)}, {"children", json::Array{}}, {"content_layer", "body"}, {"meta", {}},
                                  {"name", name == "inline" ? "group" : name}, {"label", name}}));
        return self;
    }

    void child(const std::string& parent, const std::string& self) {
        if (parent == "#/body") return body_.push_back(ref(self));
        const auto slash = parent.rfind('/');
        const auto index = static_cast<size_t>(std::stoull(parent.substr(slash + 1)));
        const auto kind = parent.substr(2, slash - 2);
        // A picture or table names its captions itself, which may stand before it on the page.
        if (kind == "pictures" || kind == "tables") return;
        (kind == "groups" ? groups_ : texts_).at(index).find("children")->push(ref(self));
    }

    void text_item(size_t i) {
        const auto& item = tree_.items[i];
        std::string parent = "#/body";
        if (const auto owner = owner_.find(i); owner != owner_.end()) {
            if (!refs_.count(owner->second)) reserve(owner->second);
            parent = refs_[owner->second];
        }
        if (item.part == Part::list_item) {
            const auto depth = static_cast<size_t>(std::max(0, item.level));
            if (lists_.size() > depth + 1) lists_.resize(depth + 1);
            while (lists_.size() < depth + 1) {
                const auto above = lists_.empty() ? "#/body" : lists_.back();
                lists_.push_back(add_group("list", above));
                child(above, lists_.back());
            }
            parent = lists_.back();
        }
        const auto more = [&](json::Value& one) {
            if (item.part == Part::heading) one.set("level", std::clamp(item.level, 1, 100));
            if (item.part == Part::list_item) {
                one.set("enumerated", item.ordered);
                one.set("marker", item.marker);
            }
        };
        if (item.words.size() > 1) {
            std::string holder;
            if (item.part == Part::text) {
                holder = add_group("inline", parent);
            } else {
                holder = add_text(item, {item.text, false, false, ""}, parent, provenance(item), false);
                more(texts_.back());
            }
            child(parent, holder);
            Item plain;
            for (const auto& words : item.words)
                if (const auto text = py_strip(words.text); !text.empty()) child(holder, add_text(plain, {text, words.bold, words.italic, words.link}, holder, json::Value::array(), true));
            refs_[i] = holder;
            return;
        }
        const auto words = item.words.empty() ? Words{item.text, false, false, item.link} : item.words.front();
        const auto self = add_text(item, words, parent, provenance(item), !item.words.empty());
        more(texts_.back());
        child(parent, self);
        refs_[i] = self;
    }

    json::Array captions(const Item& item) const {
        json::Array out;
        for (const auto one : item.captions) if (const auto found = refs_.find(one); found != refs_.end()) out.push_back(ref(found->second));
        return out;
    }

    json::Value floating(size_t i, const char* kind) {
        const auto& item = tree_.items[i];
        for (const auto one : item.captions) if (!refs_.count(one)) late_.push_back({i, one});
        child("#/body", refs_[i]);
        return fields({{"self_ref", refs_[i]}, {"parent", ref("#/body")}, {"children", captions(item)}, {"content_layer", "body"}, {"meta", {}}, {"label", kind}, {"prov", provenance(item)},
                       {"captions", captions(item)}, {"references", json::Array{}}, {"footnotes", json::Array{}}, {"image", {}}});
    }

    void picture(size_t i) {
        auto one = floating(i, "picture");
        one.set("annotations", json::Array{});
        place(pictures_, i, std::move(one));
    }

    void table(size_t i) {
        const auto& item = tree_.items[i];
        json::Array cells;
        for (const auto& c : item.cells)
            cells.push_back(fields({{"bbox", c.box.area() > 0 ? box_json(c.box) : json::Value()}, {"row_span", c.rows}, {"col_span", c.columns}, {"start_row_offset_idx", c.row}, {"end_row_offset_idx", c.row + c.rows},
                                    {"start_col_offset_idx", c.column}, {"end_col_offset_idx", c.column + c.columns}, {"text", c.text}, {"column_header", c.header}, {"row_header", false},
                                    {"row_section", false}, {"fillable", false}}));
        auto one = floating(i, "table");
        one.set("data", fields({{"table_cells", cells}, {"num_rows", item.rows}, {"num_cols", item.columns}, {"orientation", "rot_0"}}));
        one.set("annotations", json::Array{});
        place(tables_, i, std::move(one));
    }

    // A caption that stands before its picture claimed the picture's place in the list already.
    void place(json::Array& list, size_t i, json::Value one) {
        const auto at = static_cast<size_t>(std::stoull(refs_[i].substr(refs_[i].rfind('/') + 1)));
        if (list.size() <= at) list.resize(at + 1);
        list[at] = std::move(one);
    }

public:
    void settle() {  // captions that stand after their picture
        for (const auto& [i, _] : late_) {
            const auto& self = refs_[i];
            auto& list = tree_.items[i].part == Part::table ? tables_ : pictures_;
            auto& one = list.at(static_cast<size_t>(std::stoull(self.substr(self.rfind('/') + 1))));
            one.set("captions", captions(tree_.items[i]));
            one.set("children", captions(tree_.items[i]));
        }
    }

private:
    const Tree& tree_;
    std::string name_;
    json::Array body_, groups_, texts_, pictures_, tables_;
    std::map<size_t, std::string> refs_;
    std::map<size_t, size_t> owner_;
    std::vector<std::pair<size_t, size_t>> late_;
    std::vector<std::string> lists_;
    size_t tables_reserved_ = 0, pictures_reserved_ = 0;
};

}  // namespace

std::string markdown(const Tree& tree) {
    std::string out;
    bool in_list = false;
    for (const auto& item : tree.items) {
        if (furniture(item.part) || item.part == Part::picture) continue;
        auto text = item.part == Part::table ? table_text(item) : line_text(item);
        if (py_strip(text).empty()) continue;
        if (item.part == Part::title) text = "# " + collapse(text);
        if (item.part == Part::heading) text = std::string(static_cast<size_t>(std::clamp(item.level, 1, 5)) + 1, '#') + " " + collapse(text);
        const bool list = item.part == Part::list_item;
        if (list) text = std::string(static_cast<size_t>(std::max(0, item.level)) * 4, ' ') + (item.ordered && !item.marker.empty() ? item.marker : "-") + " " + text;
        if (!out.empty()) out += list && in_list ? "\n" : "\n\n";
        out += text;
        in_list = list;
    }
    return py_strip(out);
}

Reading finish(const Tree& tree, const std::string& source_sha256, const std::string& base_url, long long max_text_chars, long long max_links) {
    Reading out;
    out.text = markdown(tree);
    const Chars text(out.text);
    if (out.text.empty()) throw DocumentError("the document holds no text");
    if (static_cast<long long>(text.size()) > max_text_chars) throw DocumentError("the document's text is over max_text_chars");
    for (const auto& item : tree.items) {
        if (!textual(item) || furniture(item.part) || collapse(item.text).empty()) continue;
        const bool heading = item.part == Part::title || item.part == Part::heading;
        if (out.title.empty() || heading) out.title = collapse(item.text);
        if (heading) { out.titled = true; break; }
    }
    if (out.title.empty()) throw DocumentError("the document holds no text outside its tables");
    out.pages = static_cast<int>(tree.pages.size());
    out.tables = static_cast<int>(std::count_if(tree.items.begin(), tree.items.end(), [](const auto& item) { return item.part == Part::table; }));
    Layout layout(tree, source_sha256);
    layout.settle();
    out.layout = layout.json();

    std::set<std::string> seen;
    const auto add = [&](const std::string& observed, const std::string& words, auto&& record) {
        const auto url = url_defrag(url_join(base_url, observed));
        if (!is_authored_http_url(url) || !seen.insert(url).second) return;
        if (static_cast<long long>(out.links.size()) >= max_links) { ++out.omitted_links; return; }
        out.links.push_back({url, words, record(url)});
    };
    static const Regex written(R"(https?://[^\s<>\[\]`]+)");
    for (const auto& match : written.finditer(out.text)) {
        auto observed = match.group(0);
        observed.erase(observed.find_last_not_of(".,;:)") + 1);
        const auto start = text.character(match.start);
        add(observed, "document reference", [&](const std::string& url) {
            return fields({{"schema", "chimera.document-reference/1"}, {"target_url", url}, {"anchor", "document reference"}, {"kind", "native_url"},
                           {"span", fields({{"start", start}, {"end", start + py_len(observed)}, {"quote", observed}})}, {"layout_index", {}}, {"observed_url", {}}, {"base_url", base_url}});
        });
    }
    for (const auto& one : layout.links)
        add(one.link, one.words, [&](const std::string& url) {
            return fields({{"schema", "chimera.document-reference/1"}, {"target_url", url}, {"anchor", one.words}, {"kind", "docling_hyperlink"}, {"span", {}},
                           {"layout_index", one.index}, {"observed_url", one.link}, {"base_url", base_url}});
        });
    return out;
}

}  // namespace ghn::docs
