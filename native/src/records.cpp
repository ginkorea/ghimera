#include "records.hpp"
#include "csv_rows.hpp"

#include <algorithm>
#include <set>
#include <string_view>

#include "rx.hpp"
#include "url.hpp"
#include "util.hpp"

namespace ghn {
namespace {

std::string scalar(const json::Value* value) {
    if (!value || value->is_null()) return {};
    if (value->is_string()) return py_strip(value->as_string());
    return json::dump(*value, {.sort_keys = true, .space_after_separator = true});
}

const json::Value* field_at(const json::Value& row, const std::string& field, bool dotted) {
    if (!dotted) return row.find(field);
    const json::Value* value = &row;
    for (const auto& part : split(field, '.')) {
        value = value->find(part);
        if (!value) break;
    }
    return value;
}

std::string render(const std::string& pattern, const json::Value& row, bool dotted, bool complete = false) {
    std::string out;
    for (size_t i = 0; i < pattern.size(); ++i) {
        char c = pattern[i];
        if ((c == '{' || c == '}') && i + 1 < pattern.size() && pattern[i + 1] == c) {
            out += c;
            ++i;
        } else if (c == '{') {
            const auto close = pattern.find('}', i + 1);
            if (close == std::string::npos) throw std::invalid_argument("unclosed record template field");
            const auto field = pattern.substr(i + 1, close - i - 1);
            const auto* value = field_at(row, field, dotted);
            if (!value && !complete) throw std::invalid_argument("record has no field " + field);
            const auto rendered = scalar(value);
            if (complete && rendered.empty()) return {};
            out += rendered;
            i = close;
        } else {
            out += c;
        }
    }
    return py_strip(out);
}

std::optional<ParsedDate> record_date(const json::Value* value, const std::string& zone) {
    const auto text = scalar(value);
    static const Regex compact("\\A[0-9]{8}(?:[0-9]{6})?\\z");
    static const Regex midnight("\\A[0-9]{4}-[0-9]{2}-[0-9]{2}[T ]00:00(?::00(?:[.]0+)?)?\\z");
    if (!compact.search(text)) {
        auto parsed = parse_date(text, zone);
        if (parsed && midnight.search(text)) parsed->precision = "day";
        return parsed;
    }
    return parse_compact_date(text, zone);
}

std::optional<ParsedDate> required_date(const json::Value& row, const std::string& field,
                                        const std::string& zone, bool dotted) {
    if (field.empty()) return std::nullopt;
    const auto* value = field_at(row, field, dotted);
    if (!value) throw std::invalid_argument("record has no field " + field);
    auto date = record_date(value, zone);
    if (!date) throw std::invalid_argument(field + " is not a date");
    return date;
}

std::string shown(const ParsedDate& date) {
    return date.precision == "day" ? date.iso.substr(0, 10) : replace_all(date.iso.substr(0, 16), "T", " ");
}

std::string fragment(const std::string& key) {
    static constexpr char hex[] = "0123456789ABCDEF";
    std::string out;
    for (unsigned char c : key) {
        if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ||
            c == '-' || c == '_' || c == '.' || c == '~') {
            out += static_cast<char>(c);
        } else {
            out += '%';
            out += hex[c >> 4];
            out += hex[c & 15];
        }
    }
    return out;
}

}  // namespace

void each_csv_row(std::string_view text, const std::function<void(json::Value)>& accept, bool strict) {
    enum class Field { Start, Plain, Quoted, Closed };
    Field state = Field::Start;
    std::vector<std::string> headers, fields;
    std::string field;
    auto field_end = [&] {
        if (strict && fields.size() >= 4096) throw std::invalid_argument("too many CSV columns");
        fields.push_back(std::move(field));
        field.clear();
        state = Field::Start;
    };
    auto row_end = [&] {
        if (state == Field::Start && fields.empty()) return;
        field_end();
        if (headers.empty()) {
            if (strict && std::set<std::string>(fields.begin(), fields.end()).size() != fields.size())
                throw std::invalid_argument("duplicate CSV columns");
            headers = std::move(fields);
        } else {
            if (strict && fields.size() != headers.size()) throw std::invalid_argument("CSV width changed");
            auto row = json::Value::object();
            for (size_t i = 0; i < headers.size(); ++i)
                row.set(headers[i], i < fields.size() ? json::Value(std::move(fields[i])) : json::Value{});
            accept(std::move(row));
        }
        fields.clear();
    };
    for (size_t i = 0; i < text.size(); ++i) {
        const char ch = text[i];
        if (state == Field::Quoted) {
            if (ch == '"') state = Field::Closed;
            else field += ch;
            continue;
        }
        if (state == Field::Closed && ch == '"') {
            state = Field::Quoted;
            field += ch;
        } else if (ch == ',') {
            field_end();
        } else if (ch == '\r' || ch == '\n') {
            row_end();
            if (ch == '\r' && i + 1 < text.size() && text[i + 1] == '\n') ++i;
        } else if (state == Field::Start && ch == '"') {
            state = Field::Quoted;
        } else {
            // Python's default CSV dialect keeps trailing characters after a closing quote.
            field += ch;
            state = Field::Plain;
        }
    }
    if (strict && state == Field::Quoted) throw std::invalid_argument("unfinished CSV row");
    row_end();
}

namespace {
json::Array csv_records(std::string_view text) {
    json::Array result;
    each_csv_row(text, [&](json::Value row) { result.push_back(std::move(row)); }, false);
    if (result.empty()) throw std::invalid_argument("the CSV document holds no rows");
    return result;
}

}  // namespace

json::Array records_of(const std::string& bytes, const RecordsMapping& mapping) {
    if (utf8_sanitize(bytes) != bytes) throw std::invalid_argument("records document is not UTF-8");
    const auto text = starts_with(bytes, "\xEF\xBB\xBF") ? bytes.substr(3) : bytes;
    if (mapping.format == "csv") return csv_records(text);
    json::Value document;
    try { document = json::parse(text); }
    catch (const std::runtime_error&) { throw std::invalid_argument("not a JSON document"); }
    return records_in(document, mapping);
}

std::vector<const json::Value*> record_fields(const json::Value& document, const std::string& path, bool required) {
    std::vector<const json::Value*> found{&document};
    if (!path.empty()) for (const auto& part : split(path, '.')) {
        const bool flatten = ends_with(part, "[]");
        const auto key = flatten ? part.substr(0, part.size() - 2) : part;
        std::vector<const json::Value*> next;
        for (const auto* current : found) {
            const auto* field = current->find(key);
            if (!field) {
                if (required) throw std::invalid_argument("record path has no field " + key);
                continue;
            }
            if (flatten) {
                if (!field->is_array()) {
                    if (required) throw std::invalid_argument("record path field is not a list: " + key);
                    continue;
                }
                for (const auto& entry : field->as_array()) next.push_back(&entry);
            } else {
                next.push_back(field);
            }
        }
        found = std::move(next);
    }
    return found;
}

json::Value jsonp_document(const std::string& bytes) {
    auto body = py_strip(bytes);
    if (ends_with(body, ";")) body = py_strip(body.substr(0, body.size() - 1));
    const auto open = body.find('(');
    static const Regex callback(R"(\A[A-Za-z_$][A-Za-z0-9_$]*(?:\.[A-Za-z_$][A-Za-z0-9_$]*)*\z)");
    if (open == std::string::npos || !ends_with(body, ")") || !callback.search(py_strip(body.substr(0, open))))
        throw std::invalid_argument("expected a JSONP callback containing JSON data");
    return json::parse(body.substr(open + 1, body.size() - open - 2));
}

json::Array records_in(const json::Value& document, const RecordsMapping& mapping) {
    json::Array rows;
    for (const auto* group : record_fields(document, mapping.path, true)) {
        if (!group->is_array()) throw std::invalid_argument("record path is not a list");
        for (const auto& row : group->as_array()) {
            if (!row.is_object()) throw std::invalid_argument("record list contains a non-object");
            rows.push_back(row);
        }
    }
    return rows;
}

bool record_missing(const json::Value& row, const RecordsMapping& mapping) {
    if (!mapping.withdrawal_field.empty()) {
        const auto* flag = field_at(row, mapping.withdrawal_field, true);
        if (flag && !flag->is_null() && (!flag->is_bool() || flag->as_bool())) return false;
    }
    return std::any_of(mapping.require.begin(), mapping.require.end(), [&](const auto& field) {
        return scalar(field_at(row, field, mapping.api_rows)).empty();
    });
}

EventRecord read_record(const json::Value& row, const RecordsMapping& mapping, const std::string& zone,
                        const std::string& seed_url) {
    EventRecord event;
    event.key = render(mapping.id, row, mapping.api_rows);
    if (!mapping.withdrawal_field.empty()) {
        const auto* flag = field_at(row, mapping.withdrawal_field, true);
        if (flag && !flag->is_null()) {
            if (!flag->is_bool()) throw std::invalid_argument("withdrawal marker must be a boolean");
            event.withdrawn = flag->as_bool();
        }
    }
    event.title = event.withdrawn ? "Withdrawn record" : render(mapping.title, row, mapping.api_rows);
    if (event.key.empty() || event.title.empty()) throw std::invalid_argument("record id and title must be filled");
    event.url = mapping.url.empty() ? seed_url + "#" + fragment(event.key) : render(mapping.url, row, mapping.api_rows);
    if (!is_http_url(event.url)) throw std::invalid_argument("record URL must be absolute HTTP(S)");
    if (event.withdrawn) {
        event.published = required_date(row, mapping.published, zone, true);
        if (!event.published) throw std::invalid_argument("withdrawal has no publication date");
        return event;
    }
    event.start = required_date(row, mapping.event_start, zone, mapping.api_rows);
    event.published = required_date(row, mapping.published, zone, mapping.api_rows);
    if (!mapping.event_end.empty()) event.end = record_date(field_at(row, mapping.event_end, mapping.api_rows), zone);
    if (!event.start && !event.published) throw std::invalid_argument("record has no date");
    event.organiser = mapping.organiser;
    auto detail = render(mapping.body, row, mapping.api_rows);
    if (!mapping.links_path.empty()) {
        const auto* links = field_at(row, mapping.links_path, true);
        if (links && links->is_array()) {
            std::set<std::string> seen;
            for (const auto& link : links->as_array()) {
                if (link.is_string() && !public_http_host(link.as_string()).empty() &&
                    seen.insert(link.as_string()).second) event.links.push_back(link.as_string());
                if (event.links.size() >= 200) break;
            }
        }
    }
    if (mapping.api_rows) {
        const auto author = render(mapping.author_id, row, true);
        const auto name = render(mapping.author_name, row, true);
        if (!author.empty() || !name.empty()) {
            event.author = json::Value::object();
            if (!author.empty()) {
                event.author.set("id", author);
                event.author.set("scope", mapping.author_scope);
            }
            if (!name.empty()) event.author.set("name", name);
        }
        const auto post = render(mapping.post_id, row, true);
        if (!post.empty()) {
            event.thread = json::Value::object();
            event.thread.set("post_id", post);
            const auto parent = render(mapping.parent_id, row, true);
            const auto root = render(mapping.root_id, row, true);
            if (!parent.empty()) event.thread.set("parent_id", parent);
            if (!parent.empty() && !mapping.parent_record_key.empty()) {
                const auto target_key = render(mapping.parent_record_key, row, true, true);
                if (!target_key.empty() && target_key.size() <= 1024 &&
                    std::none_of(target_key.begin(), target_key.end(), [](unsigned char c) { return c < 32 || c == 127; })) {
                    event.provider = json::Value::object();
                    event.provider.set("api_parent_record_key", target_key);
                }
            }
            if (!root.empty()) event.thread.set("root_id", root);
            if (!mapping.post_kind.empty()) event.thread.set("post_kind", mapping.post_kind);
        }
        if (!event.start) {
            event.body = std::move(detail);
            return event;
        }
    }
    event.body = shown(event.start ? *event.start : *event.published);
    if (event.start && event.end && event.start->iso != event.end->iso) event.body += " – " + shown(*event.end);
    event.body += event.organiser.empty() ? " " : " " + event.organiser + "：";
    event.body += event.title;
    if (!detail.empty()) event.body += "\n\n" + detail;
    return event;
}

}  // namespace ghn
