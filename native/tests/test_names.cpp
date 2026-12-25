// What a deployment calls things: read strictly, and used where items and saved state leave or come in.
#include "item.hpp"
#include "names.hpp"
#include "testing.hpp"

using namespace ghn;

namespace {

struct Called {  // for one test
    explicit Called(const std::string& toml) { use_names(read_names("schema = \"ghimera.names/1\"\n" + toml, "names.toml")); }
    ~Called() { use_names({}); }
};

std::string refused(const std::string& toml) {
    try {
        read_names(toml, "names.toml");
    } catch (const std::exception& e) {
        return e.what();
    }
    return "";
}

}  // namespace

TEST(without_a_names_file_everything_has_the_collectors_own_name) {
    CHECK_EQ(item_schema(), std::string("ghimera.external-item/2"));
    CHECK_EQ(names().prefix, std::string("external/"));
    CHECK_EQ(outside_word("withheld_person"), std::string("withheld_person"));
    CHECK(!official_source("press_office"));
    CHECK(person_ruling_given("decided on 3 December") && !person_ruling_given("") && !person_ruling_given("  "));
}

TEST(a_platform_gives_its_own_names_for_formats_folders_words_and_rulings) {
    Called c("formats = \"acme\"\nprefix = \"feeds/incoming/\"\nofficial_sources = [\"press_office\"]\n"
             "person_rulings = [\"ruling-7\"]\n[words]\nwithheld_person = \"held_back\"\n");
    CHECK_EQ(item_schema(), std::string("acme.external-item/2"));
    CHECK_EQ(format_name("external-collector-state/1"), std::string("acme.external-collector-state/1"));
    CHECK_EQ(names().prefix, std::string("feeds/incoming/"));
    CHECK_EQ(outside_word("withheld_person"), std::string("held_back"));
    CHECK_EQ(outside_word("person_held"), std::string("person_held"));
    CHECK(official_source("press_office"));
    CHECK(person_ruling_given("owner, 3 December, ruling-7") && !person_ruling_given("decided on 3 December"));
}

TEST(a_names_file_with_a_mistake_says_which) {
    const std::string head = "schema = \"ghimera.names/1\"\n";
    CHECK(refused("formats = \"acme\"\n").find("schema is ghimera.names/1") != std::string::npos);
    CHECK(refused(head + "formats = \"Acme Corp\"\n").find("formats is one word") != std::string::npos);
    CHECK(refused(head + "prefix = \"no-slash\"\n").find("each ending in /") != std::string::npos);
    CHECK(refused(head + "prefix = \"/etc/\"\n").find("each ending in /") != std::string::npos);
    CHECK(refused(head + "official_sources = \"one\"\n").find("is a list") != std::string::npos);
    CHECK(refused(head + "[words]\nitem = \"x\"\n").find("words.item is not a word") != std::string::npos);
    CHECK(refused(head + "colour = \"red\"\n").find("colour is not a name") != std::string::npos);
    CHECK(refused(head + "person_rulings = [\"\"]\n").find("ruling is empty") != std::string::npos);
    CHECK(refused(head).empty());
}
