#include "spec_checks.hpp"

#include "html.hpp"
#include "rx.hpp"
#include "schedule.hpp"
#include "strict.hpp"

namespace ghn {
using strict::refuse;

const Regex& id_pattern() {
    static const Regex re("\\A[A-Za-z0-9][A-Za-z0-9._-]*\\Z");
    return re;
}

void check_patterns(const std::vector<std::string>& values, const std::string& where) {
    for (const auto& p : values) {
        try {
            check_pattern(p);
        } catch (const std::invalid_argument& e) {
            refuse(where, "pattern '" + p + "' " + e.what());
        }
    }
}

void check_selectors(const std::vector<std::string>& values, const std::string& where) {
    for (const auto& s : values) {
        std::string error = check_selector(s);
        if (!error.empty()) refuse(where, "selector '" + s + "': " + error);
    }
}

void check_zone(const std::string& zone, const std::string& where) {
    if (!zone_known(zone)) refuse(where, "unknown time zone '" + zone + "'");
}

}  // namespace ghn
