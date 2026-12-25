// The one fixed list of reasons a run, a page or a call is refused for, and the settings that no
// longer exist, refused by name. The words are the Python version's.
#pragma once
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>

#include "json.hpp"

namespace ghn {

struct Refusal {
    std::string_view code, sentence;
};

std::span<const Refusal> refusals();
std::string_view refusal_sentence(std::string_view code);  // empty for a code that is not on the list
// One line of at most 400 characters. Callers never pass a secret or a page's text.
std::string refusal_detail(const std::string& text);
std::string bound_detail(const std::string& bound, double used, double limit, const std::string& note = "");

class GhimeraRefused : public std::runtime_error {
public:
    GhimeraRefused(std::string_view code, const std::string& detail, bool transient = false);  // std::logic_error for a code off the list
    const std::string& code() const { return code_; }
    const std::string& detail() const { return detail_; }
    bool transient() const { return transient_; }  // a busy service: the same call may work later

private:
    std::string code_, detail_;
    bool transient_;
};

// Refuses a run or spend ceiling that version 0.4.12 removed. `section` is the table's name in a
// research recipe ("" is its top level); a table that never held one is left alone.
void refuse_removed(const json::Value& table, std::string_view section, const std::string& where = "");
// The same for every table of a whole research recipe.
void refuse_removed_settings(const json::Value& recipe);

}  // namespace ghn
