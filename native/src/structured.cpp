#include "artifact_reader.hpp"
#include "docx.hpp"
#include "record_json.hpp"
#include "url.hpp"
#include "util.hpp"

#include <libxml/HTMLparser.h>
#include <libxml/parser.h>
#include <algorithm>
#include <charconv>
#include <filesystem>
#include <map>

namespace ghn::artifacts {
namespace {
using ai::fields;
using Xml = std::unique_ptr<xmlDoc, decltype(&xmlFreeDoc)>;
using Parts = std::map<std::string, std::string>;
using Node = xmlNode*;
bool named(Node n, const char* tag) {
    return n && n->type == XML_ELEMENT_NODE && xmlStrEqual(n->name, BAD_CAST tag);
}
std::string attribute(Node node, const char* key, bool relation = false) {
    if (!node) return {};
    for (auto* a = node->properties; a; a = a->next) {
        if (!xmlStrEqual(a->name, BAD_CAST key) || relation != bool(a->ns)) continue;
        auto p = xmlNodeListGetString(node->doc, a->children, 1);
        std::string result = p ? reinterpret_cast<char*>(p) : "";
        xmlFree(p);
        return result;
    }
    return {};
}
void walk(Node node, const std::function<void(Node)>& visit) {
    for (auto* n = node; n; n = n->next) {
        if (n->type != XML_ELEMENT_NODE) continue;
        visit(n);
        walk(n->children, visit);
    }
}
Node child(Node node, const char* name) {
    for (auto* c = node ? node->children : nullptr; c; c = c->next)
        if (named(c, name)) return c;
    return nullptr;
}
std::string content(Node n) {
    if (!n) return {};
    auto p = xmlNodeGetContent(n);
    std::string result = p ? reinterpret_cast<char*>(p) : "";
    xmlFree(p);
    return result;
}
std::string rich(Node node) {
    std::string result;
    if (node)
        walk(node->children, [&](Node part) {
            if (named(part, "p") && !result.empty()) result += '\n';
            if (named(part, "br")) result += '\n';
            if (named(part, "t") && !named(part->parent, "rPh")) result += content(part);
        });
    return result;
}
int number(std::string_view value, int limit = 1048576) {
    int x = 0;
    auto end = value.data() + value.size();
    auto r = std::from_chars(value.data(), end, x);
    ensure(r.ec == std::errc{} && r.ptr == end && x >= 0 && x <= limit, "document_invalid_coordinate");
    return x;
}
bool flag(Node n, const char* key) {
    auto v = attribute(n, key);
    return v == "true" || v == "1";
}
Xml parse(const Parts& parts, const std::string& path) {
    const auto it = parts.find(path);
    ensure(it != parts.end(), "document_missing_part");
    const auto& data = it->second;
    Xml doc(xmlReadMemory(data.data(), static_cast<int>(data.size()), nullptr, "UTF-8",
                          XML_PARSE_NONET | XML_PARSE_NOERROR | XML_PARSE_NOWARNING),
            xmlFreeDoc);
    ensure(doc && xmlDocGetRootElement(doc.get()) && !doc->intSubset && !doc->extSubset, "document_invalid_xml");
    return doc;
}
struct Link {
    std::string role, path;
};
using Links = std::map<std::string, Link>;
Links relationships(const Parts& parts, const std::string& parent) {
    std::filesystem::path source(parent);
    auto folder = source.parent_path();
    auto key = (folder / "_rels" / (source.filename().string() + ".rels")).string();
    Links links;
    if (!parts.contains(key)) return links;
    auto doc = parse(parts, key);
    walk(xmlDocGetRootElement(doc.get()), [&](Node rel) {
        if (!named(rel, "Relationship")) return;
        auto target = attribute(rel, "Target"), role = attribute(rel, "Type");
        auto id = attribute(rel, "Id");
        ensure(!id.empty() && !target.empty() && !links.contains(id), "document_invalid_relationship");
        role = role.substr(role.rfind('/') + 1);
        if (attribute(rel, "TargetMode") == "External") {
            // Only retain explicit link metadata. No linked resources are opened.
            ensure(role == "hyperlink" && is_authored_http_url(target), "document_external_reference");
        } else {
            target = (folder / target).lexically_normal().relative_path().string();
            ensure(!target.starts_with("..") && target.find('\\') == target.npos && target.find(':') == target.npos,
                   "document_invalid_relationship");
        }
        links.emplace(id, Link{role, target});
    });
    return links;
}
std::string related(const Links& links, const std::string& id, const std::string& role) {
    auto i = links.find(id);
    ensure(i != links.end() && i->second.role == role, "document_missing_relationship");
    return i->second.path;
}
struct Document {
    Session& s;
    const File& file;
    long long remaining;
    void emit(const std::string& locator, std::string value, Value info) {
        ensure(--remaining >= 0 && value.size() <= 262144, "document_limit");
        s.emit(file, locator, std::move(value), std::move(info));
    }
    void table(Node table, const std::string& where, Value base, bool html) {
        std::map<int, int> occupied;
        int row = 0;
        auto consume = [&](Node tr) {
            ++row;
            int col = 0;
            for (Node c = tr->children; c; c = c->next) {
                if (!(html ? (named(c, "td") || named(c, "th")) : named(c, "tc"))) continue;
                do {
                    ++col;
                } while (occupied[col] >= row);
                auto span = [&](const char* attr) {
                    auto v = attribute(c, attr);
                    return v.empty() ? 1 : std::max(1, number(v, 4096));
                };
                int height = span(html ? "rowspan" : "rowSpan"), width = span(html ? "colspan" : "gridSpan");
                ensure(col + width <= 16385, "document_table_limit");
                if (!html && (flag(c, "hMerge") || flag(c, "vMerge"))) continue;
                if (html)
                    for (int j = 0; j < width; ++j)
                        occupied[col + j] = row + height - 1;
                auto info = base;
                info.set("row", row);
                info.set("column", col);
                info.set("rowspan", height);
                info.set("colspan", width);
                info.set("header", named(c, "th") || named(tr->parent, "thead"));
                emit(where + "/" + std::to_string(row) + "/" + std::to_string(col),
                     html ? content(c) : rich(child(c, "txBody")), std::move(info));
            }
        };
        for (Node row = table->children; row; row = row->next) {
            if (named(row, "tr")) consume(row);
            if (html && (named(row, "thead") || named(row, "tbody") || named(row, "tfoot")))
                for (Node tr = row->children; tr; tr = tr->next)
                    if (named(tr, "tr")) consume(tr);
        }
    }
    void tables() {
        auto& text = file.raw.body;
        Xml doc(htmlReadMemory(text.data(), static_cast<int>(text.size()), nullptr,
                               utf8_sanitize(text) == text ? "UTF-8" : nullptr,
                               HTML_PARSE_NONET | HTML_PARSE_NOERROR | HTML_PARSE_NOWARNING | HTML_PARSE_NODEFDTD),
                xmlFreeDoc);
        ensure(bool(doc), "document_invalid_html");
        int count = 0;
        walk(xmlDocGetRootElement(doc.get()), [&](Node t) {
            if (named(t, "table")) {
                ++count;
                table(t, std::to_string(count), fields({{"table", count}, {"id", attribute(t, "id")}}), true);
            }
        });
        ensure(count > 0, "document_table_missing");
    }
    void spreadsheet(const Parts& parts, Node root, const Links& links) {
        std::vector<std::string> shared;
        for (auto& [_, rel] : links)
            if (rel.role == "sharedStrings") {
                auto doc = parse(parts, rel.path);
                for (auto* item = xmlDocGetRootElement(doc.get())->children; item; item = item->next)
                    if (named(item, "si")) shared.push_back(rich(item));
            }
        std::set<std::string> selected, found;
        for (auto& name : s.settings.find("sheets")->as_array())
            selected.insert(name.as_string());
        bool hidden = s.settings.find("include_hidden")->as_bool();
        walk(root, [&](Node sheet) {
            if (!named(sheet, "sheet")) return;
            auto name = attribute(sheet, "name"), state = attribute(sheet, "state");
            if (!selected.empty() && !selected.contains(name)) return;
            if (!hidden && !state.empty() && state != "visible") {
                s.visit.count("artifact_hidden");
                return;
            }
            ensure(!name.empty() && found.insert(name).second, "document_invalid_sheet");
            auto path = related(links, attribute(sheet, "id", true), "worksheet");
            auto doc = parse(parts, path);
            auto* worksheet = xmlDocGetRootElement(doc.get());
            std::map<std::string, std::string> merged;
            std::vector<bool> excluded(16385, false);
            auto sheet_links = relationships(parts, path);
            std::map<std::string, std::string> urls;
            walk(worksheet, [&](Node n) {
                auto ref = attribute(n, "ref");
                if (named(n, "mergeCell")) merged[ref.substr(0, ref.find(':'))] = ref;
                if (named(n, "col") && !hidden && flag(n, "hidden")) {
                    int lo = number(attribute(n, "min"), 16384), hi = number(attribute(n, "max"), 16384);
                    ensure(lo > 0 && hi >= lo, "document_invalid_coordinate");
                    std::fill(excluded.begin() + lo, excluded.begin() + hi + 1, true);
                }
                auto id = attribute(n, "id", true);
                if (named(n, "hyperlink") && !id.empty()) urls[ref] = related(sheet_links, id, "hyperlink");
            });
            std::set<std::string> cells;
            walk(worksheet, [&](Node c) {
                if (!named(c, "c") || !named(c->parent, "row")) return;
                auto ref = attribute(c, "r"), type = attribute(c, "t");
                int col = 0;
                size_t i = 0;
                while (i < ref.size() && ref[i] >= 'A' && ref[i] <= 'Z') {
                    col = 26 * col + (ref[i++] - 'A' + 1);
                    ensure(col <= 16384, "document_invalid_coordinate");
                }
                auto row = number(ref.substr(i));
                ensure(row && col && cells.insert(ref).second, "document_invalid_coordinate");
                if (!hidden && (flag(c->parent, "hidden") || excluded[col])) {
                    s.visit.count("artifact_hidden");
                    return;
                }
                auto* v = child(c, "v");
                auto* formula = child(c, "f");
                auto text = content(v);
                Value info = fields({{"sheet", name},
                                     {"part", path},
                                     {"cell", ref},
                                     {"row", row},
                                     {"column", col},
                                     {"type", type.empty() ? "n" : type}});
                if (type == "s") {
                    auto index = number(text);
                    ensure(static_cast<size_t>(index) < shared.size(), "document_shared_string_missing");
                    text = shared[index];
                } else if (type == "inlineStr")
                    text = rich(child(c, "is"));
                if (formula) {
                    info.set("formula", content(formula));
                    if (v) info.set("cached", content(v));
                }
                info.set("value_state", type == "e"     ? "error"
                                        : !v && formula ? "uncached"
                                        : text.empty()  ? "blank"
                                                        : "supplied");
                if (merged.contains(ref)) info.set("merged", merged[ref]);
                if (urls.contains(ref)) info.set("link", urls[ref]);
                emit(name + "!" + ref, std::move(text), std::move(info));
            });
        });
        for (auto& name : selected)
            ensure(found.contains(name), "document_sheet_unavailable");
    }
    void presentation(const Parts& parts, Node root, const Links& links) {
        int slide = 0;
        walk(root, [&](Node entry) {
            if (!named(entry, "sldId")) return;
            ++slide;
            auto path = related(links, attribute(entry, "id", true), "slide");
            auto doc = parse(parts, path);
            auto* top = xmlDocGetRootElement(doc.get());
            if (!s.settings.find("include_hidden")->as_bool() &&
                (attribute(top, "show") == "0" || attribute(top, "show") == "false")) {
                s.visit.count("artifact_hidden");
                return;
            }
            const auto refs = relationships(parts, path);
            auto project = [&](Node shape, bool notes) {
                const bool frame = named(shape, "graphicFrame");
                if (!frame && !named(shape, "sp")) return;
                auto prop = child(child(shape, frame ? "nvGraphicFramePr" : "nvSpPr"), "cNvPr");
                auto id = attribute(prop, "id");
                ensure(!id.empty(), "document_shape_missing");
                auto locator = std::to_string(slide) + (notes ? "/notes/" : "/") + id;
                auto info = fields({{"slide", slide}, {"shape", id}, {"part", path}, {"notes", notes}});
                if (frame) {
                    walk(shape->children, [&](Node n) {
                        if (named(n, "tbl")) table(n, locator, info, false);
                    });
                } else if (auto* body = child(shape, "txBody")) {
                    auto urls = Value::array();
                    walk(body, [&](Node n) {
                        if (named(n, "hlinkClick") && !notes) {
                            auto link = attribute(n, "id", true);
                            if (!link.empty()) urls.push(related(refs, link, "hyperlink"));
                        }
                    });
                    info.set("links", std::move(urls));
                    emit(locator, rich(body), std::move(info));
                }
            };
            walk(top, [&](Node n) { project(n, false); });
            if (s.settings.find("include_notes")->as_bool())
                for (auto& [_, ref] : refs)
                    if (ref.role == "notesSlide") {
                        auto notes = parse(parts, ref.path);
                        walk(xmlDocGetRootElement(notes.get()), [&](Node n) { project(n, true); });
                    }
        });
    }
};
}  // namespace
void structured(Session& s) {
    auto file = s.fetch();
    Document doc{s, file, s.settings.integer("max_objects")};
    auto format = s.settings.str("format");
    if (format == "html_table") return doc.tables();
    try {
        auto parts = docs::read_package(file.raw.body, {s.settings.integer("max_objects"), s.expanded, 1000});
        ensure(parts.contains("[Content_Types].xml"), "document_missing_types");
        std::string main;
        for (auto& [_, link] : relationships(parts, ""))
            if (link.role == "officeDocument") {
                ensure(main.empty(), "document_ambiguous_root");
                main = link.path;
            }
        auto root = parse(parts, main);
        ensure(named(xmlDocGetRootElement(root.get()), format == "xlsx" ? "workbook" : "presentation"),
               "document_wrong_format");
        auto refs = relationships(parts, main);
        if (format == "xlsx")
            doc.spreadsheet(parts, xmlDocGetRootElement(root.get()), refs);
        else
            doc.presentation(parts, xmlDocGetRootElement(root.get()), refs);
    } catch (const docs::DocumentError&) {
        throw Failure{"document_unsafe_container"};
    }
}
}  // namespace ghn::artifacts
