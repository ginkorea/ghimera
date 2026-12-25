// Publication dates as publishers write them (port of ghimera.watch_dates): ISO 8601, Y/M/D,
// 年月日, the ROC calendar, Japanese eras, RFC 2822, ctime (PTT), English month names.
#pragma once
#include <optional>
#include <string>

namespace ghn {

struct ParsedDate {
    std::string iso;        // Python datetime.isoformat() with offset
    std::string raw;        // the matched text
    std::string precision;  // second | minute | day
    double epoch = 0;
};

std::optional<ParsedDate> parse_date(const std::string& text, const std::string& zone = "UTC");
std::optional<ParsedDate> parse_compact_date(const std::string& text, const std::string& zone);
std::optional<ParsedDate> date_in_url(const std::string& url, const std::string& zone = "UTC");
// Python isoformat for a wall time with a fixed offset (seconds east of UTC).
std::string iso_with_offset(int y, int mo, int d, int h, int mi, int s, long offset);

}  // namespace ghn
