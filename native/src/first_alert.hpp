#pragma once

#include <set>

#include "movement.hpp"
#include "records.hpp"

namespace ghn {

struct FirstAlertPage {
    std::vector<EventRecord> events;
    size_t rows = 0;
};

FirstAlertPage first_alert_page(const FirstAlertRecipe& recipe, const std::string& body,
                                const std::string& response_url);
EventRecord first_alert_movement_event(const FirstAlertRecipe& recipe, const MovementAlert& alert);
FirstAlertPage first_alert_pageview_events(const FirstAlertRecipe& recipe, long long hour,
                                           const std::vector<long long>& counts, const json::Array& baseline);
class EditWindows {
public:
    explicit EditWindows(const FirstAlertRecipe::EditStream& recipe) : recipe_(recipe) {}
    void begin(double started);
    void observe(const std::string& frame);
    FirstAlertPage events(const FirstAlertRecipe& recipe) const;

private:
    struct Window {
        std::vector<long long> counts;
        std::set<std::string> seen;
    };
    const FirstAlertRecipe::EditStream& recipe_;
    long long first_ = 0;
    std::vector<Window> windows_;
};
bool first_alert_selected(const FirstAlertRecipe& recipe, const EventRecord& event);
std::string first_alert_url(const FirstAlertRecipe& recipe, const std::string& endpoint, double now, int page);
std::string first_alert_counter(const std::string& provider);
std::string first_alert_event_provider(const FirstAlertRecipe& recipe);
json::Value first_alert_delivery_checkpoint(const json::Value& item);

}  // namespace ghn
