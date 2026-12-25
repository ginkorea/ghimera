// `ghimera-native golive`: a config and its decision reach the running collector's folder and file
// only when asked, in one step each, and can be taken back.
#include <algorithm>
#include <sys/file.h>
#include <fcntl.h>
#include <unistd.h>

#include <filesystem>
#include <sstream>

#include "golive.hpp"
#include "standing.hpp"
#include "testing.hpp"
#include "util.hpp"

using namespace ghn;

std::string temp_dir();

namespace {

std::string decision(const std::string& id, const std::string& hosts, const std::string& more = "decision = \"collect\"\nrobots = \"obey\"\n") {
    return "[[decision]]\nid = \"" + id + "\"\nsources = [\"outlet_fetch\"]\nhosts = [" + hosts + "]\n" + more;
}

const std::string kSchema = "schema = \"ghimera.decisions/1\"\n";

std::string config(const std::string& id, const std::string& host, const std::string& schedule = "0 * * * *") {
    return "schema = \"ghimera.watch/2\"\nwatch_id = \"" + id + "\"\ntitle = \"News of " + id + "\"\nrecord_source = \"outlet_fetch\"\nschedule = \"" +
           schedule + "\"\n[[sites]]\nsite_id = \"" + id + ".site\"\nhosts = [\"" + host + "\"]\nseeds = [{ url = \"https://" + host +
           "/\", kind = \"list\" }]\nfollow = ['/news/\\d+$']\n";
}

struct Desk {
    std::string dir = temp_dir(), specs = dir + "/specs", live = dir + "/decisions.toml";
    // The file as a person keeps it, with a comment and no newline at its end.
    std::string kept = kSchema + "# ours\n" + decision("other", "\"other.test\"") + "# the end";
    Desk() {
        std::filesystem::create_directories(specs);
        write_file_atomic(specs + "/other.toml", config("other", "other.test"), 0640);
        write_file_atomic(live, kept, 0640);
        write_file_atomic(dir + "/new.toml", config("fresh", "site.test"));
        write_file_atomic(dir + "/leave.toml", kSchema + decision("site.2026", "\"site.test\"") + decision("not-ours", "\"far.test\""));
        write_file_atomic(dir + "/list.html", "<a href='/news/1'>one</a><a href='/news/2'>two</a><a href='/news/3'>three</a>");
        write_file_atomic(dir + "/one.html", "<h1>First</h1><time datetime='2026-12-01T10:00:00Z'></time><article>" + std::string(200, 'a') + "</article>");
        write_file_atomic(dir + "/two.html", "<h1>Second</h1><article>" + std::string(200, 'b') + "</article>");
    }
    std::string said;
    int go(std::vector<std::string> arguments, bool pages = true) {
        arguments.insert(arguments.end(), {"--specs", specs, "--decisions", live});
        if (pages) arguments.insert(arguments.end(), {"--page", "https://site.test/=" + dir + "/list.html",
                                                      "--page", "https://site.test/news/1=" + dir + "/one.html", "--page", "https://site.test/news/2=" + dir + "/two.html"});
        std::ostringstream out;
        const int code = golive_command(arguments, out);
        said = out.str();
        return code;
    }
    bool says(const std::string& words) const { return said.find(words) != std::string::npos; }
    std::vector<std::string> files() const {
        std::vector<std::string> out;
        for (const auto& one : std::filesystem::directory_iterator(specs)) out.push_back(one.path().filename());
        std::sort(out.begin(), out.end());
        return out;
    }
    bool untouched() const { return read_file(live) == kept && !path_exists(specs + "/fresh.toml"); }
};

unsigned mode(const std::string& path) { return static_cast<unsigned>(std::filesystem::status(path).permissions()); }

}  // namespace

TEST(golive_shows_the_trial_and_changes_nothing_until_told) {
    Desk desk;
    const std::vector<std::string> ask{desk.dir + "/new.toml", "--decision", desk.dir + "/leave.toml"};
    CHECK_EQ(desk.go(ask), 0);
    CHECK(desk.says("fresh.site: 2 items, 0 comments; dates 2026-12-01; 1 without a date"));
    CHECK(desk.says("refused: "));
    CHECK(desk.says("Would add decision site.2026"));
    CHECK(desk.says("Nothing was changed. Add --yes"));
    CHECK(desk.untouched());
    CHECK_EQ(desk.files().size(), size_t{1});
    auto dry = ask;
    dry.push_back("--dry-run");
    CHECK_EQ(desk.go(dry, false), 0);  // no page is asked for: there is none here
    CHECK(!desk.says("Tried on"));
    CHECK(desk.says("Would put the config into"));
    CHECK(desk.untouched());
}

TEST(golive_puts_the_config_and_its_decision_where_serve_looks_and_undo_takes_both_back) {
    Desk desk;
    CHECK_EQ(desk.go({desk.dir + "/new.toml", "--decision", desk.dir + "/leave.toml", "--yes"}), 0);
    CHECK(desk.says("was not stopped, restarted or signalled"));
    CHECK_EQ(read_file(desk.specs + "/fresh.toml"), read_file(desk.dir + "/new.toml"));
    CHECK_EQ(mode(desk.specs + "/fresh.toml"), 0640u);
    CHECK_EQ(mode(desk.live), 0640u);
    const auto decisions = read_file(desk.live);
    CHECK(starts_with(decisions, desk.kept + "\n"));
    CHECK(decisions.find("site.2026") != std::string::npos);
    CHECK(decisions.find("not-ours") == std::string::npos);  // only what this site needs
    CHECK_EQ(load_watch_folder(desk.specs, [](const auto&, const auto&) { CHECK(false); }).size(), size_t{2});
    CHECK_EQ(desk.go({desk.dir + "/new.toml", "--yes"}), 0);
    CHECK(desk.says("Nothing to do"));

    CHECK_EQ(desk.go({"--undo", "fresh"}, false), 0);
    CHECK(desk.says("Would take fresh out"));
    CHECK(path_exists(desk.specs + "/fresh.toml"));
    CHECK_EQ(desk.go({"--undo", "fresh", "--yes"}, false), 0);
    CHECK(desk.untouched());
    CHECK(read_file(desk.specs + "/.golive/fresh.json").find("News of fresh") != std::string::npos);  // still kept
    CHECK_EQ(desk.go({"--undo", "fresh", "--yes"}, false), 1);
}

TEST(golive_changes_a_live_watch_only_when_it_is_named) {
    Desk desk;
    CHECK_EQ(desk.go({desk.dir + "/new.toml", "--decision", desk.dir + "/leave.toml", "--yes"}), 0);
    const auto first = read_file(desk.specs + "/fresh.toml");
    std::filesystem::rename(desk.specs + "/fresh.toml", desk.specs + "/named-by-hand.toml");
    write_file_atomic(desk.dir + "/new.toml", config("fresh", "site.test", "30 * * * *"));
    CHECK_EQ(desk.go({desk.dir + "/new.toml", "--yes"}), 1);
    CHECK(desk.says("--replace fresh"));
    CHECK_EQ(desk.go({desk.dir + "/new.toml", "--yes", "--replace", "other"}), 1);
    CHECK_EQ(read_file(desk.specs + "/named-by-hand.toml"), first);
    CHECK_EQ(desk.go({desk.dir + "/new.toml", "--yes", "--replace", "fresh"}), 0);
    CHECK_EQ(read_file(desk.specs + "/named-by-hand.toml"), read_file(desk.dir + "/new.toml"));
    CHECK(!path_exists(desk.specs + "/fresh.toml"));  // a second file would make two of it

    write_file_atomic(desk.specs + "/named-by-hand.toml", config("fresh", "site.test", "45 * * * *"));
    CHECK_EQ(desk.go({"--undo", "fresh", "--yes"}, false), 1);  // a person changed it since
    write_file_atomic(desk.specs + "/named-by-hand.toml", read_file(desk.dir + "/new.toml"));
    CHECK_EQ(desk.go({"--undo", "fresh", "--yes"}, false), 0);
    CHECK_EQ(read_file(desk.specs + "/named-by-hand.toml"), first);
}

TEST(golive_refuses_what_would_not_run_or_would_touch_other_watches) {
    Desk desk;
    const auto refused = [&](const std::string& words, std::vector<std::string> more = {}) {
        more.insert(more.begin(), {desk.dir + "/new.toml", "--yes"});
        CHECK_EQ(desk.go(more), 1);
        if (!desk.says(words)) std::cerr << desk.said;
        CHECK(desk.says(words));
        CHECK(desk.untouched());
    };
    refused("No decision lets the collector read this yet");
    const auto offer = [&](const std::string& text) {
        write_file_atomic(desk.dir + "/leave.toml", text);
        return std::vector<std::string>{"--decision", desk.dir + "/leave.toml"};
    };
    refused("would apply to every site", offer(kSchema + "[robots]\nmode = \"recorded_override\"\ndecision_id = \"d\"\ndecided_by = \"o\"\nreason = \"r\"\nrulings = [\"x\"]\n" + decision("site.2026", "\"site.test\"")));
    refused("says not to collect", offer(kSchema + decision("site.2026", "\"site.test\"", "decision = \"refuse\"\n")));
    refused("says something else", offer(kSchema + decision("other", "\"site.test\"")));
    // A decision that also covers what another live watch reads with none of its own.
    write_file_atomic(desk.specs + "/third.toml", config("third", "third.test"));
    refused("would change how other live watches are read (third)", offer(kSchema + decision("site.2026", "\"site.test\", \"third.test\"")));
    std::filesystem::remove(desk.specs + "/third.toml");
    const auto good = offer(kSchema + decision("site.2026", "\"site.test\""));
    write_file_atomic(desk.dir + "/list.html", "<p>Nothing here</p>");
    refused("the trial found nothing", good);
    const int held = ::open((desk.specs + "/.golive/lock").c_str(), O_RDWR);
    CHECK(::flock(held, LOCK_EX | LOCK_NB) == 0);
    refused("Another golive is at work", good);
    ::close(held);
    auto anyway = good;
    anyway.insert(anyway.end(), {desk.dir + "/new.toml", "--yes", "--anyway"});
    CHECK_EQ(desk.go(anyway), 0);
    CHECK_EQ(desk.go({desk.dir + "/new.toml"}, false), 0);
    write_file_atomic(desk.dir + "/new.toml", "schema = \"ghimera.watch/2\"\n");
    CHECK_EQ(desk.go({desk.dir + "/new.toml", "--yes"}), 1);
    CHECK(desk.says("can't be used yet"));
}

TEST(golive_finishes_what_was_cut_short) {
    Desk desk;
    CHECK_EQ(desk.go({desk.dir + "/new.toml", "--decision", desk.dir + "/leave.toml", "--yes"}), 0);
    std::filesystem::remove(desk.specs + "/fresh.toml");  // as after a crash between the two writes
    CHECK_EQ(desk.go({desk.dir + "/new.toml", "--yes"}), 0);
    CHECK_EQ(desk.go({"--undo", "fresh", "--yes"}, false), 0);
    CHECK(desk.untouched());
}
