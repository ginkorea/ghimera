#include "index.hpp"

#include <algorithm>
#include <memory>
#include <set>

#include "dates.hpp"
#include "rx.hpp"
#include "util.hpp"
#include "zip_bytes.hpp"

namespace ghn {
namespace {

class IndexRows {
public:
    IndexRows(const Seed& seed, const std::function<bool(const std::string&)>& accept,
              std::vector<std::string>& result)
        : delimiter_(seed.index_delimiter), url_column_(std::max(0, seed.index_url_column)),
          accept_(accept), result_(result) {}

    void read(std::string_view text) {
        while (!text.empty()) {
            const auto newline = text.find_first_of("\r\n");
            consume(text.substr(0, newline), newline != std::string_view::npos);
            if (newline == std::string_view::npos) break;
            finish_row();
            text.remove_prefix(newline + 1);
        }
    }

    void finish_member() {
        consume({}, true);
        finish_row();
    }

private:
    const std::string_view delimiter_;
    const size_t url_column_;
    const std::function<bool(const std::string&)>& accept_;
    std::vector<std::string>& result_;
    size_t column_ = 0;
    std::string delimiter_tail_;
    std::string field_;
    bool could_be_url_ = true;

    void consume(std::string_view text, bool end_of_row) {
        if (column_ > url_column_) return;
        std::string joined;
        if (!delimiter_tail_.empty()) {
            joined.swap(delimiter_tail_);
            joined.append(text);
            text = joined;
        }
        while (true) {
            const auto separator = text.find(delimiter_);
            if (separator == std::string_view::npos) break;
            if (column_ == url_column_) {
                append_field(text.substr(0, separator));
                finish_field();
                ++column_;
                return;
            }
            ++column_;
            text.remove_prefix(separator + delimiter_.size());
        }
        // A chunk can end partway through a multi-byte delimiter.
        size_t tail = 0;
        if (!end_of_row && delimiter_.size() > 1) {
            tail = std::min(text.size(), delimiter_.size() - 1);
            while (tail && !text.ends_with(delimiter_.substr(0, tail))) --tail;
            delimiter_tail_ = text.substr(text.size() - tail);
        }
        if (column_ == url_column_) append_field(text.substr(0, text.size() - tail));
    }

    void append_field(std::string_view text) {
        if (!could_be_url_) return;
        constexpr std::string_view http = "http://", https = "https://";
        if (field_.size() < https.size()) {
            const size_t bytes = std::min(text.size(), https.size() - field_.size());
            field_.append(text.substr(0, bytes));
            if (!http.starts_with(field_) && !https.starts_with(field_) && !field_.starts_with(http)) {
                could_be_url_ = false;
                return;
            }
            text.remove_prefix(bytes);
        }
        field_.append(text);
    }

    void finish_field() {
        if (!could_be_url_ || (!field_.starts_with("http://") && !field_.starts_with("https://"))) return;
        auto url = utf8_sanitize(field_);
        if (!accept_ || accept_(url)) result_.push_back(std::move(url));
    }

    void finish_row() {
        if (column_ == url_column_) finish_field();
        column_ = 0;
        field_.clear();
        could_be_url_ = true;
    }
};

}  // namespace

std::vector<IndexWindow> index_files(const std::string& text, const Seed& seed, size_t byte_limit) {
    const Regex pattern(seed.index_pointer_pattern);
    static const Regex urls("https?://\\S+");
    static const Regex timestamp("(?<![0-9])[0-9]{14}(?![0-9])");
    std::vector<IndexWindow> result;
    std::set<std::string> seen;
    size_t bytes = 0;
    auto add = [&](std::string url, bool named) {
        if (seen.count(url)) return;
        if (url.size() > byte_limit - bytes) throw std::runtime_error("index windows exceed the byte limit");
        bytes += url.size();
        seen.insert(url);
        result.push_back({std::move(url), named});
    };
    for (const auto& token : urls.finditer(text)) {
        auto url = token.group(0);
        if (pattern.search(url)) add(std::move(url), true);
    }
    if (!seed.index_window_minutes || !seed.index_backfill_windows) return result;
    const auto current = result;
    for (const auto& [url, named] : current) {
        const auto split = url.rfind('/');
        const auto name = url.substr(split == std::string::npos ? 0 : split + 1);
        auto stamp = timestamp.search(name);
        if (!stamp) continue;
        auto start = parse_compact_date(stamp->group(0), "UTC");
        if (!start) continue;
        for (int window = 1; window <= seed.index_backfill_windows; ++window) {
            auto earlier = utc_stamp(start->epoch - window * seed.index_window_minutes * 60.0);
            earlier = earlier.substr(0, 8) + earlier.substr(9, 6);
            add(url.substr(0, url.size() - name.size()) + replace_all(name, stamp->group(0), earlier), false);
        }
    }
    return result;
}

std::optional<std::vector<std::string>> index_links(
    std::string_view body, const Seed& seed, size_t decoded_limit,
    const std::function<bool(const std::string&)>& accept, const std::function<bool()>& cancelled) {
    const auto stopped = [&] { return cancelled && cancelled(); };
    if (stopped()) return std::nullopt;
    if (seed.index_delimiter.empty()) throw std::invalid_argument("index delimiter is empty");
    constexpr size_t block_bytes = 64 * 1024;
    std::vector<std::string> result;
    IndexRows rows(seed, accept, result);
    if (!body.starts_with("PK\x03\x04") && !body.starts_with("PK\x05\x06")) {
        while (!body.empty()) {
            if (stopped()) return std::nullopt;
            const auto block = body.substr(0, block_bytes);
            rows.read(block);
            body.remove_prefix(block.size());
        }
        rows.finish_member();
        if (stopped()) return std::nullopt;
        return result;
    }
    ZipBytes input{body};
    const auto archive = open_zip(input);
    if (!archive) throw std::runtime_error("invalid ZIP index");
    ZipInfo info{};
    if (unzGetGlobalInfo64(archive.get(), &info) != UNZ_OK)
        throw std::runtime_error("cannot read ZIP directory");
    if (info.number_entry == 0) return result;
    if (unzGoToFirstFile(archive.get()) != UNZ_OK) throw std::runtime_error("invalid first ZIP member");
    size_t expanded = 0;
    char buffer[block_bytes];
    for (ZPOS64_T i = 0; i < info.number_entry; ++i) {
        if (stopped()) return std::nullopt;
        ZipEntry entry{};
        if (unzGetCurrentFileInfo64(archive.get(), &entry, nullptr, 0, nullptr, 0, nullptr, 0) != UNZ_OK)
            throw std::runtime_error("cannot read ZIP member metadata");
        if (entry.uncompressed_size > decoded_limit - expanded)
            throw std::runtime_error("expanded index exceeds the byte limit");
        if (unzOpenCurrentFile(archive.get()) != UNZ_OK) throw std::runtime_error("cannot open ZIP member");
        size_t member_size = 0;
        while (true) {
            if (stopped()) return std::nullopt;
            const int n = unzReadCurrentFile(archive.get(), buffer, sizeof(buffer));
            if (n < 0) throw std::runtime_error("cannot read ZIP member");
            if (n == 0) break;
            if (static_cast<size_t>(n) > decoded_limit - expanded)
                throw std::runtime_error("expanded index exceeds the byte limit");
            expanded += static_cast<size_t>(n);
            member_size += static_cast<size_t>(n);
            rows.read(std::string_view(buffer, static_cast<size_t>(n)));
        }
        if (unzCloseCurrentFile(archive.get()) != UNZ_OK || member_size != entry.uncompressed_size)
            throw std::runtime_error("incomplete or corrupt ZIP member");
        rows.finish_member();
        if (i + 1 < info.number_entry && unzGoToNextFile(archive.get()) != UNZ_OK)
            throw std::runtime_error("invalid ZIP member sequence");
    }
    if (stopped()) return std::nullopt;
    return result;
}

}  // namespace ghn
