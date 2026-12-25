#include "docx.hpp"

#include <algorithm>
#include <functional>
#include <memory>
#include <optional>
#include <set>

#include <libxml/parser.h>
#include <libxml/tree.h>

#include "util.hpp"
#include "zip_bytes.hpp"

namespace ghn::docs {
namespace {

using Files = std::map<std::string, std::string>;

bool odd_path(const std::string& name) {
    if (name.empty() || name.front() == '/' || name.find('\\') != std::string::npos || name.find('\0') != std::string::npos) return true;
    const auto parts = split(name, '/');
    return std::find(parts.begin(), parts.end(), "..") != parts.end();
}

// Checks every entry of the archive and returns its XML.
Files open_archive(const std::string& bytes, const ArchiveLimits& limits) {
    ZipBytes input{bytes};
    const auto archive = open_zip(input);
    ZipInfo info{};
    if (!archive || unzGetGlobalInfo64(archive.get(), &info) != UNZ_OK) throw DocumentError("the file is no Word document: not a ZIP archive");
    if (info.number_entry > static_cast<ZPOS64_T>(limits.entries)) throw DocumentError("the Word file holds more than max_archive_entries files");
    Files files;
    std::set<std::string> names;
    unsigned long long total = 0;
    for (ZPOS64_T i = 0; i < info.number_entry; ++i) {
        ZipEntry entry{};
        if ((i ? unzGoToNextFile(archive.get()) : unzGoToFirstFile(archive.get())) != UNZ_OK ||
            unzGetCurrentFileInfo64(archive.get(), &entry, nullptr, 0, nullptr, 0, nullptr, 0) != UNZ_OK || entry.size_filename > 4096)
            throw DocumentError("the Word file's archive is damaged");
        std::string name(entry.size_filename, '\0');
        unzGetCurrentFileInfo64(archive.get(), &entry, name.data(), name.size(), nullptr, 0, nullptr, 0);
        total += entry.uncompressed_size;
        if (odd_path(name) || !names.insert(name).second) throw DocumentError("the Word file names a file inside it in an unsafe way");
        if (entry.flag & 1) throw DocumentError("the Word file is encrypted");
        if (((entry.external_fa >> 16) & 0170000) == 0120000) throw DocumentError("the Word file holds a link");
        if (entry.uncompressed_size > static_cast<ZPOS64_T>(limits.expanded_bytes) || total > static_cast<unsigned long long>(limits.expanded_bytes))
            throw DocumentError("the Word file unpacks to more than max_expanded_bytes");
        if (static_cast<double>(entry.uncompressed_size) > static_cast<double>(std::max<ZPOS64_T>(1, entry.compressed_size)) * limits.compression_ratio)
            throw DocumentError("the Word file is packed tighter than max_compression_ratio");
        if (!ends_with(name, ".xml") && !ends_with(name, ".rels")) continue;
        std::string data(entry.uncompressed_size, '\0');
        if (unzOpenCurrentFile(archive.get()) != UNZ_OK) throw DocumentError("the Word file's archive is damaged");
        size_t got = 0;
        for (int n = 1; n > 0 && got < data.size(); got += static_cast<size_t>(std::max(n, 0)))
            n = unzReadCurrentFile(archive.get(), data.data() + got, static_cast<unsigned>(std::min<size_t>(data.size() - got, 1 << 20)));
        char more;
        if (got != data.size() || unzReadCurrentFile(archive.get(), &more, 1) != 0 || unzCloseCurrentFile(archive.get()) != UNZ_OK)
            throw DocumentError("the Word file's archive is damaged");
        const auto upper = [&] { auto s = data; std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return c >= 'a' && c <= 'z' ? static_cast<char>(c - 32) : static_cast<char>(c); }); return s; }();
        // UTF-16 text hides both words from a search of the bytes.
        if (upper.find("<!DOCTYPE") != std::string::npos || upper.find("<!ENTITY") != std::string::npos || upper.starts_with("\xFF\xFE") || upper.starts_with("\xFE\xFF") ||
            upper.find('\0') != std::string::npos)
            throw DocumentError("the Word file's XML declares a DTD or an entity, or is not UTF-8");
        files.emplace(name, std::move(data));
    }
    if (!names.contains("[Content_Types].xml") || !files.contains("word/document.xml")) throw DocumentError("the file is no Word document: it has no word/document.xml");
    return files;
}

using Xml = std::unique_ptr<xmlDoc, decltype(&xmlFreeDoc)>;

Xml parse(const Files& files, const std::string& name) {
    const auto found = files.find(name);
    if (found == files.end()) return {nullptr, xmlFreeDoc};
    Xml doc(xmlReadMemory(found->second.data(), static_cast<int>(found->second.size()), nullptr, nullptr, XML_PARSE_NONET | XML_PARSE_NOERROR | XML_PARSE_NOWARNING), xmlFreeDoc);
    if (!doc) throw DocumentError("the Word file's " + name + " is not well-formed XML");
    return doc;
}

bool is(const xmlNode* node, const char* name) { return node->type == XML_ELEMENT_NODE && !xmlStrcmp(node->name, BAD_CAST name); }

std::string attribute(const xmlNode* node, const char* name) {  // by local name: w:val, r:id
    if (node) for (auto* a = node->properties; a; a = a->next)
        if (!xmlStrcmp(a->name, BAD_CAST name)) {
            xmlChar* value = xmlNodeListGetString(node->doc, a->children, 1);
            std::string out = value ? reinterpret_cast<char*>(value) : "";
            xmlFree(value);
            return out;
        }
    return "";
}

xmlNode* child(const xmlNode* node, const char* name) {
    if (node) for (auto* c = node->children; c; c = c->next) if (is(c, name)) return c;
    return nullptr;
}

std::string value_of(const xmlNode* node, const char* name) { return attribute(child(node, name), "val"); }
int number(const std::string& text, int fallback) {
    if (text.empty() || text.size() > 6 || text.find_first_not_of("0123456789") != std::string::npos) return fallback;
    return std::stoi(text);
}
bool on(const xmlNode* properties, const char* name) {
    const auto* node = child(properties, name);
    const auto value = attribute(node, "val");
    return node && value != "0" && value != "false" && value != "off" && value != "none";
}

struct Style {
    std::string name, based_on, list;
    std::optional<int> outline;
    int depth = 0;
    bool bold = false, italic = false;
};

struct Level { std::string format, pattern; int start = 1; };

class Reader {
public:
    explicit Reader(const Files& files) : files_(files) {
        read_styles();
        read_numbering();
    }

    Tree read() {
        tree_.media_type = kDocxType;
        const auto document = parse(files_, "word/document.xml");
        links_ = targets("word/_rels/document.xml.rels");
        blocks(child(xmlDocGetRootElement(document.get()), "body"));
        for (const auto& [file, part] : {std::pair{"footnotes", Part::footnote}, {"endnotes", Part::footnote}}) notes(file, part);
        for (const auto& [name, _] : files_)
            for (const auto& [prefix, part] : {std::pair{"word/header", Part::page_header}, {"word/footer", Part::page_footer}})
                if (starts_with(name, prefix) && ends_with(name, ".xml")) margin(name, part);
        return std::move(tree_);
    }

private:
    std::map<std::string, std::string> targets(const std::string& name) const {
        std::map<std::string, std::string> out;
        const auto doc = parse(files_, name);
        if (doc) for (auto* r = xmlDocGetRootElement(doc.get())->children; r; r = r->next)
            if (is(r, "Relationship") && attribute(r, "TargetMode") == "External" && ends_with(attribute(r, "Type"), "/hyperlink")) out[attribute(r, "Id")] = attribute(r, "Target");
        return out;
    }

    void read_styles() {
        const auto doc = parse(files_, "word/styles.xml");
        if (!doc) return;
        for (auto* s = xmlDocGetRootElement(doc.get())->children; s; s = s->next) {
            if (!is(s, "style")) continue;
            Style style;
            style.name = ascii_lower(value_of(s, "name"));
            style.based_on = value_of(s, "basedOn");
            const auto* paragraph = child(s, "pPr");
            if (const auto level = value_of(paragraph, "outlineLvl"); !level.empty()) style.outline = number(level, 9);
            if (const auto* list = child(paragraph, "numPr")) {
                style.list = value_of(list, "numId");
                style.depth = number(value_of(list, "ilvl"), 0);
            }
            style.bold = on(child(s, "rPr"), "b");
            style.italic = on(child(s, "rPr"), "i");
            styles_[attribute(s, "styleId")] = std::move(style);
        }
    }

    void read_numbering() {
        const auto doc = parse(files_, "word/numbering.xml");
        if (!doc) return;
        std::map<std::string, std::map<int, Level>> abstract;
        const auto levels = [](const xmlNode* node, std::map<int, Level> known) {
            for (auto* l = node->children; l; l = l->next) {
                const auto* one = is(l, "lvlOverride") && child(l, "lvl") ? child(l, "lvl") : l;
                if (!is(l, "lvl") && !is(l, "lvlOverride")) continue;
                auto& level = known[number(attribute(l, "ilvl"), 0)];
                if (is(one, "lvl")) level = {value_of(one, "numFmt"), value_of(one, "lvlText"), number(value_of(one, "start"), 1)};
                if (const auto start = value_of(l, "startOverride"); !start.empty()) level.start = number(start, 1);
            }
            return known;
        };
        for (auto* n = xmlDocGetRootElement(doc.get())->children; n; n = n->next)
            if (is(n, "abstractNum")) abstract[attribute(n, "abstractNumId")] = levels(n, {});
        for (auto* n = xmlDocGetRootElement(doc.get())->children; n; n = n->next)
            if (is(n, "num")) lists_[attribute(n, "numId")] = levels(n, abstract[value_of(n, "abstractNumId")]);
    }

    // The style and those it is based on, nearest first.
    std::vector<const Style*> chain(std::string id) const {
        std::vector<const Style*> out;
        for (int i = 0; i < 20; ++i) {
            const auto found = styles_.find(id);
            if (found == styles_.end()) break;
            out.push_back(&found->second);
            id = found->second.based_on;
        }
        return out;
    }

    void add(std::vector<Words>& out, std::string text, bool bold, bool italic, const std::string& link) const {
        if (text.empty()) return;
        if (!out.empty() && out.back().link == link && (py_strip(text).empty() || py_strip(out.back().text).empty() || (out.back().bold == bold && out.back().italic == italic))) {
            if (py_strip(out.back().text).empty()) { out.back().bold = bold; out.back().italic = italic; }
            out.back().text += text;
        } else {
            out.push_back({std::move(text), bold, italic, link});
        }
    }

    // Text of a paragraph's runs. Deleted text is left out; a field's code only gives its address.
    void runs(const xmlNode* node, std::vector<Words>& out, const std::string& link, std::vector<const xmlNode*>& boxes, bool styled_bold, bool styled_italic) {
        for (auto* c = node ? node->children : nullptr; c; c = c->next) {
            if (c->type != XML_ELEMENT_NODE) continue;
            if (is(c, "r")) {
                const auto* style = child(c, "rPr");
                bool bold = styled_bold || on(style, "b"), italic = styled_italic || on(style, "i");
                if (child(style, "b") && !on(style, "b")) bold = false;
                for (const auto* s : chain(value_of(style, "rStyle"))) { bold |= s->bold; italic |= s->italic; }
                if (on(style, "vanish")) continue;
                for (auto* t = c->children; t; t = t->next) {
                    if (t->type != XML_ELEMENT_NODE) continue;
                    if (is(t, "fldChar")) {
                        const auto kind = attribute(t, "fldCharType");
                        if (kind == "begin") fields_.push_back({});
                        else if (!fields_.empty() && kind == "separate") fields_.back().shown = true;
                        else if (!fields_.empty() && kind == "end") fields_.pop_back();
                    } else if (is(t, "instrText")) {
                        if (!fields_.empty()) fields_.back().code += content(t);
                    } else if (!fields_.empty() && !fields_.back().shown) {
                        continue;
                    } else if (is(t, "t")) {
                        add(out, content(t), bold, italic, link.empty() ? field_link() : link);
                    } else if (is(t, "tab")) {
                        add(out, "\t", bold, italic, link);
                    } else if (is(t, "br") || is(t, "cr")) {
                        add(out, "\n", bold, italic, link);
                    } else if (is(t, "noBreakHyphen")) {
                        add(out, "-", bold, italic, link);
                    } else {
                        drawings(t, boxes);
                    }
                }
            } else if (is(c, "hyperlink")) {
                const auto found = links_.find(attribute(c, "id"));
                runs(c, out, found == links_.end() ? link : found->second, boxes, styled_bold, styled_italic);
            } else if (is(c, "fldSimple")) {
                const auto target = hyperlink(attribute(c, "instr"));
                runs(c, out, target.empty() ? link : target, boxes, styled_bold, styled_italic);
            } else if (is(c, "oMath") || is(c, "oMathPara")) {
                std::string formula;
                every(c, "t", [&](const xmlNode* t) { formula += content(t); });
                add(out, formula, styled_bold, styled_italic, link);
            } else if (!is(c, "del") && !is(c, "moveFrom") && !is(c, "pPr")) {
                runs(c, out, link, boxes, styled_bold, styled_italic);
            }
        }
    }

    static std::string content(const xmlNode* node) {
        xmlChar* text = xmlNodeGetContent(node);
        std::string out = text ? reinterpret_cast<char*>(text) : "";
        xmlFree(text);
        return out;
    }

    static void every(const xmlNode* node, const char* name, const std::function<void(const xmlNode*)>& take) {
        for (auto* c = node ? node->children : nullptr; c; c = c->next) {
            if (is(c, name)) take(c);
            else if (c->type == XML_ELEMENT_NODE) every(c, name, take);
        }
    }

    static std::string hyperlink(const std::string& code) {
        const auto at = code.find("HYPERLINK");
        if (at == std::string::npos) return "";
        const auto open = code.find('"', at);
        const auto close = open == std::string::npos ? open : code.find('"', open + 1);
        const auto gap = open == std::string::npos ? std::string() : code.substr(at + 9, open - at - 9);
        return close == std::string::npos || gap.find("\\l") != std::string::npos ? "" : code.substr(open + 1, close - open - 1);
    }

    std::string field_link() const {
        for (const auto& field : fields_) if (const auto target = hyperlink(field.code); !target.empty()) return target;
        return "";
    }

    // Pictures, and the text boxes that hold paragraphs of their own. A drawing is often written twice,
    // for new and old readers: only the first form is read.
    void drawings(const xmlNode* node, std::vector<const xmlNode*>& boxes) {
        if (is(node, "AlternateContent")) node = child(node, "Choice") ? child(node, "Choice") : node;
        if (is(node, "txbxContent")) { boxes.push_back(node); return; }
        if (is(node, "docPr")) described_ = attribute(node, "descr").empty() ? attribute(node, "title") : attribute(node, "descr");
        if (is(node, "blip") || is(node, "imagedata")) { pictures_.push_back(std::exchange(described_, {})); return; }
        for (auto* c = node->children; c; c = c->next) if (c->type == XML_ELEMENT_NODE) drawings(c, boxes);
    }

    void paragraph(const xmlNode* node) {
        const auto* properties = child(node, "pPr");
        const auto styles = chain(value_of(properties, "pStyle"));
        std::vector<Words> words;
        std::vector<const xmlNode*> boxes;
        runs(node, words, "", boxes, false, false);
        Item item;
        for (const auto& one : words) item.text += one.text;
        item.text = py_strip(item.text);

        int outline = number(value_of(properties, "outlineLvl"), 9);
        bool title = false, caption = false;
        std::string list;
        int depth = 0;
        for (const auto* style : styles) {
            title |= style->name == "title";
            caption |= style->name == "caption";
            if (outline > 8 && style->outline) outline = *style->outline;
            if (outline > 8 && starts_with(style->name, "heading ")) outline = number(style->name.substr(8), 10) - 1;
            if (list.empty() && !style->list.empty()) { list = style->list; depth = style->depth; }
        }
        if (const auto* own = child(properties, "numPr")) {
            list = value_of(own, "numId");
            depth = number(value_of(own, "ilvl"), depth);
        }
        const auto marked = marker(list, depth);
        if (!item.text.empty()) {
            if (title) item.part = Part::title;
            else if (outline >= 0 && outline <= 8) { item.part = Part::heading; item.level = outline + 1; }
            else if (caption) item.part = Part::caption;
            else if (marked) { item.part = Part::list_item; item.level = depth; item.ordered = marked->ordered; item.marker = marked->text; }
            const bool rich = std::any_of(words.begin(), words.end(), [](const auto& one) { return one.bold || one.italic || !one.link.empty(); });
            if (rich && (words.size() > 1 || !words.front().link.empty()) && item.part != Part::title && item.part != Part::heading) item.words = trimmed(std::move(words));
            if (item.words.size() == 1) item.link = item.words.front().link;
            tree_.items.push_back(std::move(item));
        }
        for (auto& described : std::exchange(pictures_, {})) {
            Item picture;
            picture.part = Part::picture;
            picture.text = std::move(described);
            tree_.items.push_back(std::move(picture));
        }
        for (const auto* box : boxes) blocks(box);
    }

    static std::vector<Words> trimmed(std::vector<Words> words) {
        while (!words.empty() && py_strip(words.front().text).empty()) words.erase(words.begin());
        while (!words.empty() && py_strip(words.back().text).empty()) words.pop_back();
        if (!words.empty()) {
            auto& first = words.front().text;
            first = first.substr(first.find(py_strip(first)));
            auto& last = words.back().text;
            last = last.substr(0, last.rfind(py_strip(last)) + py_strip(last).size());
        }
        return words;
    }

    struct Marker { bool ordered; std::string text; };
    std::optional<Marker> marker(const std::string& list, int depth) {
        const auto found = lists_.find(list);
        if (list.empty() || list == "0" || found == lists_.end()) return std::nullopt;
        const auto level = found->second.find(depth);
        if (level == found->second.end() || level->second.format == "none") return std::nullopt;
        if (level->second.format == "bullet") return Marker{false, ""};
        auto& counts = counters_[list];
        counts.erase(counts.upper_bound(depth), counts.end());
        for (int above = 0; above < depth; ++above)
            if (const auto l = found->second.find(above); l != found->second.end()) counts.emplace(above, l->second.start);
        const auto [at, first] = counts.emplace(depth, level->second.start);
        if (!first) ++at->second;
        std::string text;
        const auto& pattern = level->second.pattern;
        for (size_t i = 0; i < pattern.size(); ++i) {
            if (pattern[i] == '%' && i + 1 < pattern.size() && pattern[i + 1] >= '1' && pattern[i + 1] <= '9') {
                const int which = pattern[++i] - '1';
                const auto l = found->second.find(which);
                const auto n = counts.find(which);
                text += counted(l == found->second.end() ? "decimal" : l->second.format, n == counts.end() ? 1 : n->second);
            } else text += pattern[i];
        }
        return Marker{true, text.empty() ? std::to_string(at->second) + "." : text};
    }

    static std::string counted(const std::string& format, int n) {
        if ((format == "lowerLetter" || format == "upperLetter") && n > 0) return std::string(static_cast<size_t>((n - 1) / 26 + 1), static_cast<char>((format == "lowerLetter" ? 'a' : 'A') + (n - 1) % 26));
        if ((format == "lowerRoman" || format == "upperRoman") && n > 0 && n < 4000) {
            std::string out;
            for (const auto& [value, letters] : {std::pair{1000, "m"}, {900, "cm"}, {500, "d"}, {400, "cd"}, {100, "c"}, {90, "xc"}, {50, "l"}, {40, "xl"}, {10, "x"}, {9, "ix"}, {5, "v"}, {4, "iv"}, {1, "i"}})
                for (; n >= value; n -= value) out += letters;
            if (format == "upperRoman") std::transform(out.begin(), out.end(), out.begin(), [](char c) { return static_cast<char>(c - 32); });
            return out;
        }
        static const char* digits[] = {"〇", "一", "二", "三", "四", "五", "六", "七", "八", "九"};
        if ((format.find("hinese") != std::string::npos || format.find("deograph") != std::string::npos || format == "japaneseCounting") && n > 0 && n < 100)
            return (n >= 20 ? digits[n / 10] : std::string()) + (n >= 10 ? "十" : "") + (n % 10 ? digits[n % 10] : "");
        return std::to_string(n);
    }

    void table(const xmlNode* node) {
        Item item;
        item.part = Part::table;
        std::map<int, size_t> open;  // a column whose cell goes on downwards
        std::vector<const xmlNode*> rows;
        const std::function<void(const xmlNode*)> gather = [&](const xmlNode* parent) {
            for (auto* r = parent->children; r; r = r->next) {
                if (is(r, "tr")) rows.push_back(r);
                else if (is(r, "sdt") || is(r, "sdtContent") || is(r, "ins")) gather(r);
            }
        };
        gather(node);
        for (const auto* row : rows) {
            int column = number(value_of(child(row, "trPr"), "gridBefore"), 0);
            const bool header = !item.rows || child(child(row, "trPr"), "tblHeader");
            const std::function<void(const xmlNode*)> cells = [&](const xmlNode* parent) {
                for (auto* c = parent->children; c; c = c->next) {
                    if (is(c, "sdt") || is(c, "sdtContent")) cells(c);
                    if (!is(c, "tc")) continue;
                    const auto* properties = child(c, "tcPr");
                    const int wide = std::clamp(number(value_of(properties, "gridSpan"), 1), 1, 1000);
                    const auto* merge = child(properties, "vMerge");
                    if (merge && attribute(merge, "val") != "restart" && open.contains(column)) {
                        ++item.cells[open[column]].rows;
                    } else {
                        if (merge) open[column] = item.cells.size();
                        else open.erase(column);
                        item.cells.push_back({item.rows, column, 1, wide, cell_text(c), header, {}});
                    }
                    column += wide;
                }
            };
            cells(row);
            if (column > 1000 || item.rows >= 100000) throw DocumentError("the Word file holds a table of unreasonable size");
            item.columns = std::max(item.columns, column);
            ++item.rows;
        }
        for (auto& cell : item.cells) cell.rows = std::min(cell.rows, item.rows - cell.row);
        if (item.rows && item.columns) tree_.items.push_back(std::move(item));
    }

    std::string cell_text(const xmlNode* cell) {
        std::vector<std::string> lines;
        const std::function<void(const xmlNode*)> walk = [&](const xmlNode* node) {
            for (auto* c = node->children; c; c = c->next) {
                if (is(c, "p")) {
                    std::vector<Words> words;
                    std::vector<const xmlNode*> boxes;
                    runs(c, words, "", boxes, false, false);
                    std::string text;
                    for (const auto& one : words) text += one.link.empty() ? one.text : "[" + one.text + "](" + one.link + ")";
                    if (text = py_strip(text); !text.empty()) lines.push_back(text);
                } else if (c->type == XML_ELEMENT_NODE && !is(c, "tcPr")) walk(c);
            }
        };
        walk(cell);
        pictures_.clear();
        return join(lines, "\n");
    }

    void blocks(const xmlNode* parent) {
        for (auto* c = parent ? parent->children : nullptr; c; c = c->next) {
            if (is(c, "p")) paragraph(c);
            else if (is(c, "tbl")) table(c);
            else if (is(c, "sdt") || is(c, "sdtContent") || is(c, "ins") || is(c, "customXml") || is(c, "smartTag")) blocks(c);
        }
    }

    void collect_as(const xmlNode* parent, Part part, const std::string& marker) {
        const auto before = tree_.items.size();
        blocks(parent);
        for (size_t i = before; i < tree_.items.size(); ++i) {
            auto& item = tree_.items[i];
            if (item.part == Part::table || item.part == Part::picture) continue;
            item.part = part;
            if (i == before && !marker.empty()) {
                item.text = marker + item.text;
                if (!item.words.empty()) item.words.front().text = marker + item.words.front().text;
            }
        }
    }

    void notes(const std::string& file, Part part) {
        const auto doc = parse(files_, "word/" + file + ".xml");
        if (!doc) return;
        links_ = targets("word/_rels/" + file + ".xml.rels");
        for (auto* n = xmlDocGetRootElement(doc.get())->children; n; n = n->next)
            if ((is(n, "footnote") || is(n, "endnote")) && attribute(n, "type").empty()) collect_as(n, part, "[" + attribute(n, "id") + "] ");
    }

    void margin(const std::string& name, Part part) {
        const auto doc = parse(files_, name);
        links_.clear();
        const auto before = tree_.items.size();
        collect_as(xmlDocGetRootElement(doc.get()), part, "");
        std::erase_if(tree_.items, [&, i = size_t{0}](const auto& item) mutable { return i++ >= before && (item.part == Part::table || item.part == Part::picture); });
    }

    struct Field { std::string code; bool shown = false; };
    const Files& files_;
    std::map<std::string, Style> styles_;
    std::map<std::string, std::map<int, Level>> lists_;
    std::map<std::string, std::map<int, int>> counters_;
    std::map<std::string, std::string> links_;
    std::vector<Field> fields_;
    std::vector<std::string> pictures_;
    std::string described_;
    Tree tree_;
};

}  // namespace

Tree read_docx(const std::string& bytes, const ArchiveLimits& limits) {
    const auto files = open_archive(bytes, limits);
    return Reader(files).read();
}

}  // namespace ghn::docs
