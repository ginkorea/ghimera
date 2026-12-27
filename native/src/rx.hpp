// Python `re` patterns on PCRE2 (UTF + UCP, so \d, \w, \b and \s are Unicode as in Python 3).
// Python's \Z (absolute end) is PCRE2's \z; it is translated at compile time.
#pragma once
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace ghn {

struct RxMatch {
    size_t start = 0, end = 0;                        // byte offsets of the whole match
    std::vector<std::optional<std::string>> groups;   // group 0 = the whole match
    std::vector<std::pair<std::string, int>> names;   // name -> group number
    std::string group(size_t n) const { return n < groups.size() && groups[n] ? *groups[n] : std::string(); }
    std::optional<std::string> named(const std::string& name) const;
};

class Regex {
public:
    enum class Input { unicode, bytes };
    explicit Regex(const std::string& python_pattern, bool ignore_case = false, Input input = Input::unicode);
    ~Regex();
    Regex(const Regex&) = delete;
    Regex& operator=(const Regex&) = delete;
    Regex(Regex&&) noexcept;
    Regex& operator=(Regex&&) noexcept;

    std::optional<RxMatch> search(const std::string& subject, size_t start = 0) const;
    std::vector<RxMatch> finditer(const std::string& subject) const;
    // re.sub(pattern, replacement, subject); the replacement is Python's template (\1, \g<name>).
    std::string sub(const std::string& replacement, const std::string& subject) const;
    bool has_group(const std::string& name) const;
    const std::string& pattern() const { return pattern_; }

private:
    std::string pattern_;
    void* code_ = nullptr;  // pcre2_code_8*
    std::vector<std::pair<std::string, int>> names_;
};

// Compiles or throws std::invalid_argument naming why (the spec loader's check).
void check_pattern(const std::string& python_pattern);

}  // namespace ghn
