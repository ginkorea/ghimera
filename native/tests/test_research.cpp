// Whole research runs, from the question to the reviewed answer: against runs of the Python core
// (tools/make_research_golden.py), stopped at every place and gone on with, and on their own.
#include <algorithm>
#include <filesystem>
#include <mutex>

#include "collect_fakes.hpp"
#include "record_shapes.hpp"
#include "research.hpp"
#include "research_check.hpp"
#include "research_records.hpp"
#include "testing.hpp"

using namespace ghn::research;

std::string temp_dir();

namespace {

const json::Value& run_named(const std::string& name) {
    static const auto all = json::parse(read_file(std::string(GHN_FIXTURES) + "/research_golden.json"));
    for (const auto& run : all.find("runs")->as_array()) if (run.str("name") == name) return run;
    throw std::runtime_error("no such run: " + name);
}

const json::Value& all_pages() {
    static const auto all = json::parse(read_file(std::string(GHN_FIXTURES) + "/run_golden.json"));
    return *all.find("pages");
}

// The store's encoder over the made-up server.
struct Encodes : Encoder {
    EmbeddingClient client;
    ServiceEncoder all;
    Encodes(const EmbeddingService& service, ServiceWire& wire) : client(service, wire), all(client, client, {}, [](double) {}) {}
    std::vector<std::vector<float>> encode(const std::vector<std::string>& texts, bool query) override { return all.encode(texts, query); }
    size_t dimensions() const override { return all.dimensions(); }
    std::string identity() const override { return all.identity(); }
    json::Value last_call() const override { return all.last_call(); }
};

struct Bench {
    const json::Value& run;
    std::string folder;
    MadeUpSite site;
    FakeWire wire;
    // Page fetches and model calls can overlap. Allocate a crash snapshot
    // and copy its files under the same lock as the recorded reply index.
    std::mutex contact;
    size_t answered = 0;  // of the models' recorded replies
    std::function<void(const std::string& what)> before = [](const std::string&) {};
    Recipe recipe;
    State state{folder + "/state", true};
    std::shared_ptr<corpus::Library> store;

    explicit Bench(const std::string& name, const std::function<void(json::Value&)>& change = {}, const std::string& at = temp_dir()) : run(run_named(name)), folder(at), recipe(read(change)) {
        for (const auto& page : all_pages().as_array()) site.pages[page.str("url")] = page;
        wire.answer = [this](const FakeWire::Call& call) {
            std::lock_guard lock(contact);
            const auto& to = call.policy.endpoint;
            before(to);
            if (ends_with(to, "/embeddings")) return vectors_for(call.request.body, to.find(":10/") != std::string::npos);
            if (ends_with(to, "/search")) {
                for (const auto& [text, body] : run.find("searches")->members())
                    if (call.request.query.find("q=" + url_quote(text)) != std::string::npos) return FakeWire::json(body.as_string());
                throw std::runtime_error("a search that the recorded run did not make: " + call.request.query);
            }
            const auto& reply = run.find("replies")->as_array().at(answered++);
            return ServiceResponse{static_cast<int>(reply.integer("status")), reply.str("body"), {{"content-type", "application/json"}}};
        };
        site.asked = [this](const std::string& url) {
            std::lock_guard lock(contact);
            before(url);
        };
        if (const auto* files = run.find("store"); files && !files->is_null()) {
            auto config = *files->find("config");
            config.set("directory", folder + "/store");
            if (!std::filesystem::exists(folder + "/store")) {
                make_dirs(folder + "/store");
                write_file_atomic(folder + "/store/corpus.sqlite", gunzip(record::unpack_standard(files->str("sqlite"))));
            }
            store = std::make_shared<corpus::Library>(corpus::read_corpus_config(config), [this](const EmbeddingService& service) { return std::make_shared<Encodes>(service, wire); });
        }
    }
    Recipe read(const std::function<void(json::Value&)>& change) const {
        auto raw = json::parse(replace_all(replace_all(json::dump(*run.find("recipe")), "\"FOLDER\"", json::quote(folder + "/runs")), "\"GRAPH\"", json::quote(folder + "/graph")));
        if (change) change(raw);
        return Recipe::read(raw);
    }
    static std::string url_quote(const std::string& text) {
        std::string out;
        char hex[4];
        for (const unsigned char c : text) {
            if (std::isalnum(c) || c == '_' || c == '.' || c == '-' || c == '~') out += static_cast<char>(c);
            else if (c == ' ') out += '+';
            else std::snprintf(hex, sizeof hex, "%%%02X", c), out += hex;
        }
        return out;
    }
    World world() {
        World w{site, wire, state};
        w.reader = "fixture-reader@1";
        w.store = store;
        w.model = [this](const ModelService& service) { return std::make_unique<Timeless>(service, wire, recipe.research().integer("max_model_input_chars")); };
        w.clock = [] { return 0.0; };
        w.now = [] { return 1000000.0; };
        w.sleep = [](double) {};
        return w;
    }
    json::Value go(long long pause_after = 0) { return ResearchRun(recipe, world()).run(*run.find("request"), run.str("run_id"), pause_after); }
    json::Value go_on() {
        const auto saved = last_saved(recipe, run.str("run_id"));
        if (!saved) return ResearchRun(recipe, world()).begin_again(*run.find("request"), run.str("run_id"));
        return ResearchRun(recipe, world()).go_on(*saved, run.str("run_id"));
    }
};

void quiet(json::Value& value) {
    if (value.is_array()) for (auto& one : value.as_array()) quiet(one);
    if (!value.is_object()) return;
    if (value.has("operation_id")) value.set("operation_id", "");
    for (auto& [_, one] : value.members()) quiet(one);
}

// The log and the result, but for the clock, are those of the Python core.
void same_as_recorded(const Bench& b, json::Value result) {
    check_result(result);
    still(result);
    quiet(result);
    auto harvest = *result.find("harvest");
    StepRows rows;
    for (const auto& row : harvest.find("ledger")->as_array()) rows.push_back(&row);
    same_rows(rows, *b.run.find("rows"), b.run.str("name"));
    harvest.erase("ledger");
    auto receipt = *harvest.find("receipt");
    receipt.erase("effective_config");
    harvest.set("receipt", receipt);
    if (auto graph = *harvest.find("graph"); !graph.is_null()) {
        graph.set("config_digest", "");
        graph.set("checkpoint", {});
        harvest.set("graph", graph);
    }
    for (const auto& [key, value] : b.run.find("result")->members()) {
        const auto got = key == "harvest" ? json::quote(sha256_hex(record_json(harvest))) : record_json(result.find(key) ? *result.find(key) : json::Value());
        CHECK_EQ(key + " " + got, key + " " + record_json(value));
    }
}

}  // namespace

TEST(a_research_run_whose_answer_is_refused_once_is_the_python_cores_row_by_row) {
    Bench b("refused_once");
    const auto result = b.go();
    same_as_recorded(b, result);
    CHECK_EQ(b.answered, b.run.find("replies")->size());
}

TEST(a_research_run_that_looks_for_citing_pages_and_keeps_a_graph_is_the_python_cores) {
    Bench b("citing_until_nothing_new");
    same_as_recorded(b, b.go());
    CHECK_EQ(b.answered, b.run.find("replies")->size());
}

TEST(a_research_run_that_begins_from_kept_pages_and_reads_names_from_them_is_the_python_cores) {
    Bench b("from_kept_pages");
    same_as_recorded(b, b.go());
    CHECK_EQ(b.answered, b.run.find("replies")->size());
}

// The files of a run as they stand at each of its contacts with a server or site, which is where it may be cut off.
void cut_off_everywhere(const std::string& name, size_t least, const std::function<void(json::Value&)>& change = {}) {
    namespace fs = std::filesystem;
    struct Cut {
        std::string files, what;
        size_t answered;
        std::map<std::string, int> asked;
    };
    std::vector<Cut> cuts;
    std::string folder;
    const auto copies = temp_dir(), at = temp_dir();
    std::map<std::string, int> asked;
    json::Value whole;
    {
        Bench b(name, change, at);
        folder = b.folder;
        b.before = [&](const std::string& what) {
            cuts.push_back({copies + "/" + std::to_string(cuts.size()), what, b.answered, asked});
            fs::copy(b.folder, cuts.back().files, fs::copy_options::recursive);
            ++asked[what];
        };
        whole = b.go();
    }
    CHECK(cuts.size() > least);
    int held = 0;
    for (const auto& cut : cuts) {
        if (cut.what.find(":10/") != std::string::npos) continue;  // the store's own encoder, whose lost calls a person decides on
        fs::remove_all(folder);
        fs::copy(cut.files, folder, fs::copy_options::recursive);
        Bench b(name, change, folder);
        b.answered = cut.answered;
        auto now = cut.asked;
        b.before = [&](const std::string& what) { ++now[what]; };
        json::Value result;
        try {
            result = b.go_on();
        } catch (const ModelHeld& e) {  // it was sent, and nobody knows what became of it
            CHECK(cut.what.find("/chat/completions") != std::string::npos);
            CHECK_EQ(e.calls.size(), size_t{1});
            ++held;
            continue;
        } catch (const std::exception& e) {
            ++ghn_test::failures();
            std::cerr << "  cut off before " << cut.what << " (" << cut.files << "): " << e.what() << "\n";
            continue;
        }
        const auto where = " after a cut before " + cut.what + " " + cut.files;
        if (result.str("status") != whole.str("status")) {
            ++ghn_test::failures();
            for (const auto& row : result.find("harvest")->find("ledger")->as_array())
                if (record::given(row, "refusal") || row.str("event") == "stop") std::cerr << "  " << row.integer("sequence") << " " << row.str("event") << " " << row.str("url") << " " << row.str("detail") << "\n";
            std::cerr << where << "\n";
            continue;
        }
        CHECK_EQ(std::to_string(b.answered) + where, std::to_string(b.run.find("replies")->size()) + where);
        const auto &got = result.find("rounds")->as_array(), &want = whole.find("rounds")->as_array();
        CHECK_EQ(got.size(), want.size());
        for (size_t i = 0; i < std::min(got.size(), want.size()); ++i)
            for (const auto& [key, value] : want[i].members())
                if (!got[i].has(key) || !(*got[i].find(key) == value))
                    ++ghn_test::failures(), std::cerr << "  round " << i + 1 << " " << key << where << ": " << (got[i].has(key) ? record_json(*got[i].find(key)).substr(0, 300) : "nothing") << " / " << record_json(value).substr(0, 300) << "\n";
        for (const char* key : {"status", "stop_reason", "questions", "unresolved"}) CHECK_EQ(record_json(*result.find(key)) + where, record_json(*whole.find(key)) + where);
        for (const char* key : {"documents"}) CHECK_EQ(sha256_hex(record_json(*result.find("harvest")->find(key))) + where, sha256_hex(record_json(*whole.find("harvest")->find(key))) + where);
        if (const auto* graph = whole.find("harvest")->find("graph"); !graph->is_null()) CHECK_EQ(result.find("harvest")->find("graph")->find("nodes")->size(), graph->find("nodes")->size());
        for (const auto& [what, times] : now)
            if (starts_with(what, "https://")) CHECK_EQ(what + " " + std::to_string(times) + where, what + " " + std::to_string(asked[what]) + where);
    }
    CHECK_EQ(held, static_cast<int>(run_named(name).find("replies")->size()));
}

// What lets a run go on inside a round, as the second recorded run has it.
void with_recovery(json::Value& recipe) {
    const auto& other = *run_named("citing_until_nothing_new").find("recipe");
    for (const char* key : {"research_recovery", "source_work"}) recipe.set(key, *other.find(key));
}

TEST(a_research_run_cut_off_at_any_contact_goes_on_and_ends_the_same) { cut_off_everywhere("citing_until_nothing_new", 40); }
TEST(so_does_one_with_kept_pages_and_names_in_its_graph) { cut_off_everywhere("from_kept_pages", 20, with_recovery); }

// The store's answer came and the run was cut off before its log had it: asked under the number it had, answered from
// the store's own record of the call.
TEST(a_question_to_the_store_is_written_down_first_and_its_encoder_is_never_paid_twice) {
    namespace fs = std::filesystem;
    const auto at = temp_dir(), copies = temp_dir();
    std::vector<std::pair<std::string, size_t>> cuts;
    size_t paid = 0;
    json::Value whole;
    {
        Bench b("from_kept_pages", with_recovery, at);
        std::string open;
        auto world = b.world();
        world.now = [&] {
            std::lock_guard lock(b.contact);
            if (!open.empty()) {  // the run saves its place next: by now the store has answered
                fs::remove_all(open + "/store");
                fs::copy(b.folder + "/store", open + "/store", fs::copy_options::recursive);
                open.clear();
            }
            return 1000000.0;
        };
        b.before = [&](const std::string& what) {
            if (what.find(":10/") == std::string::npos) return;
            ++paid;
            cuts.push_back({open = copies + "/" + std::to_string(cuts.size()), b.answered});
            fs::copy(b.folder, open, fs::copy_options::recursive);
        };
        whole = ResearchRun(b.recipe, world).run(*b.run.find("request"), b.run.str("run_id"));
        check_result(whole);
    }
    size_t asked = 0, planned = 0;
    const auto& ledger = whole.find("harvest")->find("ledger")->as_array();
    for (const auto& row : ledger) {
        const auto* query = row.find("query_reservation");
        if (!query || query->str("channel") != "retained") continue;
        ++asked;
        planned += query->find("cursor")->str("stage") == "planned_retained";
        const auto text = record::unpack(query->str("request_json"));
        CHECK(row.str("event") == "query_intent" && row.str("reason") == "query_reserved" && query->str("provider") == "retained-corpus" && !record::given(*query, "search_reservation"));
        CHECK_EQ(query->integer("retained_reservation"), static_cast<int64_t>(asked));
        const auto ack = std::find_if(ledger.begin(), ledger.end(), [&](const auto& one) { return one.str("event") == "query_ack" && one.find("query_ack")->integer("reservation_sequence") == row.integer("sequence"); });
        CHECK(ack != ledger.end() && ack->str("reason") == "retained_query_ended");
        CHECK_EQ(json::parse(record::unpack(ack->find("query_ack")->str("result_json"))).str("query_text"), text);
    }
    CHECK(planned > 0 && asked == planned + 1 && asked == paid && cuts.size() == paid);
    for (const auto& [files, answered] : cuts) {
        fs::remove_all(at);
        fs::copy(files, at, fs::copy_options::recursive);
        Bench b("from_kept_pages", with_recovery, at);
        b.answered = answered;
        size_t again = 0;
        b.before = [&](const std::string& what) { again += what.find(":10/") != std::string::npos; };
        const auto result = b.go_on();
        const auto place = static_cast<size_t>(std::stoi(files.substr(files.rfind('/') + 1)));
        const auto& first = result.find("retrieval")->find("snapshots")->as_array().at(place);
        CHECK(first.find("query")->find("encoding_recovery")->find("reused")->as_bool());
        // The pages found first are named after that answer in the graph, and so in the recorded plans of round two.
        if (!place) continue;
        CHECK_EQ(result.str("status"), whole.str("status"));
        CHECK_EQ(result.find("retrieval")->find("observations")->size(), asked);
        CHECK_EQ(again, paid - 1 - place);
        check_result(result);
        size_t rows = 0;
        for (const auto& row : result.find("harvest")->find("ledger")->as_array()) rows += row.str("event") == "query_intent" && row.find("query_reservation")->str("channel") == "retained";
        CHECK_EQ(rows, asked);
    }
}

// One leaf of each kind of a result changed at a time: which of them the check does not notice.
void changed_leaves(const json::Value& from, const std::string& path, std::set<std::string>& done, const std::function<void(const std::string&, const json::Value&)>& visit) {
    if (from.is_object()) for (const auto& [key, one] : from.members()) {
        changed_leaves(one, path + "/" + key, done, [&](const std::string& at, const json::Value& other) { auto copy = from; copy.set(key, other); visit(at, copy); });
    }
    else if (from.is_array()) for (size_t i = 0; i < from.size(); ++i) {
        changed_leaves(from.as_array()[i], path, done, [&](const std::string& at, const json::Value& other) { auto copy = from; copy.as_array()[i] = other; visit(at, copy); });
    }
    else if (!from.is_null() && done.insert(path).second) {
        if (from.is_string()) visit(path, from.as_string().empty() ? json::Value("x") : json::Value((from.as_string()[0] == 'a' ? "b" : "a") + from.as_string().substr(1)));
        else if (from.is_bool()) visit(path, !from.as_bool());
        else visit(path, from.as_number() == static_cast<double>(static_cast<long long>(from.as_number())) ? json::Value(static_cast<long long>(from.as_number()) + 1) : json::Value(from.as_number() / 2));
    }
}

TEST(the_check_of_a_result_notices_all_that_follows_from_its_pages_and_log) {
    // What only the run itself, a site or a model could know, and how long things took.
    const std::set<std::string> free{"/harvest/goal/seeds", "/harvest/documents/duplicate_urls", "/harvest/documents/extracted/canonical_url", "/harvest/documents/extracted/language", "/harvest/documents/extracted/links/*",
        "/harvest/documents/extracted/title", "/harvest/documents/verdict/*", "/harvest/graph/checkpoint/*", "/harvest/graph/nodes/content_sha256", "/harvest/graph/nodes/source_url", "/harvest/ledger/detail",
        "/harvest/ledger/encoding_call/*", "/harvest/ledger/latency_seconds", "/harvest/ledger/model_intent/*", "/harvest/ledger/query_reservation/*", "/harvest/ledger/reason", "/harvest/ledger/reference/score",
        "/harvest/ledger/similarity/links/*", "/harvest/ledger/similarity/omitted_links", "/harvest/ledger/similarity/text_sha256", "/harvest/ledger/similarity/windows/*", "/harvest/ledger/source_acquisition/*",
        "/harvest/ledger/status", "/harvest/ledger/url", "/harvest/receipt/elapsed_seconds", "/review/claims/reason", "/review/reason", "/rounds/assessment/coverage/reason", "/rounds/collection_stop", "/rounds/discovered_urls",
        "/rounds/followed_leads", "/rounds/informed_questions/*", "/rounds/language_queries/*", "/rounds/number", "/rounds/omitted_queries/*", "/rounds/pages_by_grade/*", "/rounds/pages_by_language/*", "/rounds/searches_made",
        "/rounds/truncated_queries/*", "/search_observations/query/language"};
    size_t noticed = 0;
    for (const char* name : {"refused_once", "citing_until_nothing_new", "from_kept_pages"}) {
        Bench b(name);
        const auto result = b.go();
        std::set<std::string> done;
        changed_leaves(result, "", done, [&](const std::string& path, const json::Value& other) {
            if (path.find("effective_config") != std::string::npos) return;  // two records that have to be one
            try { check_result(other); } catch (const std::exception&) { ++noticed; return; }
            bool known = free.count(path) > 0;
            for (auto cut = path.rfind('/'); cut != 0 && cut != std::string::npos && !known; cut = path.rfind('/', cut - 1)) known = free.count(path.substr(0, cut) + "/*") > 0;
            if (!known) CHECK_EQ(std::string(name) + " " + path, "noticed");
        });
    }
    CHECK(noticed > 700);
}
