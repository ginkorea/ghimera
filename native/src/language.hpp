// What language a text is in, told from its script and, where several languages share one, from its
// commonest words. The certainty is counted from the evidence, so a text that shows too little is
// left undecided, for the Python worker (lingua) or for nobody.
#pragma once
#include <string>
#include <vector>

namespace ghn {

struct LanguageRules {
    std::vector<std::string> languages{"zh", "ja", "en", "ko", "ru", "vi", "id", "ms", "tl", "th", "fr", "de", "es"};
    int min_chars = 20, max_chars = 3000;
    double min_confidence = 0.9, min_margin = 0.5;
};

struct LanguageGuess {
    std::string language = "und";  // zh-Hant or zh-Hans where the characters show which
    double confidence = 0, margin = 0;
    size_t sample_chars = 0;
    const char* settled_by = "";   // script, words, or nothing when undecided
    bool decided() const { return language != "und"; }
};

// The ISO 639-1 codes that can be told apart here.
const std::vector<std::string>& known_languages();
LanguageGuess guess_language(const std::string& text, const LanguageRules& rules);
// zh-Hant, zh-Hans, or zh when neither has more characters of its own.
std::string chinese_script(const std::string& text);
// Whether two tags name different languages; "zh-TW" and "zh-Hans" do not.
bool languages_differ(const std::string& declared, const std::string& found);

}  // namespace ghn
