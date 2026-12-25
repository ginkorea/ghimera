// Collecting pages for a question: the loop, scoring by meaning and judging on passages, against
// whole runs of the Python core (tools/make_run_golden.py) and on their own.
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <fstream>
#include <thread>

#include "ai_client.hpp"
#include "collect.hpp"
#include "collect_fakes.hpp"
#include "record_json.hpp"
#include "run_vectors.hpp"
#include "state.hpp"
#include "testing.hpp"
#include "util.hpp"

using namespace ghn;
using namespace ghn::ai;

std::string temp_dir();

namespace {

const json::Value& golden() {
    static const auto all = json::parse(read_file(std::string(GHN_FIXTURES) + "/run_golden.json"));
    return all;
}

const json::Value& run_named(const std::string& name) {
    for (const auto& run : golden().find("runs")->as_array()) if (run.str("name") == name) return run;
    throw std::runtime_error("no such run: " + name);
}

// Everything a run needs, with the settings of one of the Python runs.
struct Bench {
    const json::Value& run;
    MadeUpSite site;
    FakeWire wire;
    std::function<ServiceResponse()> judge_says;
    std::vector<double> waits;
    CollectRules rules;
    ScoringRules scoring;
    ModelService service;
    RetryPolicy retry;
    std::unique_ptr<MemoryLog> log = std::make_unique<MemoryLog>();
    std::unique_ptr<Timeless> model;
    std::unique_ptr<EmbeddingClient> passages, queries;
    std::unique_ptr<RunVectors> vectors;
    std::unique_ptr<PageScorer> scorer;
    std::unique_ptr<AiRole> judge;
    std::unique_ptr<ModelLog> models;
    std::unique_ptr<Collection> collection;
    Collection::Options options;
    Scope scope{{"example.org"}, {"text/html"}, {80, 443}, 2};

    explicit Bench(const std::string& name = "by_question") : run(run_named(name)) {
        strict::Model recipe(*run.find("recipe"), "");
        rules = read_collect(recipe);
        scoring = read_scoring(*recipe.get("scoring"));
        recipe.get("model_work");
        recipe.finish();
        service = read_model_service(*run.find("judge"), "models.judge");
        check_together(rules, service, scoring);
        wire.answer = [this](const FakeWire::Call& call) { return ends_with(call.policy.endpoint, "/embeddings") ? vectors_for(call.request.body) : judge_says(); };
        judge_says = [] { return FakeWire::json(completion(reading())); };
        options.clock = [] { return 0.0; };
        options.sleep = [this](double seconds) { waits.push_back(seconds); };
    }
    // The run's own pages and the replies its judge gave, in order.
    void as_recorded() {
        for (const auto& page : golden().find("pages")->as_array()) site.pages[page.str("url")] = page;
        judge_says = [this, next = size_t{0}]() mutable {
            const auto& reply = run.find("replies")->as_array().at(next++);
            return ServiceResponse{static_cast<int>(reply.integer("status")), reply.str("body"), {{"content-type", "application/json"}}};
        };
    }
    Collection& start(AiModel* instead = nullptr, bool words_only = false) {
        model = std::make_unique<Timeless>(service, wire);
        judge = std::make_unique<AiRole>(service, instead ? *instead : *model);
        if (run.find("recipe")->has("model_work")) models = std::make_unique<ModelLog>(*log, *run.find("recipe"));
        if (words_only) scorer = std::make_unique<KeywordScorer>();
        else {
            passages = std::make_unique<EmbeddingClient>(scoring.encoder, wire);
            queries = std::make_unique<EmbeddingClient>(scoring.intent_encoder(), wire);
            MeaningScorer::Options how;
            if (!run.find("references")->is_null()) how.references.emplace(*run.find("references"));
            how.retry = rules.model_retry;
            how.sleep = options.sleep;
            how.keep_readings = rules.judgment.has_value();
            // The counts belong to the collection, which is made after the scorer.
            struct Later : PageScorer {
                std::unique_ptr<PageScorer> scorer;
                std::vector<PageLink> score(const Question& q, const KeptPage& p, StepLog& l, RunSpend& s) override { return scorer->score(q, p, l, s); }
            };
            auto later = std::make_unique<Later>();
            auto* const inner = later.get();
            scorer = std::move(later);
            collection = std::make_unique<Collection>(rules, Question{golden().str("question"), {kHost + "start"}}, Collection::Ports{site, *scorer, *judge, *log, models.get()}, options);
            if (scoring.log_vectors) {
                vectors = std::make_unique<RunVectors>(scoring, "golden-" + replace_all(run.str("name"), "_", "-"), run.str("header_sha256"), *log, collection->spend());
                how.vectors = vectors.get();
            }
            inner->scorer = std::make_unique<MeaningScorer>(scoring, *passages, *queries, std::move(how));
            return *collection;
        }
        collection = std::make_unique<Collection>(rules, Question{golden().str("question"), {kHost + "start"}}, Collection::Ports{site, *scorer, *judge, *log, models.get()}, options);
        return *collection;
    }
    std::string go(std::optional<long long> limit = {}, bool grade = true) { return collection->collect(scope, {kHost + "start"}, limit, grade); }
    int events(const std::string& event, const std::string& reason = "") const {
        const auto rows = log->rows();
        return static_cast<int>(std::count_if(rows.begin(), rows.end(), [&](const auto* row) { return row->str("event") == event && (reason.empty() || row->str("reason") == reason); }));
    }
    int encodings() const { return wire.asked(scoring.encoder.http.endpoint); }
};

void same_as_recorded(Bench& b, const std::string& stop) {
    CHECK_EQ(stop, b.run.str("stop"));
    const auto rows = b.log->rows();
    same_rows(rows, *b.run.find("rows"), b.run.str("name"));
    json::Array pages;
    for (const auto& page : b.collection->pages())
        pages.push_back(json::Array{page->url, strings(page->duplicate_urls), page->reading.decision, page->reading.grade(), page->reading.grade() == "unjudged" ? "" : page->reading.reason});
    CHECK_EQ(json::dump(json::Value(pages)), json::dump(*b.run.find("pages")));
    CHECK_EQ(json::dump(strings(b.collection->followed_leads())), json::dump(*b.run.find("followed")));
    const auto& s = b.collection->spend();
    CHECK_EQ(json::dump(json::Value(json::Array{s.fetches.load(), s.bytes_read.load(), s.judge_calls.load(), s.encoding_calls.load(), s.encoding_chars.load()})), json::dump(*b.run.find("spend")));
    auto state = *b.run.find("state");  // a heap there, sorted here
    auto frontier = state.find("frontier")->as_array();
    std::sort(frontier.begin(), frontier.end(), [](const auto& x, const auto& y) {
        return std::make_tuple(x.as_array()[0].as_number(), x.as_array()[1].as_string()) < std::make_tuple(y.as_array()[0].as_number(), y.as_array()[1].as_string());
    });
    state.set("frontier", frontier);
    CHECK_EQ(record_json(b.collection->state()), record_json(state));
    // The counts can be had back from the log alone.
    RunSpend again;
    again.restore(rows);
    CHECK_EQ(json::dump(again.json()), json::dump(b.collection->spend().json()));
}

}  // namespace

TEST(a_run_by_the_questions_own_vector_is_the_python_cores_row_by_row) {
    Bench b("by_question");
    b.as_recorded();
    b.start();
    same_as_recorded(b, b.go());
    CHECK_EQ(b.waits.size(), size_t{2});  // the judge was busy twice, and each try is in the log
}

TEST(a_run_by_pinned_vectors_stops_when_nothing_new_turns_up_like_python) {
    Bench b("pinned_until_nothing_new");
    b.as_recorded();
    b.start();
    same_as_recorded(b, b.go());
}

TEST(a_run_judged_on_passages_is_the_python_cores_row_by_row) {
    Bench b("on_passages");
    b.as_recorded();
    b.start();
    same_as_recorded(b, b.go());
}

TEST(a_run_with_kept_vectors_is_the_python_cores_and_reads_them_after_a_stop) {
    Bench b("kept_vectors");
    b.as_recorded();
    b.start();
    same_as_recorded(b, b.go());

    // Stopped after the third page's vectors were in, before they were used.
    Bench first("kept_vectors");
    first.as_recorded();
    std::vector<std::pair<json::Value, std::vector<KeptPage>>> saved;
    first.options.progressed = [&] {
        std::vector<KeptPage> pages;
        for (const auto& page : first.collection->pages()) pages.push_back(*page);
        saved.emplace_back(first.collection->state(), pages);
    };
    first.start();
    first.go();
    const auto rows = first.log->rows();
    size_t cut = 0;
    for (int scored = 0; scored < 2; ++cut) scored += rows[cut]->str("event") == "scoring";
    --cut;
    json::Array earlier;
    int sent = 0;
    for (size_t i = 0; i < cut; ++i) {
        earlier.push_back(*rows[i]);
        sent += rows[i]->has("run_encoding_intent");
    }

    Bench second("kept_vectors");
    second.as_recorded();
    second.judge_says = [] { return FakeWire::json(completion(reading())); };
    second.log = std::make_unique<MemoryLog>(nullptr, earlier);
    second.start().restore(saved.at(2).first, saved.at(2).second);
    CHECK_EQ(second.collection->spend().encoding_calls.load(), static_cast<long long>(sent));
    CHECK_EQ(second.go(), std::string("frontier_empty"));
    CHECK_EQ(second.events("run_encoding_replay"), 2);
    CHECK_EQ(second.encodings(), first.encodings() - sent);
    CHECK_EQ(second.collection->pages().size(), first.collection->pages().size());
    for (size_t i = 0; i < second.collection->pages().size(); ++i) CHECK_EQ(second.collection->pages()[i]->url, first.collection->pages()[i]->url);

    // A call that was sent and never answered holds the rest: nothing is sent again by itself.
    earlier.pop_back();
    Bench held("kept_vectors");
    held.as_recorded();
    held.log = std::make_unique<MemoryLog>(nullptr, earlier);
    held.start().restore(saved.at(2).first, saved.at(2).second);
    CHECK_EQ(held.go(), std::string("frontier_empty"));
    CHECK_EQ(held.encodings(), 0);
    CHECK_EQ(unknown_encodings(held.log->rows()).size(), size_t{1});
    CHECK(held.events("refusal", "model_unavailable") >= 2);
}

namespace {

// `wide` pages, each linking to the next ones, so that several can be read at a time.
void many_pages(Bench& b, int count) {
    std::vector<std::string> links;
    for (int i = 0; i < count; ++i) links.push_back("ports" + std::to_string(i));
    b.site.add("start", "All about ports.", links);
    for (int i = 0; i < count; ++i) b.site.add(links[static_cast<size_t>(i)], "Ports, part " + std::to_string(i));
    b.rules.grade_interval = 1000;
    b.rules.saturation_window = 1000;
    b.rules.max_links_per_page = 100;
}

Execution at_once(long long sources, long long judges) {
    return read_execution(fields({{"schema", "ghimera.execution/1"}, {"active_sources", sources}, {"extraction_workers", 2}, {"scoring_workers", 2}, {"judge_workers", judges},
                                  {"semantic_workers", 1}, {"visual_workers", 1}}));
}

}  // namespace

TEST(pages_are_read_side_by_side_within_the_set_numbers_and_each_only_once) {
    Bench b;
    many_pages(b, 12);
    b.rules.execution = at_once(4, 2);
    std::atomic<int> reading_now = 0, most_read = 0, judging_now = 0, most_judged = 0;
    const auto busy = [](std::atomic<int>& now, std::atomic<int>& most) {
        const int mine = ++now;
        for (int seen = most; seen < mine && !most.compare_exchange_weak(seen, mine);) {}
        std::this_thread::sleep_for(std::chrono::milliseconds(15));
        --now;
    };
    b.site.asked = [&](const std::string&) { busy(reading_now, most_read); };
    b.judge_says = [&] { busy(judging_now, most_judged); return FakeWire::json(completion(reading())); };
    b.start(nullptr, true);
    CHECK_EQ(b.go(), std::string("frontier_empty"));
    CHECK_EQ(b.collection->pages().size(), size_t{13});
    CHECK_EQ(b.site.fetched.size(), size_t{13});
    CHECK(most_read > 1 && most_read <= 4);
    CHECK_EQ(most_judged.load(), 2);
    const auto rows = b.log->rows();
    for (size_t i = 0; i < rows.size(); ++i) CHECK_EQ(rows[i]->integer("sequence"), static_cast<long long>(i));

    // A page limit counts the pages in progress too.
    Bench few;
    many_pages(few, 12);
    few.rules.execution = at_once(4, 2);
    few.start(nullptr, true);
    CHECK_EQ(few.go(5), std::string("round_limit"));
    CHECK_EQ(few.site.fetched.size(), size_t{5});
    CHECK_EQ(few.go(5), std::string("round_limit"));  // the next round goes on
    CHECK_EQ(few.go(5), std::string("frontier_empty"));
    CHECK_EQ(few.collection->pages().size(), size_t{13});
}

TEST(side_by_side_the_run_ends_when_the_judge_is_satisfied_and_nothing_goes_on) {
    Bench b;
    many_pages(b, 40);
    b.rules.execution = at_once(3, 3);
    b.rules.grade_interval = 4;
    std::atomic<int> grades = 0;
    b.wire.answer = [&](const FakeWire::Call& call) {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
        if (call.request.body.find("satisfied") == std::string::npos) return FakeWire::json(completion(reading()));
        ++grades;
        return FakeWire::json(completion(fields({{"satisfied", true}, {"confidence", 0.95}, {"reason", "enough"}})));
    };
    b.start(nullptr, true);
    CHECK_EQ(b.go(), std::string("goal_satisfied"));
    CHECK_EQ(grades.load(), 1);
    const auto fetched = b.site.fetched.size();
    CHECK(fetched >= 4 && fetched < 41);
    std::this_thread::sleep_for(std::chrono::milliseconds(30));
    CHECK_EQ(b.site.fetched.size(), fetched);

    // Pages in progress may bring something new, so they end before the run counts as saturated.
    Bench dry;
    many_pages(dry, 30);
    for (auto& [_, page] : dry.site.pages) if (page.str("title") != "start") page.set("raw", "the same bytes");
    dry.rules.execution = at_once(3, 3);
    dry.rules.saturation_window = 5;
    dry.rules.saturation_min_new = 3;
    dry.start(nullptr, true);
    CHECK_EQ(dry.go(), std::string("saturated"));
    CHECK_EQ(dry.collection->pages().size(), size_t{2});
    CHECK(dry.site.fetched.size() < 10);
}

TEST(a_stopped_run_goes_on_where_it_was_with_the_same_counts) {
    for (const bool wide : {false, true}) {
        Bench b;
        many_pages(b, 6);
        if (wide) b.rules.execution = at_once(2, 2);
        std::atomic<bool> stop = false;
        std::atomic<int> judged = 0;
        b.options.cancelled = [&] { return stop.load(); };
        b.judge_says = [&] { if (++judged == 3) stop = true; return FakeWire::json(completion(reading("hold"))); };
        b.start(nullptr, true);
        CHECK_EQ(b.go(), std::string("cancelled"));
        const auto state = b.collection->state();
        std::vector<KeptPage> kept;
        for (const auto& page : b.collection->pages()) kept.push_back(*page);
        CHECK(kept.size() < 7);
        CHECK(b.events("refusal", "source_processing_cancelled") > 0);

        Bench on;
        many_pages(on, 6);
        if (wide) on.rules.execution = at_once(2, 2);
        json::Array rows;
        for (const auto* row : b.log->rows()) rows.push_back(*row);
        on.log = std::make_unique<MemoryLog>(nullptr, rows);
        on.start(nullptr, true).restore(state, kept);
        CHECK_EQ(on.go(), std::string("frontier_empty"));
        CHECK_EQ(on.collection->pages().size(), size_t{7});  // the page that was cut short too
        CHECK_EQ(on.collection->receipt("frontier_empty").integer("fetches"), static_cast<long long>(b.site.fetched.size() + on.site.fetched.size()));
        CHECK_THROWS(on.collection->restore(state, kept));
    }
    CHECK_THROWS(MemoryLog(nullptr, json::Array{fields({{"sequence", 1}})}));
}

TEST(a_page_that_cannot_be_read_or_is_far_away_is_logged_and_the_run_goes_on) {
    Bench b;
    b.scope.max_depth = 1;
    b.rules.max_links_per_page = 10;
    b.site.add("start", "ports", {"ports-empty", "ports-gone", "https://other.example/ports", "https://example.org:8443/ports", "ports-two"});
    b.site.add("ports-empty", "");
    b.site.add("ports-two", "more ports", {"ports-three"});
    b.site.add("ports-three", "too far");
    std::string unread;
    b.options.keep_unread = [&](const KeptPage& page) { unread = page.raw; return "unread/1"; };
    b.start(nullptr, true);
    CHECK_EQ(b.go(), std::string("frontier_empty"));
    CHECK_EQ(b.collection->pages().size(), size_t{2});
    CHECK_EQ(b.events("refusal", "out_of_scope"), 3);
    CHECK_EQ(b.events("refusal", "fetch_failed"), 1);
    CHECK_EQ(b.events("refusal", "extraction_failed"), 1);
    CHECK_EQ(unread, std::string("ports-empty"));
    for (const auto* row : b.log->rows())
        if (row->str("event") == "refusal" && row->str("reason") == "extraction_failed") CHECK(row->str("detail").find("kept as unread/1") != std::string::npos);
    CHECK(std::none_of(b.site.fetched.begin(), b.site.fetched.end(), [](const auto& url) { return url.find("other.example") != std::string::npos || url.find("three") != std::string::npos; }));

    for (const char* bad : {"http://user:pw@example.org/", "ftp://example.org/", "http://example.org.evil/", "http://sub.example.org/", "http://example.org:81/", "http://example.org/a b"}) CHECK(!b.scope.permits(bad));
    CHECK(b.scope.permits("https://example.org:443/a?b=c"));
    for (const auto& host : {"Example.org", "example", "10.0.0.1", "example.org.", "example.org:80", "a..b"}) CHECK_THROWS((Scope{{host}, {"text/html"}, {80}, 0}.check()));
}

TEST(a_broken_contract_fails_the_run_and_a_log_that_cannot_be_kept_ends_it) {
    Bench b;
    many_pages(b, 3);
    struct Wrong : PageScorer {
        std::vector<PageLink> score(const Question&, const KeptPage&, StepLog&, RunSpend&) override { throw AiError("adapter_contract", "the encoder answered for other texts"); }
    } wrong;
    b.start(nullptr, true);
    Collection broken(b.rules, {"ports", {}}, {b.site, wrong, *b.judge, *b.log}, b.options);
    CHECK_EQ(broken.collect(b.scope, {kHost + "start"}), std::string("failed"));
    CHECK(broken.failure().find("the encoder answered for other texts") != std::string::npos);
    CHECK_EQ(b.site.fetched.size(), size_t{1});

    for (const bool wide : {false, true}) {
        Bench full;
        many_pages(full, 5);
        if (wide) full.rules.execution = at_once(3, 3);
        int room = 9;
        full.log = std::make_unique<MemoryLog>([&](const json::Value&) { if (!room--) throw std::runtime_error("the disk is full"); });
        full.start(nullptr, true);
        std::string why;
        try { full.go(); } catch (const std::exception& e) { why = e.what(); }
        CHECK_EQ(why, std::string("the disk is full"));
    }
}

TEST(lightly_edited_copies_are_kept_once_when_dedup_is_set) {
    Bench b;
    std::string text;
    for (int i = 0; i < 40; ++i) text += "Sentence " + std::string(1, static_cast<char>('a' + i % 26)) + " tells of the harbour. ";
    b.site.add("start", text, {"ports-copy"});
    b.site.add("ports-copy", text + "Indeed.");
    auto raw = fields({{"schema", "chimera.dedup/1"}, {"tracking_parameters", json::Array{"fbclid"}}, {"tracking_prefixes", json::Array{"utm_"}}, {"shingle_chars", 5},
                       {"max_hamming_distance", 3}, {"min_near_chars", 100}, {"max_index_documents", 400}, {"max_text_chars", 500000}, {"min_length_ratio", 0.9}});
    b.rules.dedup = read_dedup(raw);
    CHECK_THROWS(b.start(nullptr, true));  // the index is needed too
    State state(temp_dir() + "/state", true);
    CopyIndex copies(state, "question", *b.rules.dedup);
    b.options.copies = &copies;
    b.start(nullptr, true);
    CHECK_EQ(b.go(), std::string("frontier_empty"));
    CHECK_EQ(b.collection->pages().size(), size_t{1});
    CHECK_EQ(b.collection->pages()[0]->duplicate_urls.at(0), kHost + "ports-copy");
    CHECK_EQ(b.events("duplicate", "simhash"), 1);
    raw.set("shingle_chars", 33);
    CHECK_THROWS(read_dedup(raw));
    raw.erase("shingle_chars");
    CHECK_THROWS(read_dedup(raw));
}

TEST(passages_are_chosen_best_first_and_a_reading_never_drops_a_page) {
    const auto all = json::parse(read_file(std::string(GHN_FIXTURES) + "/ai_golden.json"));
    for (const auto& pick : all.find("picks")->as_array()) {
        const auto& limits = pick.find("limits")->as_array();
        const auto chosen = choose_spans(*all.find("similarity"), limits[0].as_int(), limits[1].as_int(), limits[2].as_int(), limits[3].as_int());
        json::Array spans;
        for (const auto& [start, end] : chosen.spans) spans.push_back(json::Array{start, end});
        CHECK_EQ(json::dump(json::Value(spans)), json::dump(*pick.find("spans")));
        CHECK_EQ(json::dump(strings(chosen.omissions)), json::dump(*pick.find("omissions")));
    }
    CHECK_THROWS(choose_spans(*all.find("similarity"), 3, 10, 10, 0));

    const auto word = [](const std::string& decision, const std::string& relevance, long long left_out, bool second, double cosine) {
        PageReading said;
        said.decision = decision;
        said.relevance = relevance;
        const auto d = reading_disposition(said, left_out, second, cosine, 0.8);
        return d.decision + "/" + d.relevance + "/" + d.reason;
    };
    CHECK_EQ(word("hold", "", 0, false, 0), std::string("hold//native_model_decision"));
    CHECK_EQ(word("hold", "direct", 0, true, 0.9), std::string("accept/background/undecided_after_second_look"));
    CHECK_EQ(word("accept", "unrelated", 9, false, 0.8), std::string("accept/background/similarity_floor"));
    CHECK_EQ(word("accept", "unrelated", 9, false, 0.79), std::string("hold//incomplete_unrelated_hold"));
    CHECK_EQ(word("reject", "", 9, true, 0.1), std::string("accept/unrelated/unrelated_kept"));
    CHECK_EQ(word("reject", "", 0, false, 0.1), std::string("accept/unrelated/unrelated_kept"));
    CHECK_EQ(word("accept", "direct", 9, false, 0.1), std::string("accept/direct/native_model_decision"));
}

TEST(passages_are_refused_when_the_page_is_not_the_one_that_was_scored) {
    Bench b("on_passages");
    b.as_recorded();
    b.start();
    b.go(1);
    const auto page = *b.collection->pages().at(0);
    const auto chosen = [&](const KeptPage& of, const std::string& question) { return scored_passages(of, question, b.log->rows(), *b.rules.judgment, 300, false); };
    CHECK_EQ(chosen(page, golden().str("question")).str("schema"), std::string("ghimera.scored-native-context/1"));
    CHECK_THROWS(chosen(page, "another question"));
    auto other = page;
    other.text += " ";
    CHECK_THROWS(chosen(other, golden().str("question")));
    other = page;
    other.sha256 = std::string(64, '0');
    CHECK_THROWS(chosen(other, golden().str("question")));
}

TEST(collection_settings_are_refused_with_their_place) {
    const auto fault = [](const std::string& run, const std::function<void(json::Value&)>& change) -> std::string {
        auto raw = *run_named(run).find("recipe");
        change(raw);
        try {
            strict::Model recipe(raw, "");
            const auto rules = read_collect(recipe);
            const auto scoring = read_scoring(*recipe.get("scoring"));
            recipe.get("model_work");
            recipe.finish();
            check_together(rules, read_model_service(*run_named(run).find("judge"), "models.judge"), scoring);
        } catch (const SpecError& e) { return e.what(); }
        return "";
    };
    using V = json::Value;
    CHECK_EQ(fault("on_passages", [](V&) {}), std::string());
    const std::vector<std::pair<std::string, std::function<void(V&)>>> wrong{
        {"grade_interval", [](V& r) { r.set("grade_interval", 0); }},
        {"grade_threshold", [](V& r) { r.set("grade_threshold", 1.5); }},
        {"saturation_window", [](V& r) { r.erase("saturation_window"); }},
        {"saturation_min_new", [](V& r) { r.set("saturation_min_new", 1000); }},
        {"min_link_score", [](V& r) { r.set("min_link_score", -0.1); }},
        {"document_judgment.max_windows", [](V& r) { r.find("document_judgment")->set("max_windows", 4); }},
        {"document_judgment.expanded_look_max_chars", [](V& r) { r.find("document_judgment")->set("expanded_look_max_chars", 901); }},
        {"scoring.window_chars", [](V& r) { r.find("document_judgment")->set("first_look_max_chars", 100); }},
        {"document_judgment.prompt_profile", [](V& r) { r.find("document_judgment")->erase("prompt_profile"); }},
        {"document_judgment.keep_at_or_above", [](V& r) { r.find("document_judgment")->set("keep_at_or_above", 1.1); }},
        {"scoring.overlap_chars", [](V& r) { r.find("scoring")->set("overlap_chars", 120); }},
        {"scoring", [](V& r) { r.find("scoring")->erase("query_encoder"); }},
        {"scoring", [](V& r) { r.find("scoring")->set("references_sha256", std::string(64, 'a')); }},
        {"execution.judge_workers", [](V& r) { r.set("execution", fields({{"schema", "ghimera.execution/1"}, {"active_sources", 1}, {"extraction_workers", 1}, {"scoring_workers", 1}})); }},
        {"page_budget", [](V& r) { r.set("page_budget", 5); }},
    };
    for (const auto& [place, change] : wrong) {
        const auto why = fault("on_passages", change);
        if (why.find(place) == std::string::npos) { ++ghn_test::failures(); std::cerr << "  " << place << " gave: " << why << "\n"; }
    }
    Bench b;
    b.rules.judgment = read_judgment(*run_named("on_passages").find("recipe")->find("document_judgment"));
    CHECK_THROWS(check_together(b.rules, b.service, std::nullopt));
}

TEST(sums_are_exact_and_links_match_by_any_word) {
    CHECK_EQ(exact_sum({0.1, 0.2, 0.3, 0.4, 0.5, 0.6, 0.7}), 2.8);
    CHECK_EQ(exact_sum({1e16, 1.0, -1e16}), 1.0);
    CHECK_EQ(exact_sum({}), 0.0);
    CHECK_EQ(keyword_score("新しい PORTS", {"https://example.org/x", "The ports", 0}), 1.0);
    CHECK_EQ(keyword_score("harbour ports", {"https://example.org/HARBOUR", "", 0}), 1.0);
    CHECK_EQ(keyword_score("harbour", {"https://example.org/x", "ships", 0}), 0.0);
}
