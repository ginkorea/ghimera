// Telling the language of a text here: which script it is written in, whose common words it has, and
// when to leave it open.
#include <map>
#include <set>

#include "language.hpp"
#include "testing.hpp"
#include "util.hpp"

using namespace ghn;

TEST(short_news_is_told_apart_in_the_languages_the_python_version_knows) {
    std::map<std::string, int> seen;
    for (const auto& line : split(read_file(std::string(GHN_FIXTURES) + "/languages.tsv"), '\n')) {
        if (line.empty()) continue;
        const auto row = split(line, '\t');
        const auto guess = guess_language(row[1], {});
        CHECK_EQ(guess.language, row[0]);
        CHECK(guess.confidence >= 0.9 && guess.margin >= 0.5);
        ++seen[row[0]];
    }
    CHECK_EQ(seen.size(), size_t(14));
}

TEST(a_text_that_shows_too_little_stays_open) {
    const auto open = [](const std::string& text, LanguageRules rules = {}) { return !guess_language(text, rules).decided(); };
    CHECK(open(""));
    CHECK(open("短い文"));                                                    // under min_chars
    CHECK(open("0912 345 678 / 2026-12-24 18:00 / +41 / 100%"));
    CHECK(open("Toyota Corolla Hybrid Geneva Lugano Basel Zurich"));          // names only
    CHECK(open("yang dan di ini itu dengan untuk dalam pada adalah akan"));   // as much Malay as Indonesian
    CHECK(open("Il comune ha detto che le due navi non sono ancora tornate nel porto della città."));  // Italian was not asked for
    CHECK(!open("Il comune ha detto che le due navi non sono ancora tornate nel porto della città.", {.languages = {"it", "es"}}));
    CHECK(open("Адміністрація порту повідомила, що пороми повернуться після ремонту."));  // Ukrainian, with only Russian asked for
    CHECK_EQ(guess_language("Адміністрація порту повідомила, що пороми повернуться після ремонту.", {.languages = {"ru", "uk"}}).language, std::string("uk"));
}

TEST(how_sure_it_must_be_is_a_setting) {
    const std::string little = "Ramalan cuaca Selangor: hujan dan ribut kerana angin";
    CHECK(!guess_language(little, {}).decided());
    const auto told = guess_language(little, {.min_confidence = 0.7, .min_margin = 0.3});
    CHECK_EQ(told.language, std::string("ms"));
    CHECK(told.confidence > 0.7 && told.confidence < 0.9);
    CHECK_EQ(guess_language("The office of the port said that it is open. 그리고 한국어 문장이 뒤에 길게 이어집니다 정말로 아주 길게", {.max_chars = 44}).language, std::string("en"));
}

TEST(mixed_scripts_are_read_as_a_person_would) {
    CHECK_EQ(guess_language("這家店的の字招牌很有名，許多觀光客都會停下來拍照留念。", {}).language, std::string("zh-Hant"));
    CHECK_EQ(guess_language("新型 iPhone 17 Pro Max と Apple Watch Ultra の発売日が決まりました", {}).language, std::string("ja"));
    CHECK_EQ(guess_language("東京都議会議員選挙候補者一覧 投票日は七月", {.languages = {"ja", "ko"}}).language, std::string("ja"));
    CHECK_EQ(chinese_script("山水人口"), std::string("zh"));
}

TEST(a_declared_language_disagrees_only_when_it_is_another_language) {
    CHECK(!languages_differ("zh-TW", "zh-Hans"));
    CHECK(!languages_differ("EN_us", "en"));
    CHECK(!languages_differ("fil", "tl"));
    CHECK(!languages_differ("", "en"));
    CHECK(!languages_differ("en", "und"));
    CHECK(languages_differ("en-US", "ja"));
}

TEST(all_candidate_languages_are_selectable_and_low_evidence_is_inconclusive) {
    const auto& all = known_languages();
    CHECK_EQ(std::set<std::string>(all.begin(), all.end()).size(), size_t(75));
    const LanguageRules rules{.languages = all};
    for (const auto& [code, news] : std::map<std::string, std::string>{
            {"fi", "Satama on nyt auki ja myös uusi reitti on jo käytössä."},
            {"sv", "Det är en ny väg och den är öppen för alla som bor här."},
            {"cy", "Mae yr adeilad wedi bod ar gau ac mae hyn yn newid hefyd."},
            {"sw", "Watu katika mji huu walisema kwamba hii ni habari ya mwaka kwa watu wote."},
            {"hu", "Az új híd még nem volt nyitva és csak két nap után nyílik meg."},
            {"az", "Bu gün şəhər üçün yeni bir yol və daha bir körpü açılıb."},
            {"zu", "Kukhona abantu futhi lokhu kusho ukuthi izwe kanye nabo."}})
        CHECK_EQ(guess_language(news, rules).language, code);
    CHECK(!guess_language("Lima Oslo Cebu Riga Bern Tokyo", rules).decided());
}
