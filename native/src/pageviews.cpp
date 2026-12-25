#include "pageviews.hpp"

#include <algorithm>
#include <array>
#include <charconv>
#include <cmath>
#include <limits>
#include <stdexcept>
#include <zlib.h>

#include "dates.hpp"
#include "url.hpp"
#include "util.hpp"

namespace ghn {
namespace {

int digit(char ch) {
    if (ch >= '0' && ch <= '9') return ch - '0';
    if (ch >= 'a' && ch <= 'f') return ch - 'a' + 10;
    if (ch >= 'A' && ch <= 'F') return ch - 'A' + 10;
    return -1;
}

std::string decode_title(std::string_view encoded) {
    std::string title;
    title.reserve(encoded.size());
    for (size_t i = 0; i < encoded.size(); ++i) {
        auto ch = encoded[i];
        if (ch == '%' && i + 2 < encoded.size()) {
            const auto hi = digit(encoded[i + 1]);
            const auto lo = digit(encoded[i + 2]);
            if (hi >= 0 && lo >= 0) {
                ch = static_cast<char>((hi << 4) | lo);
                i += 2;
            }
        }
        title.push_back(ch == '_' ? ' ' : ch);
    }
    return utf8_sanitize(title);
}

bool whitespace(char value) {
    return value == ' ' || (value >= '\t' && value <= '\r') || (value >= '\x1c' && value <= '\x1f');
}

}  // namespace

struct PageviewBody::Reader {
    const FirstAlertRecipe::Pageviews& recipe;
    std::function<bool()> cancelled;
    z_stream stream{};
    std::unique_ptr<Sha256> digest;
    std::vector<long long> counts;
    std::string partial;
    long long consumed = 0;
    bool complete = false, valid = true;

    Reader(const FirstAlertRecipe::Pageviews& recipe, std::function<bool()> stop)
        : recipe(recipe), cancelled(std::move(stop)), counts(recipe.pages.size()) {
        if (inflateInit2(&stream, 15 + 16) != Z_OK) throw std::runtime_error("cannot initialize pageview decompression");
    }
    ~Reader() { inflateEnd(&stream); }

    bool line(std::string_view row) {
        const auto utf8 = std::any_of(row.begin(), row.end(), [](unsigned char ch) { return ch >= 128; });
        std::vector<std::string> unicode_fields;
        std::array<std::string_view, 4> fields;
        if (utf8) {
            const std::string input(row);
            if (utf8_sanitize(input) != input) return false;
            unicode_fields = py_split(input);
            if (unicode_fields.size() != fields.size()) return false;
            std::copy(unicode_fields.begin(), unicode_fields.end(), fields.begin());
        } else {
            for (auto& field : fields) {
                while (!row.empty() && whitespace(row.front())) row.remove_prefix(1);
                const auto end = std::find_if(row.begin(), row.end(), whitespace);
                if (end == row.begin()) return false;
                field = row.substr(0, static_cast<size_t>(end - row.begin()));
                row.remove_prefix(field.size());
            }
            if (!std::all_of(row.begin(), row.end(), whitespace)) return false;
        }
        auto language = fields[0];
        if (language.ends_with(".m")) language.remove_suffix(2);
        const auto first = std::lower_bound(recipe.pages.begin(), recipe.pages.end(), language,
            [](const auto& page, std::string_view lang) { return page.first < lang; });
        if (first == recipe.pages.end() || first->first != language) return true;
        const auto title = decode_title(fields[1]);
        const auto pin = std::lower_bound(first, recipe.pages.end(), std::pair<std::string_view, std::string_view>{language, title},
            [](const auto& page, const auto& key) {
                return std::pair<std::string_view, std::string_view>{page.first, page.second} < key;
            });
        if (pin == recipe.pages.end() || pin->first != language || pin->second != title) return true;
        auto number = fields[2];
        if (number.starts_with('+')) number.remove_prefix(1);
        long long count = 0;
        const auto parsed = std::from_chars(number.data(), number.data() + number.size(), count);
        auto& total = counts[static_cast<size_t>(pin - recipe.pages.begin())];
        if (parsed.ec != std::errc{} || parsed.ptr != number.data() + number.size() || count < 0 ||
            count > std::numeric_limits<long long>::max() - total) return false;
        total += count;
        return true;
    }

    bool lines(std::string_view chunk) {
        consumed += static_cast<long long>(chunk.size());
        if (consumed > recipe.max_uncompressed_bytes) return false;
        while (!chunk.empty()) {
            const auto end = chunk.find('\n');
            if (end == std::string_view::npos) {
                if (partial.size() + chunk.size() > 65536) return false;
                partial.append(chunk);
                return true;
            }
            if (partial.size() + end + 1 > 65536) return false;
            const auto inline_line = chunk.substr(0, end);
            if (partial.empty()) {
                if (!line(inline_line)) return false;
            } else {
                partial.append(inline_line);
                if (!line(partial)) return false;
                partial.clear();
            }
            chunk.remove_prefix(end + 1);
        }
        return true;
    }
};

PageviewBody::PageviewBody(const FirstAlertRecipe::Pageviews& recipe, std::function<bool()> cancelled)
    : reader_(std::make_unique<Reader>(recipe, std::move(cancelled))) {}
PageviewBody::~PageviewBody() = default;

void PageviewBody::reset() {
    auto& r = *reader_;
    if (inflateReset(&r.stream) != Z_OK) throw std::runtime_error("cannot reset pageview decompression");
    r.digest = std::make_unique<Sha256>();
    std::fill(r.counts.begin(), r.counts.end(), 0);
    r.partial.clear();
    r.consumed = 0;
    r.complete = false;
    r.valid = true;
}

bool PageviewBody::write(std::string_view bytes) {
    auto& r = *reader_;
    if (!r.valid || (r.cancelled && r.cancelled()) || !r.digest->update(bytes)) return r.valid = false;
    auto& z = r.stream;
    z.next_in = reinterpret_cast<Bytef*>(const_cast<char*>(bytes.data()));
    z.avail_in = static_cast<uInt>(bytes.size());
    std::array<char, 65536> output;
    while (z.avail_in) {
        if (r.complete) {
            // gzip readers accept concatenated members and zero padding between them.
            while (z.avail_in && *z.next_in == 0) { ++z.next_in; --z.avail_in; }
            if (!z.avail_in) break;
            if (inflateReset(&z) != Z_OK) return r.valid = false;
            r.complete = false;
        }
        int status = Z_OK;
        do {
            z.next_out = reinterpret_cast<Bytef*>(output.data());
            z.avail_out = static_cast<uInt>(output.size());
            status = inflate(&z, Z_NO_FLUSH);
            const auto length = output.size() - z.avail_out;
            if ((status != Z_OK && status != Z_STREAM_END && status != Z_BUF_ERROR) || !r.lines({output.data(), length}))
                return r.valid = false;
        } while (status == Z_OK && z.avail_out == 0);
        if (status == Z_BUF_ERROR && z.avail_in) return r.valid = false;
        r.complete = status == Z_STREAM_END;
    }
    return true;
}

std::string PageviewBody::finish() {
    auto& r = *reader_;
    if (!r.valid || !r.complete || !r.digest || (!r.partial.empty() && !r.line(r.partial)))
        throw std::invalid_argument("pageview dump is incomplete or malformed");
    return r.digest->finish();
}

const std::vector<long long>& PageviewBody::counts() const { return reader_->counts; }

std::optional<long long> pageview_hour(const std::string& value) {
    if (!(value.ends_with('Z') || value.ends_with("+00:00")) || !parse_date(value)) return {};
    const auto time = parse_instant(value);
    if (!time || *time < 0 || *time >= 253402300800.0 || std::fmod(*time, 3600) != 0) return {};
    return static_cast<long long>(*time);
}

std::string pageview_hour_iso(long long hour) {
    auto iso = utc_iso(static_cast<double>(hour));
    iso.replace(iso.size() - 1, 1, "+00:00");
    return iso;
}

std::string pageview_dump_url(const std::string& endpoint, long long hour) {
    const auto iso = pageview_hour_iso(hour);
    auto url = replace_all(endpoint, "%Y", iso.substr(0, 4));
    url = replace_all(std::move(url), "%m", iso.substr(5, 2));
    url = replace_all(std::move(url), "%d", iso.substr(8, 2));
    return replace_all(std::move(url), "%H", iso.substr(11, 2));
}

std::string pageview_article_url(const std::string& pattern, const std::string& language, const std::string& title) {
    constexpr std::string_view digits = "0123456789ABCDEF";
    std::string encoded;
    for (unsigned char ch : title) {
        if ((ch >= 'A' && ch <= 'Z') || (ch >= 'a' && ch <= 'z') || (ch >= '0' && ch <= '9') ||
            ch == '-' || ch == '.' || ch == '_' || ch == '~') encoded.push_back(static_cast<char>(ch));
        else if (ch == ' ') encoded.push_back('_');
        else {
            encoded.push_back('%');
            encoded.push_back(digits[ch >> 4]);
            encoded.push_back(digits[ch & 15]);
        }
    }
    return replace_all(replace_all(pattern, "{language}", language), "{title}", encoded);
}

}  // namespace ghn
