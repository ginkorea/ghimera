// What a deployment calls things. The collector's own names are in the code; a platform that already has its own
// names for the same formats, words and folders gives them in one file (--names, docs/NAMES.md).
#pragma once
#include <map>
#include <string>
#include <vector>

namespace ghn {

struct Names {
    std::string formats = "ghimera";             // the word before the dot in "ghimera.external-item/2"
    std::string prefix = "external/";            // where items go in a store or folder when --prefix is not given
    std::vector<std::string> official_sources;   // more record sources, each an official publisher with one daily count
    std::map<std::string, std::string> words;    // withheld_person, person_held: what the platform writes for them
    std::vector<std::string> person_rulings;     // --person-ruling has to name one of these; none: any words do
    std::string file, sha256;                    // where they were read
};

const Names& names();
Names read_names(const std::string& toml, const std::string& origin);  // ghimera.names/1; throws what is wrong
void use_names(Names chosen);                                          // once, before anything runs

std::string format_name(const std::string& rest);  // "external-item/2" -> "ghimera.external-item/2"
std::string outside_word(const std::string& own);  // "withheld_person" -> what the platform calls it

}  // namespace ghn
