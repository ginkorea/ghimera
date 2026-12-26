#pragma once

#include <algorithm>
#include <optional>
#include <span>

namespace ghn {

struct AdaptiveRevisit {
    int minimum = 0, maximum = 0;
    explicit operator bool() const { return minimum > 0; }

    double next(double observed, double changed) const {
        // A change resets the interval. Silence between successful observations
        // cannot by itself move the deadline.
        int interval = minimum;
        const double age = observed - changed;
        while (interval < maximum && age >= 2.0 * interval - minimum)
            interval = std::min(interval * 2, maximum);
        return observed + interval;
    }
};

// Ages are relative to first discovery. State belongs to the caller so a
// failed request cannot consume a visit. One schedule can serve many items.
class Revisit {
public:
    explicit Revisit(std::span<const int> ages) : ages_(ages) {}

    // Pages and threads advance by one completed visit, including late runs.
    bool due(double first_seen, long long completed, double now) const {
        return completed >= 0 && static_cast<size_t>(completed) < ages_.size() &&
               now - first_seen >= ages_[static_cast<size_t>(completed)];
    }

    std::optional<double> next(double first_seen, size_t completed) const {
        if (completed >= ages_.size()) return std::nullopt;
        return first_seen + ages_[completed];
    }

    // A complete scan of a paginated comment list covers all elapsed ages.
    std::optional<double> after_scan(double first_seen, double now) const {
        auto it = std::upper_bound(ages_.begin(), ages_.end(), now - first_seen);
        if (it == ages_.end()) return std::nullopt;
        return first_seen + *it;
    }

private:
    std::span<const int> ages_;
};

}  // namespace ghn
