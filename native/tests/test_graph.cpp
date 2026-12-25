// The research graph and the AI jobs on it, held to what the Python core wrote for the same pages and replies
// (fixtures/graph_jobs.json, made by tools/graph_fixtures.py), and to its own refusals.
#include <filesystem>
#include <functional>
#include <memory>
#include <sstream>

#include "graph_command.hpp"
#include "ai_client.hpp"
#include "fake_service.hpp"
#include "graph_jobs.hpp"
#include "spec.hpp"
#include "testing.hpp"
#include "util.hpp"

using namespace ghn;
using namespace ghn::graph;

std::string temp_dir();

namespace {

const Value& fixtures() {
    static const Value all = json::parse(read_file(std::string(GHN_FIXTURES) + "/graph_jobs.json"));
    return all;
}

// What the client would say of a call: the server's part and what was sent.
Value call_record(const Value& facts, const Value& service, const std::string& operation, const std::vector<ModelMessage>& messages) {
    size_t chars = 0;
    for (const auto& m : messages) chars += py_len(m.content);
    Value out = object({{"schema", "chimera.model-call/1"}, {"service", ai::read_model_service(service, "service").record}, {"task", operation}, {"input_chars", chars},
                        {"outcome", num(facts, "status") == 200 ? "success" : "refused"}});
    for (const auto& [key, value] : facts.members()) out.set(key, value);
    return out;
}

// The servers' part of a case, in the order the Python core asked.
struct Script {
    const Value& about;
    size_t next = 0;
};
class Actor : public AiModel {
public:
    Actor(Script& script, std::string role) : script_(script), role_(std::move(role)) {}
    ModelReply ask(const std::vector<ModelMessage>& messages, const Value&, const std::string& operation) override {
        const auto& calls = list(script_.about, "calls");
        if (script_.next >= calls.size()) throw AiError("model_unavailable", "asked once too often");
        const Value& call = calls[script_.next++];
        CHECK_EQ(str(call, "role"), role_);
        CHECK(sha256_hex(messages[0].content) == str(call, "system"));
        CHECK(sha256_hex(messages[1].content) == str(call, "user"));
        const Value facts = call_record(at(call, "evidence"), at(at(at(script_.about, "recipe"), "models"), role_), operation, messages);
        if (num(facts, "status") != 200) throw AiCallError("model_unavailable", "the server answered " + std::to_string(num(facts, "status")), facts);
        return {json::parse(str(call, "reply")), str(call, "reply"), facts};
    }
    std::string identity() const override { return role_; }

private:
    Script& script_;
    std::string role_;
};

GraphDocument page_of(const Value& page) {
    GraphDocument d{.url = str(page, "url"), .sha256 = str(page, "sha256"), .text = str(page, "text"), .title = str(page, "title"), .language = str(page, "language")};
    d.record = at(page, "record");
    return d;
}

struct Played {
    std::unique_ptr<Recipe> recipe;
    MemoryGraphSink sink;
    RunLog log;
    std::unique_ptr<ResearchGraph> graph;
    std::vector<GraphDocument> pages;
};

// Plays a case from its recipe, pages and replies, and compares every request, row, file and view.
std::unique_ptr<Played> play(const std::string& name) {
    const Value& about = at(fixtures(), name);
    auto p = std::make_unique<Played>();
    p->recipe = std::make_unique<Recipe>(at(about, "recipe"));
    p->log = RunLog(list(about, "prior"));
    for (const auto& page : list(about, "pages")) p->pages.push_back(page_of(page));
    Script script{about};
    const auto& semantics = p->recipe->semantics;
    Actor extractor(script, str(semantics, "model_role")), reviewer(script, str(at(semantics, "verification"), "model_role")), proposer(script, "analyst"), checker(script, "reviewer");
    SemanticStage stage(*p->recipe, extractor, has(semantics, "verification") ? &reviewer : nullptr);
    p->graph = std::make_unique<ResearchGraph>(p->recipe->graph, str(about, "run_id"), p->sink, identity_proof(*p->recipe, p->log));
    const auto& question = str(about, "question");
    p->graph->start(question);
    std::string refused;
    size_t taken_back = 0;
    try {
        for (const auto& step : strings(about, "steps")) {
            if (step == "identity") IdentityStage(*p->recipe, proposer, checker).run(question, *p->graph, p->log);
            else if (step == "retract") {
                Value decision = list(about, "decided")[taken_back++];
                const Value want = decision;
                for (const char* key : {"id", "schema", "basis"}) decision.erase(key);
                CHECK(p->graph->decide(decision) == want);
            } else {
                const auto& page = p->pages[std::stoul(step.substr(5))];
                stage.extract(question, page, p->graph->document(page, "extractor@1"), *p->graph, p->log);
            }
        }
    } catch (const AiError& e) {
        refused = e.code;
        if (!has(about, "refused")) std::cerr << "  refused: " << e.what() << "\n";
    }
    CHECK_EQ(refused, str(about, "refused"));
    CHECK_EQ(script.next, list(about, "calls").size());

    const auto rows = strings(about, "rows"), batches = strings(about, "batches");
    CHECK_EQ(p->log.rows().size(), rows.size());
    for (size_t i = 0; i < std::min(rows.size(), p->log.rows().size()); ++i) {
        Value row = p->log.rows()[i];
        row.erase("detail");
        CHECK_EQ(std::to_string(i) + " " + wire_digest(row), std::to_string(i) + " " + rows[i]);
    }
    const auto kept = p->sink.replay();
    CHECK_EQ(kept.size(), batches.size());
    for (size_t i = 0; i < std::min(kept.size(), batches.size()); ++i) CHECK_EQ(digest(kept[i]), batches[i]);
    check_semantic_rows(*p->recipe, p->log.rows());
    check_identity_rows(*p->recipe, p->log.rows(), p->graph.get());
    Array rows_said = p->log.rows();
    for (auto& row : rows_said)
        if (has(row, "detail")) row.set("detail", "as said");
    for (const auto& v : list(about, "views")) {
        Recipe other = *p->recipe;
        other.planning = record("GraphPlanning", at(v, "policy"));
        const Value view = planning_view(other, rows_said);
        CHECK_EQ(digest(view), str(v, "view"));
        CHECK_EQ(static_cast<long long>(references(view).size()), num(v, "references"));
        if (has(v, "instructions")) {
            // What the planner is told about the graph stands after all else it is told.
            const auto told = [&](Value more) {
                const auto text = ai::system_text({"plan", question, {}, std::move(more)}, false, "schema");
                return text.substr(0, text.find("\nOutput schema: "));
            };
            const auto without = told(Value::object()), all = told(object({{"graph_context", view}}));
            CHECK(starts_with(all, without));
            CHECK_EQ(sha256_hex(all.substr(without.size())), str(v, "instructions"));
            check_planning_view(other, view, p->pages);
        } else CHECK_THROWS(check_planning_view(other, view, p->pages));
    }
    return p;
}

}  // namespace

TEST(graph_jobs_match_the_python_core) {
    for (const auto& [name, about] : fixtures().members())
        if (name != "files" && name != "toml") {
            const int before = ghn_test::failures();
            try {
                play(name);
            } catch (const std::exception& e) {
                std::cerr << "  " << name << ": " << e.what() << "\n";
                ++ghn_test::failures();
            }
            if (ghn_test::failures() != before) std::cerr << "  ^ case " << name << "\n";
        }
}

namespace {

// The reason a call was refused with, or what it threw.
template <class F>
std::string why(F&& f) {
    try {
        f();
    } catch (const AiError& e) {
        return e.code;
    } catch (const SpecError& e) {
        return std::string("spec: ") + e.what();
    }
    return "nothing";
}
bool says(const std::string& text, const std::string& part) {
    if (text.find(part) != std::string::npos) return true;
    std::cerr << "  said: " << text << "\n";
    return false;
}

struct Files {
    const Value& want = at(fixtures(), "files");
    Value config = at(want, "graph");
    MemoryGraphSink memory;
    std::string page, scan, chart;
    std::vector<std::string> names;
    Value quote;
    GraphDocument source{.url = "https://example.org/source", .sha256 = sha256_hex(str(want, "text")), .text = str(want, "text"), .title = {}, .language = {}};

    // The graph of the fixture up to its decisions.
    std::unique_ptr<ResearchGraph> write(GraphSink& sink) {
        auto graph = std::make_unique<ResearchGraph>(config, "files-1", sink);
        graph->start("ports");
        const auto searches = graph->plan(at(want, "plan"), "plan@1");
        const Value& second = list(at(want, "plan"), "queries")[1];
        graph->discovered("https://example.org/source", searches.at(digest(second)));
        page = graph->document(source, "native@1");
        quote = text_evidence(page, source.sha256, source.text, 0, py_len(source.text));
        Array nodes, edges;
        for (const char* label : {"海事局", "Maritime Bureau", "M. Bureau"}) {
            nodes.push_back(graph->node("entity", page + ":" + std::to_string(nodes.size()), label, "source-mention@1"));
            edges.push_back(graph->edge("mentions", page, str(nodes.back(), "id"), "native@1", {.evidence = Array{quote}, .confidence = 0.9}));
            names.push_back(str(nodes.back(), "id"));
        }
        graph->append(nodes, edges);
        const Value& paper = at(want, "scan");
        scan = graph->document({.url = "https://example.org/scan.pdf", .sha256 = str(paper, "sha256"), .text = str(paper, "text"), .title = {}, .language = {}, .pdf_reading = at(paper, "reading")}, "transcription@1");
        const Value office = graph->node("entity", scan + ":5:8", "乙部門", "source-mention@1");
        graph->append({office}, {graph->edge("mentions", scan, str(office, "id"), "transcription@1",
                                             {.evidence = Array{text_evidence(scan, str(paper, "sha256"), str(paper, "text"), 5, 8, at(paper, "reading"))}, .confidence = 0.95})});
        const Value& picture = at(want, "picture");
        chart = graph->document({.url = str(picture, "url"), .sha256 = str(picture, "sha256"), .text = str(picture, "text"), .title = {}, .language = {}, .pdf_reading = {}, .images = list(picture, "images")}, "native@1");
        graph->show_pictures(chart);
        return graph;
    }
    Value decision(const std::string& operation, const Array& members, const Array& retracts = {}, const Value& from = {}, const Value& to = {}) const {
        return object({{"operation", operation}, {"members", members}, {"retracts", retracts}, {"evidence", Array{quote}}, {"authority", "owner"}, {"revision", "review@1"},
                       {"reason", "The page names them together."}, {"valid_from", from}, {"valid_to", to}});
    }
};

}  // namespace

TEST(a_graph_is_saved_byte_for_byte_as_the_python_core_saves_it) {
    Files f;
    const auto graph = f.write(f.memory);
    const Value merge = graph->decide(f.decision("merge", {f.names[1], f.names[0]}, {}, "2020-01-01", "2025-12-31"));
    const Value split = graph->decide(f.decision("split", {f.names[0], f.names[1]}, {at(merge, "id")}));
    const Value again = graph->decide(f.decision("merge", {f.names[0], f.names[1], f.names[2]}, {at(split, "id")}, "2020-01-01"));
    CHECK(Array({merge, split, again}) == list(f.want, "decisions"));
    for (const auto& v : list(f.want, "views"))
        CHECK_EQ(digest(resolve_identities(graph->nodes(), graph->decisions(), v.as_array()[0])), v.as_array()[1].as_string());
    CHECK_EQ(digest(graph->snapshot()), str(f.want, "snapshot"));
    const auto kept = f.memory.replay();
    const auto want = strings(f.want, "batches");
    CHECK_EQ(kept.size(), want.size());
    for (size_t i = 0; i < std::min(kept.size(), want.size()); ++i) CHECK_EQ(canonical(kept[i]), want[i]);

    // And what the Python core saved is read back as the same graph.
    MemoryGraphSink python;
    for (const auto& batch : want) python.append(record("Batch", json::parse(batch)));
    ResearchGraph read(f.config, "files-1", python);
    const Value snapshot = graph->snapshot();
    read.start("ports", &snapshot);
    CHECK(read.snapshot() == snapshot);
    ResearchGraph other(f.config, "files-1", python);
    CHECK_EQ(why([&] { other.start("another question", &snapshot); }), "graph_contract");
    // The same observation twice is no news.
    const auto files = f.memory.replay().size();
    graph->show_pictures(f.chart);
    graph->document(f.source, "native@1");
    CHECK_EQ(f.memory.replay().size(), files);
}

TEST(graph_files_are_written_once_and_checked_when_read) {
    Files f;
    const std::string dir = temp_dir();
    f.config.set("sink_path", dir + "//graphs/");
    DirectoryGraphSink sink(f.config, "files-1");
    const Value before = f.write(sink)->snapshot();
    const std::string folder = dir + "/graphs/files-1/";
    CHECK(path_exists(folder + "000000000000.json"));
    CHECK((std::filesystem::status(folder).permissions() & std::filesystem::perms::others_all) == std::filesystem::perms::none);
    const auto reread = [&] {
        DirectoryGraphSink again(f.config, "files-1");
        ResearchGraph graph(f.config, "files-1", again);
        graph.start("ports");
        return graph.snapshot() == before;
    };
    CHECK(reread());
    write_file_atomic(folder + ".pending-left", "half a file");
    CHECK(reread());

    const std::string third = folder + "000000000003.json", data = read_file(third);
    write_file_atomic(third, replace_all(data, "plan@1", "plan@2"));
    CHECK_EQ(why(reread), "graph_contract");
    write_file_atomic(third, "{");
    CHECK_EQ(why(reread), "graph_sink_failed");
    std::filesystem::remove(third);
    CHECK_EQ(why(reread), "graph_sink_failed");
    std::filesystem::create_symlink(folder + "000000000002.json", third);
    CHECK_EQ(why(reread), "graph_sink_failed");
    std::filesystem::remove(third);
    write_file_atomic(third, data);
    CHECK(reread());
    // A batch that is there already is not written over.
    Value other = json::parse(data);
    other.set("previous_digest", std::string(64, 'a'));
    CHECK_EQ(why([&] { sink.append(record("Batch", other)); }), "graph_sink_failed");
    CHECK_EQ(read_file(third), data);
    Value elsewhere = f.config;
    elsewhere.set("profile_version", "2");
    DirectoryGraphSink foreign(elsewhere, "files-1");
    ResearchGraph graph(elsewhere, "files-1", foreign);
    CHECK_EQ(why([&] { graph.start("ports"); }), "graph_contract");
    std::filesystem::rename(dir + "/graphs", dir + "/moved");
    std::filesystem::create_directory_symlink(dir + "/moved", dir + "/graphs");
    CHECK_EQ(why(reread), "graph_sink_failed");
    CHECK(says(why([&] { DirectoryGraphSink(f.config, "../elsewhere"); }), "run_id: is a run name"));
}

TEST(a_graph_refuses_what_its_recipe_and_pages_do_not_support) {
    Files f;
    const auto graph = f.write(f.memory);
    const Value before = graph->snapshot();
    const auto refused = [&](const Array& nodes, const Array& edges) {
        const std::string code = why([&] { graph->append(nodes, edges); });
        CHECK(graph->snapshot() == before);
        return code == "graph_contract";
    };
    const auto claim = [&](const Value& evidence, const Value& confidence, const std::string& from) {
        return graph->edge("mentions", from, f.names[0], "x", {.evidence = Array{evidence}, .confidence = confidence});
    };
    CHECK(refused({}, {claim(with(f.quote, "quote", "invented"), 0.9, f.page)}));
    CHECK(refused({}, {claim(f.quote, 0.5, f.page)}));                                   // below semantic_min_confidence
    CHECK(refused({}, {claim(f.quote, {}, f.page)}));                                    // no confidence
    CHECK(refused({}, {graph->edge("mentions", f.page, f.names[0], "x", {.confidence = 0.9})}));  // no evidence
    CHECK(refused({}, {claim(f.quote, 0.9, f.names[1])}));                               // a name mentions nothing
    CHECK(refused({}, {graph->edge("discovered", f.names[0], f.page, "x")}));
    CHECK(refused({}, {with(graph->edge("retrieved", f.page, f.page, "x"), "id", "edge:" + std::string(64, '1'))}));
    CHECK(refused({with(graph->node("entity", "x", "X", "1"), "kind", "person")}, {}));
    CHECK(refused({with(*graph->find(f.names[0]), "label", "changed")}, {}));
    CHECK_EQ(why([&] { graph->node("person", "x", "X", "1"); }), "graph_contract");
    // A scanned page's words are evidence of the reading, never of the paper's own text, and carry their page.
    const Value& paper = at(f.want, "scan");
    const Value read = text_evidence(f.scan, str(paper, "sha256"), str(paper, "text"), 2, 6, at(paper, "reading"));
    CHECK_EQ(json::dump(at(read, "page_indices")), "[0,1]");
    CHECK_EQ(str(read, "basis"), "reviewed_pdf_transcription");
    CHECK(refused({}, {claim(text_evidence(f.scan, str(paper, "sha256"), str(paper, "text"), 2, 6), 0.9, f.scan)}));
    CHECK(refused({}, {claim(with(read, "page_indices", Array{0}), 0.9, f.scan)}));
    CHECK_THROWS(text_evidence(f.scan, str(paper, "sha256"), "甲部門  乙部門", 0, 3, at(paper, "reading")));
    // A picture's words are tied to their place in the picture.
    for (const auto& edge : graph->edges()) {
        if (str(edge, "rule") != "visual_evidence") continue;
        Value moved = list(edge, "evidence")[0];
        CHECK(evidence_matches(moved, *graph->find(f.chart)));
        moved.find("visual_anchor")->set("regions", Array{object({{"left", 0.0}, {"top", 0.0}, {"right", 1.0}, {"bottom", 1.0}})});
        CHECK(refused({}, {graph->edge("visual_evidence", f.chart, str(edge, "target"), "x", {.evidence = Array{moved}})}));
    }
    f.config.set("max_nodes", 3);
    MemoryGraphSink small;
    CHECK_EQ(why([&] { f.write(small); }), "graph_contract");
    f.config.set("max_nodes", 100), f.config.set("max_batch_bytes", 900);
    MemoryGraphSink light;
    CHECK_EQ(why([&] { f.write(light); }), "graph_contract");
}

TEST(a_decision_about_names_needs_its_evidence_and_never_contradicts_another) {
    Files f;
    const auto graph = f.write(f.memory);
    const auto &a = f.names[0], &b = f.names[1], &c = f.names[2];
    const auto refuses = [&](Value decision) {
        const Value before = graph->snapshot();
        const std::string code = why([&] { graph->decide(decision); });
        CHECK(graph->snapshot() == before);
        return code == "graph_contract";
    };
    const auto together = [&](const Value& on) {
        size_t most = 0;
        const Value view = resolve_identities(graph->nodes(), graph->decisions(), on);
        for (const auto& i : list(view, "identities")) most = std::max(most, list(i, "members").size());
        return most;
    };
    CHECK_EQ(together({}), 1u);
    CHECK(refuses(with(f.decision("merge", {a, b}), "evidence", Array{with(f.quote, "quote", "海事局 is once named Maritime Bureau")})));
    CHECK(refuses(f.decision("merge", {a, b}, {"resolution:" + std::string(64, 'f')})));
    CHECK(refuses(f.decision("merge", {a, graph->question_id()})));
    const Value unseen = graph->node("entity", "unseen", "海事局", "1");
    graph->append({unseen});
    CHECK(refuses(f.decision("merge", {a, at(unseen, "id")})));
    const auto unfit = [&](Value decision) { return why([&] { graph->decide(decision); }).rfind("spec: ", 0) == 0; };
    CHECK(unfit(f.decision("merge", {a})));
    CHECK(unfit(f.decision("merge", {a, b}, {}, "2021-02-30")));
    CHECK(unfit(f.decision("merge", {a, b}, {}, "2022-01-01", "2021-01-01")));

    graph->decide(f.decision("split", {a, c}, {}, "2020-01-01", "2021-01-01"));
    graph->decide(f.decision("merge", {a, b}, {}, "2020-01-01"));
    CHECK(refuses(f.decision("merge", {b, c})));  // would join a and c while they are apart
    const Value late = graph->decide(f.decision("merge", {b, c}, {}, "2021-01-02"));
    CHECK_EQ(together("2020-06-01"), 2u);
    CHECK_EQ(together("2021-01-01"), 2u);
    CHECK_EQ(together("2022-01-01"), 3u);
    CHECK_EQ(together({}), 1u);
    CHECK_EQ(num(resolve_identities(graph->nodes(), graph->decisions()), "omitted_temporal_decisions"), 3);
    CHECK(unfit(f.decision("retract", {}, {at(late, "id")}, "2021-01-02")));  // taking back holds for every date
    graph->decide(f.decision("retract", {}, {at(late, "id")}));
    CHECK_EQ(together("2022-01-01"), 2u);
    CHECK(refuses(with(f.decision("retract", {}, {at(late, "id")}), "reason", "Once more.")));
    CHECK_EQ(graph->decisions().size(), 4u);
    f.config.erase("identity_resolution");
    MemoryGraphSink plain;
    Files g;
    g.config = f.config;
    const auto closed = g.write(plain);
    CHECK_EQ(why([&] { closed->decide(g.decision("merge", {g.names[0], g.names[1]})); }), "graph_contract");
}

TEST(an_ai_decision_about_names_needs_the_log_of_its_calls) {
    const auto p = play("identity_merge");
    CHECK_EQ(p->graph->decisions().size(), 11u);
    const auto reread = [&](ResearchGraph::Proof proof) {
        ResearchGraph graph(p->recipe->graph, "identity-1", p->sink, std::move(proof));
        graph.read();
        return graph.snapshot() == p->graph->snapshot();
    };
    CHECK(reread(identity_proof(*p->recipe, p->log)));
    CHECK_EQ(why([&] { reread({}); }), "graph_contract");
    const RunLog empty;
    CHECK_EQ(why([&] { reread(identity_proof(*p->recipe, empty)); }), "graph_contract");
    // Rows that no longer say what the calls returned prove nothing.
    Array rows = p->log.rows();
    for (auto& row : rows)
        if (const Value& review = at(row, "identity_review"); !review.is_null()) {
            Value other = review;
            other.find("assessments")->as_array()[0].set("reason", "changed afterwards");
            row.set("identity_review", other);
        }
    const RunLog changed(rows);
    CHECK_EQ(why([&] { reread(identity_proof(*p->recipe, changed)); }), "graph_contract");
    CHECK(says(why([&] { check_identity_rows(*p->recipe, changed.rows()); }), "exact original acknowledged output"));
    // Nor does a log in which the same question was asked twice.
    rows = p->log.rows();
    const auto asks = [](const char* phase) { return [=](const Value& row) { return str(at(row, "model_intent"), "phase") == phase; }; };
    const auto other = std::find_if(rows.begin(), rows.end(), asks("semantic_extract")), review = std::find_if(rows.begin(), rows.end(), asks("identity_review"));
    CHECK(other < review && review != rows.end());
    *other = with(*review, "sequence", at(*other, "sequence"));
    CHECK(says(why([&] { check_identity_rows(*p->recipe, rows); }), "exactly one original matching invocation"));
}

namespace {

struct Silent : AiModel {
    int asked = 0;
    ModelReply ask(const std::vector<ModelMessage>&, const Value&, const std::string&) override {
        ++asked;
        throw AiError("model_unavailable", "nobody there");
    }
    std::string identity() const override { return "silent"; }
};

}  // namespace

TEST(an_identity_call_is_never_made_twice) {
    const auto done = play("identity_ambiguous");
    const Array& all = done->log.rows();
    const auto resume = [&](size_t rows, Silent& model) {
        MemoryGraphSink sink;
        for (const auto& batch : done->sink.replay())
            if (list(batch, "identity_decisions").empty()) sink.append(batch);
        RunLog log(Array(all.begin(), all.begin() + static_cast<long>(rows)));
        ResearchGraph graph(done->recipe->graph, "identity-1", sink, identity_proof(*done->recipe, log));
        graph.start("map aliases");
        IdentityStage(*done->recipe, model, model).run("map aliases", graph, log);
        return log.rows().size();
    };
    const auto row_of = [&](const std::string& event, const std::string& phase) {
        for (size_t i = 0; i < all.size(); ++i)
            if (str(all[i], "event") == event && (phase.empty() || str(at(all[i], "model_intent"), "phase") == phase)) return i;
        return all.size();
    };
    Silent model;
    // Stopped after the reviewer's answer was logged: the answer is read from the log.
    const size_t before_review = row_of("identity_review", "");
    CHECK_EQ(resume(before_review, model), before_review + 3);  // the reading, the review and the outcome
    CHECK_EQ(model.asked, 0);
    // Stopped while the reviewer was asked: the outcome is unknown, so nobody is asked again.
    CHECK_EQ(why([&] { resume(row_of("model_intent", "identity_review") + 1, model); }), "adapter_contract");
    CHECK_EQ(model.asked, 0);
}

TEST(logs_and_planning_views_that_were_changed_are_refused) {
    const auto p = play("review_v4");
    const auto refused = [&](const std::function<void(Array&)>& change) {
        Array rows = p->log.rows();
        change(rows);
        return why([&] { check_semantic_rows(*p->recipe, RunLog(rows).rows()); });
    };
    CHECK_EQ(refused([](Array&) {}), "nothing");
    CHECK(says(refused([](Array& rows) { rows.erase(rows.begin()); }), "contiguous"));
    CHECK(says(refused([](Array& rows) {
        rows.erase(rows.begin());
        for (size_t i = 0; i < rows.size(); ++i) rows[i].set("sequence", i);
    }), "exact earlier review observation"));
    CHECK(says(refused([](Array& rows) { rows.back().find("semantic_window")->set("policy_digest", std::string(64, '0')); }), "effective extraction policy"));

    Value view = planning_view(*p->recipe, p->log.rows());
    CHECK(!list(view, "gaps").empty());
    const auto unfit = [&](const std::function<void(Value&)>& change) {
        Value other = view;
        change(other);
        return why([&] { check_planning_view(*p->recipe, other, p->pages); }) == "research_contract";
    };
    CHECK(!unfit([](Value&) {}));
    CHECK(unfit([](Value& v) { v.find("entities")->as_array()[0].find("node")->set("label", "invented"); }));
    CHECK(unfit([](Value& v) { v.set("policy_digest", std::string(64, '0')); }));
    CHECK(unfit([](Value& v) { v.find("gaps")->as_array()[0].find("coverage_findings")->as_array()[0].set("surface", "nowhere"); }));
    CHECK(unfit([](Value& v) { v.find("relations")->as_array()[0].set("target", "entity:" + std::string(64, '0')); }));
    CHECK_EQ(why([&] { check_planning_view(*p->recipe, view, {}); }), "research_contract");
    Array rows = p->log.rows();
    RunLog log(rows);
    log.add("plan", object({{"reason", "planned"}, {"planning_graph", view}}));
    check_planning_rows(*p->recipe, log.rows());
    CHECK_THROWS(check_planning_rows(*p->recipe, RunLog({with(log.rows().back(), "sequence", 0)}).rows()));
}

TEST(a_recipe_that_does_not_fit_together_is_refused_by_name) {
    const auto refused = [](const char* name, const std::function<void(Value&)>& change) {
        Value raw = at(at(fixtures(), name), "recipe");
        change(raw);
        return why([&] { Recipe r(raw); });
    };
    const auto semantics = [](const char* key, Value value) { return [=](Value& raw) { raw.find("semantics")->set(key, value); }; };
    CHECK_EQ(refused("review_v4", [](Value&) {}), "nothing");
    CHECK(says(refused("review_v4", semantics("windw_chars", 5)), "semantics.windw_chars: is not a field here"));
    CHECK(says(refused("review_v4", semantics("window_chars", 0)), "semantics.window_chars: is at least 1"));
    CHECK(says(refused("review_v4", semantics("max_calls_per_run", 5)), "semantics.max_calls_per_run: was removed"));
    CHECK(says(refused("review_v4", semantics("entity_roles", Array{"entity", "Person"})), "semantics.entity_roles[1]: is a name"));
    CHECK(says(refused("review_v4", semantics("entity_roles", Array{"entity", "person"})), "complete unique definitions"));
    CHECK(says(refused("review_v4", semantics("window_chars", 5000)), "native context"));
    CHECK(says(refused("review_v4", semantics("mention_rule", "retrieved")), "semantic mention rule"));
    CHECK(says(refused("extract_v5", semantics("verification", object({{"schema", "ghimera.semantic-verification/1"}, {"model_role", "reviewer"}}))), "omit verification"));
    CHECK(says(refused("review_quotes", [](Value& raw) { raw.find("models")->set("reviewer", at(at(raw, "models"), "analyst")); }), "json_schema"));
    CHECK(says(refused("review_v1", [](Value& raw) { raw.find("models")->set("reviewer", at(at(raw, "models"), "analyst")); }), "distinct declared model"));
    CHECK(says(refused("review_v4", [](Value& raw) { raw.erase("graph"); }), "configured extraction ontology"));
    CHECK(says(refused("identity_merge", [](Value& raw) { raw.erase("journal"); }), "identity automation requires"));
    CHECK(says(refused("identity_merge", [](Value& raw) { raw.find("identity_automation")->set("as_of", "2026-01-01"); }), "temporal policy"));
    CHECK(says(refused("identity_merge", [](Value& raw) { raw.find("identity_automation")->set("as_of", "2026-13-01"); }), "identity_automation.as_of: is a date"));
    CHECK(says(refused("closest", [](Value& raw) { raw.erase("scoring"); }), "native intent scoring"));
    // A TOML file's tables, dates and defaults read as the core reads them.
    const Value toml = toml_to_json(read_file(std::string(GHN_FIXTURES) + "/graph_recipe.toml"));
    const Recipe recipe(toml);
    CHECK_EQ(str(recipe.planning, "resolved_as_of"), "2026-10-08");
    CHECK_EQ(digest(recipe.graph), str(at(fixtures(), "toml"), "graph"));
    CHECK_EQ(digest(recipe.semantics), str(at(fixtures(), "toml"), "semantics"));
    CHECK_EQ(digest(recipe.planning), str(at(fixtures(), "toml"), "planning"));
    CHECK_EQ(digest(recipe.identity_automation), str(at(fixtures(), "toml"), "identity_automation"));
}

TEST(extraction_goes_to_the_passages_closest_to_the_question) {
    // The encoder stands in for one that puts texts about committees beside the question.
    struct Near : Encoder {
        std::vector<std::vector<float>> encode(const std::vector<std::string>& texts, bool query) override {
            std::vector<std::vector<float>> out;
            for (const auto& t : texts) out.push_back(query || t.find("甲委員會") != std::string::npos ? std::vector<float>{2, 0} : std::vector<float>{0, 3});
            return out;
        }
        size_t dimensions() const override { return 2; }
        std::string identity() const override { return "near"; }
    } encoder;
    const Value& about = at(fixtures(), "closest");
    const Recipe recipe(at(about, "recipe"));
    const GraphDocument page = page_of(list(about, "pages")[0]);
    RunLog log({list(about, "prior")[0]});  // what the page's parser said
    score_passages(log, encoder, {30, 10, 60}, page, "organization");
    // The same windows and scores as the core's own scorer gave.
    const Value* want = nullptr;
    for (const auto& row : list(about, "prior"))
        if (has(row, "similarity")) want = &at(row, "similarity");
    const Value& scored = at(log.rows().back(), "similarity");
    CHECK(list(scored, "windows") == list(*want, "windows"));
    CHECK(at(scored, "selected_chars") == at(*want, "selected_chars") && at(scored, "document_cosine") == at(*want, "document_cosine"));
    const Value plan = select_passages(recipe, page, "document:" + std::string(64, '0'), "organization", log.rows());
    CHECK_EQ(list(at(plan, "context"), "windows").size(), 1u);
    CHECK(str(list(at(plan, "context"), "windows")[0], "text").find("甲委員會隸屬乙委員會。") != std::string::npos);
    CHECK_THROWS(select_passages(recipe, page, "document:" + std::string(64, '0'), "another question", log.rows()));
    // Of more passages than may be scored, those with the question's words are.
    score_passages(log, encoder, {30, 10, 1}, page, "甲委員會隸屬乙委員會。");
    const Value& one = at(log.rows().back(), "similarity");
    CHECK_EQ(list(one, "windows").size(), 1u);
    CHECK_EQ(num(list(one, "windows")[0], "start"), 600);
    GraphDocument scan = page;
    scan.pdf_reading = at(at(at(fixtures(), "files"), "scan"), "reading");
    CHECK_THROWS(score_passages(log, encoder, {30, 10, 60}, scan, "organization"));
    CHECK_THROWS(score_passages(log, encoder, {30, 30, 60}, page, "organization"));
}

TEST(every_review_request_is_measured_before_the_first_is_sent) {
    const Value& about = at(fixtures(), "review_v4");
    const GraphDocument page = page_of(list(about, "pages")[0]);
    // The second name has the longer key, so its request is a little larger than the first.
    std::string reply = str(list(about, "calls")[0], "reply");
    for (size_t i = 0; (i = reply.find("\"m2\"", i)) != std::string::npos; i += 8) reply.replace(i, 4, "\"m_second_name\"");
    struct Once : AiModel {
        const Value& call;
        const std::string& reply;
        const Value& service;
        Once(const Value& c, const std::string& r, const Value& s) : call(c), reply(r), service(s) {}
        ModelReply ask(const std::vector<ModelMessage>& m, const Value&, const std::string& o) override { return {json::parse(reply), "", call_record(at(call, "evidence"), service, o, m)}; }
        std::string identity() const override { return "once"; }
    };
    const auto tried = [&](long long max_request_bytes) {
        Value raw = at(about, "recipe");
        raw.find("models")->find("reviewer")->set("max_request_bytes", max_request_bytes);
        const Recipe recipe(raw);
        MemoryGraphSink sink;
        ResearchGraph graph(recipe.graph, "fixture", sink);
        graph.start(str(about, "question"));
        Once extractor(list(about, "calls")[0], reply, recipe.service("analyst"));
        Silent reviewer;
        RunLog log;
        SemanticStage stage(recipe, extractor, &reviewer);
        const std::string code = why([&] { stage.extract(str(about, "question"), page, graph.document(page, "extractor@1"), graph, log); });
        CHECK_EQ(code, reviewer.asked ? "model_unavailable" : "bound_exceeded");
        return std::pair(reviewer.asked, log.rows());
    };
    long long small = 10000, enough = 30000;
    while (enough - small > 1) {
        const long long middle = (small + enough) / 2;
        (tried(middle).first ? enough : small) = middle;
    }
    const auto [asked, rows] = tried(small);
    CHECK_EQ(asked, 0);
    CHECK_EQ(rows.size(), 1u);
    CHECK(says(str(rows[0], "detail"), "exceeded: " + std::to_string(enough) + " over limit " + std::to_string(small)));

    // A model that writes its own call record, or another shape, is refused with the record of its call.
    const Recipe recipe(at(about, "recipe"));
    MemoryGraphSink sink;
    ResearchGraph graph(recipe.graph, "fixture", sink);
    graph.start(str(about, "question"));
    Silent reviewer;
    for (const auto& [extra, code, reason] : {std::tuple("model_call", "adapter_contract", "model_claimed_telemetry"), std::tuple("notes", "model_unavailable", "invalid_final_payload")}) {
        const Value forged = with(json::parse(reply), extra, object({{"task", "semantic_extract"}}));
        const auto& service = recipe.model("analyst");
        FakeWire wire;
        wire.answer = [&](const FakeWire::Call&) {
            return FakeWire::json(json::dump(object({{"id", "1"}, {"model", service.served_model}, {"usage", object({{"prompt_tokens", 1}, {"completion_tokens", 1}, {"total_tokens", 2}})},
                {"choices", Array{object({{"index", 0}, {"finish_reason", "stop"}, {"message", object({{"role", "assistant"}, {"content", json::dump(forged)}})}})}}})));
        };
        ai::ModelClient forger(service, wire);
        RunLog log;
        SemanticStage again(recipe, forger, &reviewer);
        CHECK_EQ(why([&] { again.extract(str(about, "question"), page, graph.document(page, "extractor@1"), graph, log); }), code);
        CHECK_EQ(str(at(at(log.rows()[0], "model_call"), "output_contract_failure"), "reason"), reason);
    }
    CHECK_EQ(reviewer.asked, 0);
}

TEST(a_person_checks_reads_and_decides_from_the_command_line) {
    Files f;
    const std::string dir = temp_dir();
    f.config.set("sink_path", dir + "/graphs");
    DirectoryGraphSink sink(f.config, "files-1");
    f.write(sink);
    const auto save = [&](const std::string& name, const Value& value) { write_file_atomic(dir + "/" + name, json::dump(value)); return dir + "/" + name; };
    const std::string recipe = save("recipe.json", object({{"graph", f.config}, {"research", object({{"graph_context", object({{"schema", "ghimera.graph-planning/3"}, {"entity_roles", Array{"entity"}},
        {"relation_rules", Value::array()}, {"selection", "newest_first"}, {"max_entities", 5}, {"max_relations", 5}, {"max_evidence_chars", 500}, {"max_context_chars", 5000}, {"max_gaps", 1},
        {"identity", object({{"schema", "ghimera.identity-planning/1"}, {"candidate_strategy", "exact_surface_and_role"}, {"alias_rules", Value::array()}, {"exclusive_relations", Value::array()},
                             {"unknown_time_policy", "skip"}, {"max_groups", 5}, {"max_members_per_group", 5}, {"max_disputes", 5}, {"max_pair_checks", 5}})}})}})}}));
    const auto say = [&](std::vector<std::string> arguments) {
        std::ostringstream out;
        graph_command(arguments, out);
        return out.str();
    };
    CHECK(says(say({"check", recipe, "files-1"}), "\"nodes\":16,\"edges\":13,\"identity_decisions\":0"));
    const Value shown = json::parse(say({"show", recipe, "files-1"}));
    CHECK_EQ(list(shown, "nodes").size(), 16u);
    CHECK_EQ(why([&] { say({"check", recipe, "no-such-run"}); }), "graph_sink_failed");
    Value decision = object({{"operation", "merge"}, {"members", Array{f.names[0], f.names[1]}}, {"authority", "owner"}, {"reason", "One page names both."}, {"valid_from", "2020-01-01"},
                             {"evidence", Array{object({{"page", f.page}, {"quote", "海事局 is also named Maritime Bureau"}})}}});
    const std::string made = say({"decide", recipe, "files-1", save("decision.json", decision)});
    CHECK(says(made, "\"id\":\"resolution:"));
    CHECK(says(say({"names", "--on", "2021-01-01", recipe, "files-1"}), "\"names\":["));
    CHECK(says(say({"names", "--on", "2021-01-01", recipe, "files-1"}), "\"status\":\"reviewed_resolution\""));
    CHECK(say({"names", recipe, "files-1"}).find("reviewed_resolution") == std::string::npos);
    CHECK(says(say({"questions", recipe, "files-1"}), "\"omitted_groups\":0"));
    const auto unfit = [&](const char* key, Value value) { return why([&] { say({"decide", recipe, "files-1", save("bad.json", with(decision, key, value))}); }); };
    CHECK(says(unfit("evidence", Array{object({{"page", f.page}, {"quote", "not there"}})}), "decision.evidence[0].quote: is not on that page"));
    CHECK(says(unfit("evidence", Array{object({{"page", f.names[0]}, {"quote", "海事局"}})}), "decision.evidence[0].page: is no page"));
    CHECK(says(unfit("opreation", "merge"), "decision.opreation: is not a field here"));
    CHECK_EQ(unfit("operation", "split"), "graph_contract");  // the same names, on the same days, both ways
    CHECK_THROWS(say({"decide", recipe, "files-1"}));
    CHECK_THROWS(say({"names", "--on", "yesterday", recipe, "files-1"}));
}
