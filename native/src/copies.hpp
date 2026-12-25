// The same page twice: addresses that differ only in tracking parameters, and texts published at
// another address, exactly or with light edits (port of ghimera.content_dedup).
#pragma once
#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <vector>

#include "json.hpp"
#include "spec.hpp"

namespace ghn {

class State;

// The address without the tracking parameters the rules name; everything else stays as written.
std::string without_tracking(const std::string& url, const SamePage& rules);

struct TextPrint {
    std::string text_sha256, title_sha256, numbers_sha256, language;
    uint64_t simhash = 0;
    size_t chars = 0;
};
uint64_t simhash(const std::string& text, int shingle_chars);
TextPrint text_print(const std::string& title, const std::string& text, const std::string& language, const SamePage& rules);

struct MainCopy {
    std::string key, item_id, url, source_sha256;
    TextPrint print;
    long long order = 0;
};
struct CopyMatch {
    MainCopy main;
    std::string reason;  // content_sha256, normalized_text or simhash, as Python names them, or canonical_link
    int distance = 0;
};

// How a page is `main` over again, and how near (-2 same bytes, -1 same text, else the bits that differ), or nothing.
std::optional<std::pair<int, CopyMatch>> compare_copies(const MainCopy& main, const std::string& source_sha256, const TextPrint& print, const SamePage& rules);

// The main copies a watch has delivered, kept in its state so a later run still knows them.
class CopyIndex {
public:
    CopyIndex(State& state, const std::string& watch, const SamePage& rules);
    std::optional<CopyMatch> match(const std::string& key, const std::string& source_sha256, const TextPrint& print) const;
    // The main copy that names, or is, the address in this page's own rel=canonical link.
    std::optional<CopyMatch> same_address(const std::string& key, const std::string& canonical_key) const;
    void names_address(const std::string& key, const std::string& canonical_key);
    void put(MainCopy main);  // the oldest leave when the index is full
    void erase(const std::string& key);
    void note_copy(const std::string& main_key, const std::string& url, const std::string& reason);
    static std::string scope(const std::string& watch) { return "main_copies:" + watch; }
    static json::Value copies_of(State& state, const std::string& watch, const std::string& main_key);

private:
    State& state_;
    std::string watch_;
    const SamePage& rules_;
    std::map<std::string, MainCopy> held_;
    std::map<long long, std::string> order_;
};

}  // namespace ghn
