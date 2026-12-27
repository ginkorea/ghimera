#include "dates.hpp"

#include <cstdio>
#include <ctime>
#include <map>
#include <vector>

#include "rx.hpp"
#include "schedule.hpp"
#include "util.hpp"

namespace ghn {

namespace {

const std::string kTime = "(?:[ T]*(?P<h>\\d{1,2})[:時时](?P<mi>\\d{2})(?:[:分](?P<s>\\d{2}))?)?";
const std::string kZone = "(?P<z>Z|[+-]\\d{2}:?\\d{2})?";

struct Pattern {
    std::string kind;
    Regex re;
};

const std::vector<Pattern>& patterns() {
    static const std::vector<Pattern>* p = [] {
        auto* v = new std::vector<Pattern>();
        v->push_back({"iso", Regex("(?P<y>\\d{4})-(?P<m>\\d{1,2})-(?P<d>\\d{1,2})"
                                   "(?:[T ](?P<h>\\d{1,2}):(?P<mi>\\d{2})(?::(?P<s>\\d{2})(?:\\.\\d+)?)?" + kZone + ")?")});
        v->push_back({"roc", Regex("(?:中華)?民國\\s*(?P<y>\\d{2,3})\\s*年\\s*(?P<m>\\d{1,2})\\s*月\\s*(?P<d>\\d{1,2})\\s*日" + kTime)});
        v->push_back({"era", Regex("(?P<era>令和|平成|昭和)\\s*(?P<y>\\d{1,2}|元)\\s*年\\s*(?P<m>\\d{1,2})\\s*月"
                                   "\\s*(?P<d>\\d{1,2})\\s*日" + kTime)});
        v->push_back({"cjk", Regex("(?P<y>\\d{4})\\s*年\\s*(?P<m>\\d{1,2})\\s*月\\s*(?P<d>\\d{1,2})\\s*日" + kTime)});
        v->push_back({"slash", Regex("(?P<y>\\d{4})[/.](?P<m>\\d{1,2})[/.](?P<d>\\d{1,2})"
                                     "(?:[ T]+(?P<h>\\d{1,2}):(?P<mi>\\d{2})(?::(?P<s>\\d{2}))?)?")});
        v->push_back({"roc_dot", Regex("(?<!\\d)(?P<y>1\\d{2})\\.(?P<m>\\d{1,2})\\.(?P<d>\\d{1,2})(?!\\d)")});
        v->push_back({"ctime", Regex("(?:Mon|Tue|Wed|Thu|Fri|Sat|Sun)\\s+(?P<mon>[A-Za-z]{3})\\s+(?P<d>\\d{1,2})\\s+"
                                     "(?P<h>\\d{1,2}):(?P<mi>\\d{2}):(?P<s>\\d{2})\\s+(?P<y>\\d{4})")});
        v->push_back({"mdy", Regex("(?P<mon>[A-Za-z]{3,9})\\.?\\s+(?P<d>\\d{1,2}),?\\s+(?P<y>\\d{4})"
                                   "(?:,?\\s+(?P<h>\\d{1,2}):(?P<mi>\\d{2}))?")});
        v->push_back({"dmy", Regex("(?P<d>\\d{1,2})\\s+(?P<mon>[A-Za-z]{3,9})\\.?,?\\s+(?P<y>\\d{4})"
                                   "(?:,?\\s+(?P<h>\\d{1,2}):(?P<mi>\\d{2}))?")});
        return v;
    }();
    return *p;
}

int month_of(const std::string& name) {
    static const std::map<std::string, int> months = {
        {"jan", 1}, {"january", 1}, {"feb", 2}, {"february", 2}, {"mar", 3}, {"march", 3}, {"apr", 4},
        {"april", 4}, {"may", 5}, {"jun", 6}, {"june", 6}, {"jul", 7}, {"july", 7}, {"aug", 8},
        {"august", 8}, {"sep", 9}, {"sept", 9}, {"september", 9}, {"oct", 10}, {"october", 10},
        {"nov", 11}, {"november", 11}, {"dec", 12}, {"december", 12}};
    std::string key = ascii_lower(name);
    while (!key.empty() && key.back() == '.') key.pop_back();
    auto it = months.find(key);
    return it == months.end() ? 0 : it->second;
}

std::string ascii_upper(std::string s) {
    for (char& c : s) if (c >= 'a' && c <= 'z') c = static_cast<char>(c - 32);
    return s;
}

int to_int(const std::string& digits) {
    // \d under UCP matches any Unicode decimal digit; NFKC-lite already folded the full-width ones.
    int v = 0;
    for (uint32_t cp : utf8_decode(digits)) {
        int d = -1;
        if (cp >= '0' && cp <= '9') d = static_cast<int>(cp - '0');
        else if (cp >= 0x0660 && cp <= 0x0669) d = static_cast<int>(cp - 0x0660);
        else if (cp >= 0x06F0 && cp <= 0x06F9) d = static_cast<int>(cp - 0x06F0);
        else if (cp >= 0x0966 && cp <= 0x096F) d = static_cast<int>(cp - 0x0966);
        if (d < 0) return -1;
        v = v * 10 + d;
    }
    return v;
}

bool valid_day(int y, int m, int d) {
    static const int dim[] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
    if (m < 1 || m > 12 || d < 1) return false;
    int days = dim[m - 1];
    if (m == 2 && ((y % 4 == 0 && y % 100 != 0) || y % 400 == 0)) days = 29;
    return d <= days;
}

long epoch_of(int y, int mo, int d, int h, int mi, int s) {
    struct tm tm{};
    tm.tm_year = y - 1900;
    tm.tm_mon = mo - 1;
    tm.tm_mday = d;
    tm.tm_hour = h;
    tm.tm_min = mi;
    tm.tm_sec = s;
    return static_cast<long>(timegm(&tm));
}

std::optional<ParsedDate> one(const std::string& kind, const RxMatch& m, const std::string& zone) {
    std::string year_text = m.named("y").value_or("");
    int year;
    if (kind == "era") {
        std::string era = m.named("era").value_or("");
        int base = era == "令和" ? 2018 : era == "平成" ? 1988 : 1925;
        year = base + (year_text == "元" ? 1 : to_int(year_text));
    } else if (kind == "roc" || kind == "roc_dot") {
        year = 1911 + to_int(year_text);
    } else {
        year = to_int(year_text);
    }
    int month;
    if (auto mon = m.named("mon")) {
        month = month_of(*mon);
        if (!month) return std::nullopt;
    } else {
        month = to_int(m.named("m").value_or(""));
    }
    auto hour = m.named("h"), minute = m.named("mi"), second = m.named("s");
    std::string precision = second ? "second" : minute ? "minute" : "day";
    int day = to_int(m.named("d").value_or(""));
    int h = hour ? to_int(*hour) : 0, mi = minute ? to_int(*minute) : 0, s = second ? to_int(*second) : 0;
    if (!valid_day(year, month, day) || h < 0 || h > 23 || mi < 0 || mi > 59 || s < 0 || s > 59 || year < 1)
        return std::nullopt;
    if (kind != "compact" && (year < 1990 || year > 2100)) return std::nullopt;
    long wall = epoch_of(year, month, day, h, mi, s);
    long offset;
    auto z = m.named("z");
    if (z && !z->empty()) {
        if (*z == "Z") offset = 0;
        else {
            int sign = (*z)[0] == '-' ? -1 : 1;
            std::string digits = replace_all(z->substr(1), ":", "");
            offset = sign * (std::stoi(digits.substr(0, 2)) * 3600 + std::stoi(digits.substr(2, 2)) * 60);
        }
    } else {
        offset = zone_offset(zone, local_to_utc(zone, static_cast<double>(wall)));
    }
    ParsedDate p;
    p.iso = iso_with_offset(year, month, day, h, mi, s, offset);
    p.raw = py_strip(m.group(0));
    p.precision = precision;
    p.epoch = static_cast<double>(wall - offset);
    return p;
}

}  // namespace

std::string iso_with_offset(int y, int mo, int d, int h, int mi, int s, long offset) {
    char buf[64];
    std::snprintf(buf, sizeof buf, "%04d-%02d-%02dT%02d:%02d:%02d", y, mo, d, h, mi, s);
    std::string out = buf;
    const auto a = offset < 0 ? 0UL - static_cast<unsigned long>(offset) : static_cast<unsigned long>(offset);
    char z[32];
    if (a % 60)
        std::snprintf(z, sizeof z, "%c%02lu:%02lu:%02lu", offset < 0 ? '-' : '+', a / 3600, (a % 3600) / 60, a % 60);
    else
        std::snprintf(z, sizeof z, "%c%02lu:%02lu", offset < 0 ? '-' : '+', a / 3600, (a % 3600) / 60);
    return out + z;
}

std::optional<ParsedDate> parse_compact_date(const std::string& text, const std::string& zone) {
    static const Regex pattern("\\A(?P<y>[0-9]{4})(?P<m>[0-9]{2})(?P<d>[0-9]{2})"
                               "(?:(?P<h>[0-9]{2})(?P<mi>[0-9]{2})(?P<s>[0-9]{2}))?\\z");
    auto match = pattern.search(text);
    return match ? one("compact", *match, zone) : std::nullopt;
}

std::optional<ParsedDate> parse_date(const std::string& text, const std::string& zone) {
    if (py_strip(text).empty()) return std::nullopt;
    std::string stripped = py_strip(nfkc_lite(text));
    // RFC 2822 (email.utils.parsedate_to_datetime): "Wed, 09 Dec 2026 09:50:30 GMT"
    static const Regex rfc("\\A(?:Mon|Tue|Wed|Thu|Fri|Sat|Sun),\\s+\\d{1,2}\\s+[A-Za-z]{3}\\s+\\d{4}");
    if (rfc.search(stripped)) {
        static const Regex full("\\A(?:Mon|Tue|Wed|Thu|Fri|Sat|Sun),\\s+(?P<d>\\d{1,2})\\s+(?P<mon>[A-Za-z]{3})\\s+"
                                "(?P<y>\\d{4})\\s+(?P<h>\\d{1,2}):(?P<mi>\\d{2})(?::(?P<s>\\d{2}))?\\s*(?P<z>[+-]\\d{4}|GMT|UTC|UT|Z|(?i:GMT|UTC|UT|Z|[AECMP][SD]T)(?![A-Za-z]))?");
        if (auto m = full.search(stripped)) {
            int y = to_int(*m->named("y")), mo = month_of(*m->named("mon")), d = to_int(*m->named("d"));
            int h = to_int(*m->named("h")), mi = to_int(*m->named("mi"));
            int s = m->named("s") ? to_int(*m->named("s")) : 0;
            if (mo && valid_day(y, mo, d) && h < 24 && mi < 60 && s < 60) {
                long wall = epoch_of(y, mo, d, h, mi, s);
                std::string zt = ascii_upper(m->named("z").value_or(""));
                long offset;
                if (zt.empty()) offset = zone_offset(zone, local_to_utc(zone, static_cast<double>(wall)));
                else if (zt == "GMT" || zt == "UTC" || zt == "UT" || zt == "Z") offset = 0;
                else if (zt.back() == 'T') offset = (static_cast<long>(std::string("AECMP").find(zt[0])) * -1 - (zt[1] == 'S' ? 4 : 3)) * 3600;
                else offset = (zt[0] == '-' ? -1 : 1) * (std::stoi(zt.substr(1, 2)) * 3600 + std::stoi(zt.substr(3, 2)) * 60);
                ParsedDate p;
                p.iso = iso_with_offset(y, mo, d, h, mi, s, offset);
                p.raw = stripped;
                p.precision = "second";
                p.epoch = static_cast<double>(wall - offset);
                return p;
            }
        }
    }
    std::optional<std::pair<size_t, ParsedDate>> best;
    for (const auto& pattern : patterns()) {
        for (const auto& found : pattern.re.finditer(stripped)) {
            auto parsed = one(pattern.kind, found, zone);
            if (parsed) {
                if (!best || found.start < best->first) best = std::make_pair(found.start, *parsed);
                break;
            }
        }
    }
    if (!best) return std::nullopt;
    return best->second;
}

std::optional<ParsedDate> date_in_url(const std::string& url, const std::string& zone) {
    static const std::vector<Regex>* forms = [] {
        auto* v = new std::vector<Regex>();
        v->emplace_back("/(?P<y>20\\d{2})/(?P<m>\\d{1,2})/(?P<d>\\d{1,2})/");
        v->emplace_back("(?<!\\d)(?P<y>20\\d{2})-(?P<m>\\d{2})-(?P<d>\\d{2})(?!\\d)");
        v->emplace_back("[a-z_/](?P<y>20\\d{2})(?P<m>[01]\\d)(?P<d>[0-3]\\d)(?:[_./-]|$)");
        return v;
    }();
    for (const auto& re : *forms) {
        if (auto m = re.search(url)) {
            auto parsed = one("iso", *m, zone);
            if (parsed) {
                parsed->raw = m->group(0);
                parsed->precision = "day";
                return parsed;
            }
        }
    }
    return std::nullopt;
}

}  // namespace ghn
