#define PCRE2_CODE_UNIT_WIDTH 8
#include "rx.hpp"

#include <cctype>
#include <pcre2.h>

#include <stdexcept>

namespace ghn {

namespace {

std::string translate(const std::string& p) {
    // \Z -> \z outside character classes; every other escape is passed through.
    std::string out;
    bool in_class = false;
    for (size_t i = 0; i < p.size(); ++i) {
        char c = p[i];
        if (c == '\\' && i + 1 < p.size()) {
            char n = p[i + 1];
            if (n == 'Z' && !in_class) out += "\\z";
            else { out += c; out += n; }
            ++i;
            continue;
        }
        if (c == '[' && !in_class) in_class = true;
        else if (c == ']' && in_class) in_class = false;
        out += c;
    }
    return out;
}

pcre2_code* compile(const std::string& pattern, bool icase, std::string* error, Regex::Input input) {
    int code = 0;
    PCRE2_SIZE offset = 0;
    uint32_t options = input == Regex::Input::unicode ? PCRE2_UTF | PCRE2_UCP | PCRE2_MATCH_INVALID_UTF : 0;
    if (icase) options |= PCRE2_CASELESS;
    std::string translated = translate(pattern);
    pcre2_code* re = pcre2_compile(reinterpret_cast<PCRE2_SPTR>(translated.data()), translated.size(), options,
                                   &code, &offset, nullptr);
    if (!re && error) {
        PCRE2_UCHAR buf[256];
        pcre2_get_error_message(code, buf, sizeof buf);
        *error = std::string(reinterpret_cast<char*>(buf)) + " at offset " + std::to_string(offset);
    }
    if (re) pcre2_jit_compile(re, PCRE2_JIT_COMPLETE);
    return re;
}

}  // namespace

std::optional<std::string> RxMatch::named(const std::string& name) const {
    for (const auto& n : names)
        if (n.first == name && static_cast<size_t>(n.second) < groups.size()) return groups[static_cast<size_t>(n.second)];
    return std::nullopt;
}

void check_pattern(const std::string& python_pattern) {
    std::string error;
    pcre2_code* re = compile(python_pattern, false, &error, Regex::Input::unicode);
    if (!re) throw std::invalid_argument("does not compile: " + error);
    pcre2_code_free(re);
}

Regex::Regex(const std::string& python_pattern, bool ignore_case, Input input) : pattern_(python_pattern) {
    std::string error;
    pcre2_code* re = compile(python_pattern, ignore_case, &error, input);
    if (!re) throw std::invalid_argument("pattern " + python_pattern + " does not compile: " + error);
    code_ = re;
    uint32_t count = 0, entry = 0;
    PCRE2_SPTR table = nullptr;
    pcre2_pattern_info(re, PCRE2_INFO_NAMECOUNT, &count);
    pcre2_pattern_info(re, PCRE2_INFO_NAMEENTRYSIZE, &entry);
    pcre2_pattern_info(re, PCRE2_INFO_NAMETABLE, &table);
    for (uint32_t i = 0; i < count; ++i) {
        PCRE2_SPTR e = table + i * entry;
        int number = (e[0] << 8) | e[1];
        names_.emplace_back(std::string(reinterpret_cast<const char*>(e + 2)), number);
    }
}

Regex::~Regex() {
    if (code_) pcre2_code_free(static_cast<pcre2_code*>(code_));
}

Regex::Regex(Regex&& o) noexcept : pattern_(std::move(o.pattern_)), code_(o.code_), names_(std::move(o.names_)) {
    o.code_ = nullptr;
}

Regex& Regex::operator=(Regex&& o) noexcept {
    if (this != &o) {
        if (code_) pcre2_code_free(static_cast<pcre2_code*>(code_));
        pattern_ = std::move(o.pattern_);
        code_ = o.code_;
        names_ = std::move(o.names_);
        o.code_ = nullptr;
    }
    return *this;
}

bool Regex::has_group(const std::string& name) const {
    for (const auto& n : names_)
        if (n.first == name) return true;
    return false;
}

std::optional<RxMatch> Regex::search(const std::string& subject, size_t start) const {
    auto* re = static_cast<pcre2_code*>(code_);
    pcre2_match_data* md = pcre2_match_data_create_from_pattern(re, nullptr);
    int rc = pcre2_match(re, reinterpret_cast<PCRE2_SPTR>(subject.data()), subject.size(), start, 0, md, nullptr);
    if (rc < 0) {
        pcre2_match_data_free(md);
        if (rc == PCRE2_ERROR_NOMATCH) return std::nullopt;
        throw std::runtime_error("regex match failed (" + std::to_string(rc) + ")");
    }
    uint32_t pairs = pcre2_get_ovector_count(md);
    PCRE2_SIZE* ov = pcre2_get_ovector_pointer(md);
    RxMatch m;
    m.start = ov[0];
    m.end = ov[1];
    for (uint32_t g = 0; g < pairs; ++g) {
        if (ov[2 * g] == PCRE2_UNSET) m.groups.emplace_back(std::nullopt);
        else m.groups.emplace_back(subject.substr(ov[2 * g], ov[2 * g + 1] - ov[2 * g]));
    }
    m.names = names_;
    pcre2_match_data_free(md);
    return m;
}

std::vector<RxMatch> Regex::finditer(const std::string& subject) const {
    std::vector<RxMatch> out;
    size_t pos = 0;
    while (pos <= subject.size()) {
        auto m = search(subject, pos);
        if (!m) break;
        size_t next = m->end;
        if (m->end == m->start) {
            // advance one code point past an empty match
            next = m->end + 1;
            while (next < subject.size() && (static_cast<unsigned char>(subject[next]) & 0xC0) == 0x80) ++next;
        }
        out.push_back(std::move(*m));
        pos = next;
    }
    return out;
}

std::string Regex::sub(const std::string& replacement, const std::string& subject) const {
    std::string out;
    size_t pos = 0;
    for (const auto& m : finditer(subject)) {
        out.append(subject, pos, m.start - pos);
        for (size_t i = 0; i < replacement.size(); ++i) {
            char c = replacement[i];
            if (c != '\\' || i + 1 >= replacement.size()) { out += c; continue; }
            char n = replacement[i + 1];
            if (n >= '0' && n <= '9') {
                out += m.group(static_cast<size_t>(n - '0'));
                ++i;
            } else if (n == 'g' && i + 2 < replacement.size() && replacement[i + 2] == '<') {
                size_t close = replacement.find('>', i + 3);
                std::string name = replacement.substr(i + 3, close - (i + 3));
                if (!name.empty() && std::isdigit(static_cast<unsigned char>(name[0]))) out += m.group(std::stoul(name));
                else out += m.named(name).value_or("");
                i = close;
            } else if (n == 'n') { out += '\n'; ++i; }
            else if (n == 't') { out += '\t'; ++i; }
            else if (n == '\\') { out += '\\'; ++i; }
            else { out += c; }
        }
        pos = m.end;
    }
    out.append(subject, pos, std::string::npos);
    return out;
}

}  // namespace ghn
