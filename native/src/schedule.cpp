#include "schedule.hpp"

#include <chrono>
#include <cmath>
#include <ctime>
#include <stdexcept>
#include <vector>

#include "util.hpp"

namespace ghn {

namespace {

const int kLow[5] = {0, 0, 1, 1, 0};
const int kHigh[5] = {59, 23, 31, 12, 7};
const char* kNames[5] = {"minute", "hour", "day-of-month", "month", "day-of-week"};

bool all_digits(const std::string& s) {
    if (s.empty()) return false;
    for (char c : s)
        if (c < '0' || c > '9') return false;
    return true;
}

std::set<int> field(const std::string& text, int index) {
    int low = kLow[index], high = kHigh[index];
    std::set<int> values;
    for (const std::string& part : split(text, ',')) {
        if (part.empty()) throw std::invalid_argument(std::string("empty ") + kNames[index] + " entry");
        std::string base = part, step_text;
        size_t slash = part.find('/');
        if (slash != std::string::npos) {
            base = part.substr(0, slash);
            step_text = part.substr(slash + 1);
        }
        int step = 1;
        if (slash != std::string::npos) {
            if (!all_digits(step_text) || std::stoi(step_text) < 1)
                throw std::invalid_argument(std::string(kNames[index]) + " step '" + step_text + "' is not a positive number");
            step = std::stoi(step_text);
        }
        int start, stop;
        if (base == "*") {
            start = low;
            stop = high;
        } else if (base.find('-') != std::string::npos) {
            std::string a = base.substr(0, base.find('-')), b = base.substr(base.find('-') + 1);
            if (!all_digits(a) || !all_digits(b))
                throw std::invalid_argument(std::string(kNames[index]) + " range '" + base + "' is not numeric");
            start = std::stoi(a);
            stop = std::stoi(b);
        } else if (all_digits(base)) {
            start = std::stoi(base);
            stop = slash != std::string::npos ? high : start;
        } else {
            throw std::invalid_argument(std::string(kNames[index]) + " entry '" + part + "' is not cron syntax");
        }
        if (!(low <= start && start <= high && low <= stop && stop <= high && start <= stop))
            throw std::invalid_argument(std::string(kNames[index]) + " '" + part + "' is outside " +
                                        std::to_string(low) + "-" + std::to_string(high));
        for (int v = start; v <= stop; v += step) values.insert(v);
    }
    if (index == 4 && values.count(7)) {
        values.erase(7);
        values.insert(0);
    }
    return values;
}

}  // namespace

bool zone_known(const std::string& zone) {
    try {
        (void)std::chrono::locate_zone(zone);
        return true;
    } catch (const std::exception&) {
        return false;
    }
}

long zone_offset(const std::string& zone, double t) {
    if (zone == "UTC") return 0;
    const auto* z = std::chrono::locate_zone(zone);
    auto info = z->get_info(std::chrono::sys_seconds{std::chrono::seconds{static_cast<long long>(std::floor(t))}});
    return static_cast<long>(info.offset.count());
}

double local_to_utc(const std::string& zone, double local_wall) {
    if (zone == "UTC") return local_wall;
    // Try the offset at the guessed instant, then refine once (DST edges resolve to the earlier).
    long off = zone_offset(zone, local_wall);
    double guess = local_wall - static_cast<double>(off);
    long off2 = zone_offset(zone, guess);
    return local_wall - static_cast<double>(off2);
}

Cron Cron::parse(const std::string& expression) {
    std::vector<std::string> parts = py_split(expression);
    if (parts.size() != 5)
        throw std::invalid_argument("cron '" + expression + "' needs five fields, has " + std::to_string(parts.size()));
    Cron c;
    c.expression_ = expression;
    c.minutes_ = field(parts[0], 0);
    c.hours_ = field(parts[1], 1);
    c.days_ = field(parts[2], 2);
    c.months_ = field(parts[3], 3);
    c.weekdays_ = field(parts[4], 4);
    c.days_restricted_ = parts[2] != "*";
    c.weekdays_restricted_ = parts[4] != "*";
    return c;
}

bool Cron::day_matches(int mday, int wday) const {
    bool day_ok = days_.count(mday) > 0;
    bool weekday_ok = weekdays_.count(wday) > 0;
    if (days_restricted_ && weekdays_restricted_) return day_ok || weekday_ok;
    return day_ok && weekday_ok;
}

double Cron::next_after(double t, const std::string& zone) const {
    long offset = zone_offset(zone, t);
    time_t local = static_cast<time_t>(std::floor(t)) + offset;
    local = local - (local % 60) + 60;  // the next whole minute, local wall time
    const time_t limit = local + 366LL * 5 * 86400;
    while (local < limit) {
        struct tm tm{};
        gmtime_r(&local, &tm);
        if (!months_.count(tm.tm_mon + 1)) {
            tm.tm_mday = 1;
            tm.tm_hour = 0;
            tm.tm_min = 0;
            tm.tm_mon += 1;
            local = timegm(&tm);
            continue;
        }
        if (!day_matches(tm.tm_mday, tm.tm_wday)) {
            tm.tm_hour = 0;
            tm.tm_min = 0;
            tm.tm_mday += 1;
            local = timegm(&tm);
            continue;
        }
        if (!hours_.count(tm.tm_hour)) {
            tm.tm_min = 0;
            tm.tm_hour += 1;
            local = timegm(&tm);
            continue;
        }
        if (!minutes_.count(tm.tm_min)) {
            local += 60;
            continue;
        }
        return local_to_utc(zone, static_cast<double>(local));
    }
    throw std::invalid_argument("cron '" + expression_ + "' never fires");
}

}  // namespace ghn
