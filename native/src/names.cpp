#include "names.hpp"

#include <algorithm>
#include <stdexcept>

#include "../third_party/tomlplusplus/toml.hpp"

#include "rx.hpp"

namespace ghn {
namespace {

Names& chosen() {
    static Names names;
    return names;
}

const std::vector<std::string> kWords = {"withheld_person", "person_held"};

}  // namespace

const Names& names() { return chosen(); }
void use_names(Names given) { chosen() = std::move(given); }
std::string format_name(const std::string& rest) { return names().formats + "." + rest; }

std::string outside_word(const std::string& own) {
    const auto found = names().words.find(own);
    return found == names().words.end() ? own : found->second;
}

Names read_names(const std::string& text, const std::string& origin) {
    const auto wrong = [&](const std::string& why) { throw std::runtime_error(origin + ": " + why); };
    toml::table table;
    try {
        table = toml::parse(text);
    } catch (const toml::parse_error& e) {
        wrong("is not TOML: " + std::string(e.description()));
    }
    static const Regex name("\\A[a-z][a-z0-9_]{0,40}\\z"), space("\\A[a-z][a-z0-9-]{0,40}\\z"), folder("\\A(?:[A-Za-z0-9][A-Za-z0-9._-]*/)+\\z");
    Names out;
    bool schema = false;
    const auto one = [&](const toml::node& node, const std::string& key) {
        const auto value = node.value_exact<std::string>();
        if (!value) wrong(key + " is text");
        return *value;
    };
    const auto many = [&](const toml::node& node, const std::string& key) {
        std::vector<std::string> list;
        if (!node.is_array()) wrong(key + " is a list of texts");
        for (const auto& item : *node.as_array()) list.push_back(one(item, key));
        return list;
    };
    for (const auto& [k, node] : table) {
        const std::string key(k.str());
        if (key == "schema") schema = one(node, key) == "ghimera.names/1";
        else if (key == "formats") out.formats = one(node, key);
        else if (key == "prefix") out.prefix = one(node, key);
        else if (key == "official_sources") out.official_sources = many(node, key);
        else if (key == "person_rulings") out.person_rulings = many(node, key);
        else if (key == "words") {
            if (!node.is_table()) wrong("words is a table");
            for (const auto& [w, value] : *node.as_table()) {
                const std::string word(w.str());
                if (std::find(kWords.begin(), kWords.end(), word) == kWords.end()) wrong("words." + word + " is not a word that can be named");
                out.words[word] = one(value, "words." + word);
                if (!name.search(out.words[word])) wrong("words." + word + " is small letters, digits and _");
            }
        } else wrong(key + " is not a name that can be given");
    }
    if (!schema) wrong("schema is ghimera.names/1");
    if (!space.search(out.formats)) wrong("formats is one word of small letters, digits and -");
    if (!folder.search(out.prefix) || out.prefix.find("..") != std::string::npos) wrong("prefix is one or more folders, each ending in /");
    for (const auto& source : out.official_sources)
        if (!name.search(source)) wrong("official_sources are small letters, digits and _");
    for (const auto& ruling : out.person_rulings)
        if (ruling.find_first_not_of(" \t") == std::string::npos) wrong("a person ruling is empty");
    return out;
}

}  // namespace ghn
