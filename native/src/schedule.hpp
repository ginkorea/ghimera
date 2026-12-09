// Five-field cron in a time zone, as ghimera.watch_schedule.CronSchedule.
#pragma once
#include <set>
#include <string>

namespace ghn {

class Cron {
public:
    static Cron parse(const std::string& expression);  // throws std::invalid_argument
    // The first matching minute strictly after `t` (epoch seconds), evaluated in `zone`.
    double next_after(double t, const std::string& zone = "UTC") const;
    const std::string& expression() const { return expression_; }

private:
    bool day_matches(int mday, int wday) const;
    std::string expression_;
    std::set<int> minutes_, hours_, days_, months_, weekdays_;
    bool days_restricted_ = false, weekdays_restricted_ = false;
};

// Offset of `zone` from UTC at instant `t`, seconds; throws for an unknown zone.
long zone_offset(const std::string& zone, double t);
bool zone_known(const std::string& zone);
// Local wall time (seconds since epoch as if UTC) in `zone` to the UTC instant.
double local_to_utc(const std::string& zone, double local_wall);

}  // namespace ghn
