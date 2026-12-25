#include "sitemap.hpp"

#include <libxml/xmlreader.h>
#include <zlib.h>

#include <limits>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string_view>

#include "url.hpp"
#include "util.hpp"

namespace ghn {

std::string publisher_discovery_body(const std::string& body, size_t limit) {
    if (body.size() > limit) throw std::runtime_error("discovery document exceeds the byte limit");
    if (!starts_with(body, "\x1f\x8b")) return body;
    if (body.size() > std::numeric_limits<uInt>::max()) throw std::runtime_error("discovery gzip input is too large");
    z_stream stream{};
    if (inflateInit2(&stream, 15 + 16) != Z_OK) throw std::runtime_error("cannot initialize discovery gzip reader");
    const std::unique_ptr<z_stream, decltype(&inflateEnd)> cleanup(&stream, inflateEnd);
    stream.next_in = reinterpret_cast<Bytef*>(const_cast<char*>(body.data()));
    stream.avail_in = static_cast<uInt>(body.size());
    std::string result;
    char buffer[32768];
    for (;;) {
        stream.next_out = reinterpret_cast<Bytef*>(buffer);
        stream.avail_out = sizeof buffer;
        const int status = inflate(&stream, Z_NO_FLUSH);
        if (status != Z_OK && status != Z_STREAM_END) throw std::runtime_error("invalid gzip discovery document");
        const auto written = sizeof buffer - stream.avail_out;
        if (written > limit - result.size()) throw std::runtime_error("discovery document exceeds the expanded byte limit");
        result.append(buffer, written);
        if (status != Z_STREAM_END) continue;
        auto* next = stream.next_in;
        auto left = stream.avail_in;
        while (left && !*next) { ++next; --left; }
        if (!left) return result;
        if (inflateReset(&stream) != Z_OK) throw std::runtime_error("invalid gzip discovery document");
        stream.next_in = next;
        stream.avail_in = left;
    }
}

Sitemap read_sitemap(const std::string& body, const std::string& url, size_t limit, size_t entry_limit) {
    auto expanded = starts_with(body, "\x1f\x8b") ? std::optional(publisher_discovery_body(body, limit)) : std::nullopt;
    const auto& xml = expanded ? *expanded : body;
    if (xml.size() > limit || xml.size() > static_cast<size_t>(std::numeric_limits<int>::max()))
        throw std::runtime_error("sitemap is too large to parse");
    using Reader = std::unique_ptr<xmlTextReader, decltype(&xmlFreeTextReader)>;
    Reader reader(xmlReaderForMemory(xml.data(), static_cast<int>(xml.size()), url.c_str(), nullptr,
                                     XML_PARSE_NONET | XML_PARSE_NOERROR | XML_PARSE_NOWARNING), xmlFreeTextReader);
    if (!reader) throw std::runtime_error("unreadable sitemap XML");
    Sitemap map;
    bool root = false, index = false, entry = false;
    std::string link, date;
    int status;
    while ((status = xmlTextReaderRead(reader.get())) == 1) {
        const int node = xmlTextReaderNodeType(reader.get());
        if (node == XML_READER_TYPE_DOCUMENT_TYPE) throw std::runtime_error("sitemap declares a DTD");
        const auto* local = xmlTextReaderConstLocalName(reader.get());
        const std::string_view name = local ? reinterpret_cast<const char*>(local) : "";
        const int depth = xmlTextReaderDepth(reader.get());
        if (node == XML_READER_TYPE_ELEMENT && depth == 0) {
            index = name == "sitemapindex";
            if (!index && name != "urlset") throw std::runtime_error("expected a sitemap index or URL set");
            root = true;
        } else if (node == XML_READER_TYPE_ELEMENT && depth == 1) {
            entry = name == (index ? "sitemap" : "url") && !xmlTextReaderIsEmptyElement(reader.get());
            link.clear();
            date.clear();
        } else if (entry && node == XML_READER_TYPE_ELEMENT && depth == 2 &&
                   (name == "loc" || (!index && (name == "published" || name == "pubDate")))) {
            const std::unique_ptr<xmlChar, decltype(xmlFree)> text(xmlTextReaderReadString(reader.get()), xmlFree);
            if (!text) continue;
            auto value = py_strip(reinterpret_cast<const char*>(text.get()));
            if (name == "loc" && link.empty() && !value.empty()) {
                const auto* base = xmlTextReaderConstBaseUri(reader.get());
                link = url_join(base ? reinterpret_cast<const char*>(base) : url, value);
            } else if (name != "loc" && date.empty()) {
                date = std::move(value);
            }
        } else if (entry && node == XML_READER_TYPE_END_ELEMENT && depth == 1) {
            entry = false;
            if (link.empty()) continue;
            if (map.children.size() + map.articles.size() >= entry_limit)
                throw std::runtime_error("sitemap exceeds the entry limit");
            if (index) map.children.push_back(std::move(link));
            else map.articles.emplace_back(std::move(link), std::move(date));
        }
    }
    if (status != 0 || !root) throw std::runtime_error("unreadable sitemap XML");
    return map;
}

}  // namespace ghn
