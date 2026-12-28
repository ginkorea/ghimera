// ghimera-native research: whole jobs from their files to the sealed result, on made-up pages, searches and models.
#include <cstdlib>
#include <iostream>
#include <optional>
#include <sstream>

#include "model_log.hpp"
#include "record_json.hpp"
#include "record_shapes.hpp"
#include "research_check.hpp"
#include "research_fakes.hpp"
#include "result_archive.hpp"
#include "testing.hpp"

using namespace ghn;
using namespace ghn::research;
using ghn::ai::fields;
using ghn::json::Array;

namespace {

Value execution(const char* number, const char* operation) { return fields({{"schema", std::string("ghimera.command-execution/") + number}, {"operation", operation}}); }

}  // namespace

TEST(research_storage_options_are_checked_before_reservation_or_provider_use) {
    for (const char* key : {"GHIMERA_RESULT_STORAGE", "GHIMERA_JOURNAL_STORAGE"}) {
        Jobs d;
        const auto job = d.job();
        std::optional<std::string> prior;
        if (const auto* value = std::getenv(key)) prior.emplace(value);
        ::setenv(key, "invalid-setting", 1);
        const auto code = d.run(job);
        if (prior) ::setenv(key, prior->c_str(), 1);
        else ::unsetenv(key);
        CHECK(code != 0);
        CHECK(d.complaint.find(key) != std::string::npos);
        CHECK(d.complaint.find("invalid-setting") == std::string::npos);
        CHECK(!std::filesystem::exists(d.dir + "/out"));
        CHECK(d.wire.calls.empty() && d.asked.empty());
    }
}

TEST(a_research_job_runs_from_its_files_to_a_sealed_answer) {
    Jobs d;
    CHECK_EQ(d.run(d.job()), 0);
    CHECK_EQ(d.complaint, "");
    if (d.said.empty()) return;
    const auto receipt = d.receipt();
    CHECK_EQ(receipt.str("schema"), "chimera.research-archive/1");
    const auto held = d.sealed();
    CHECK(held.receipt == receipt);
    CHECK_EQ(held.result.str("status"), "answered");
    CHECK_EQ(held.result.find("rounds")->size(), size_t{2});
    check_result(held.result);
    CHECK_EQ(sha256_hex(read_file(d.dir + "/out/result.json")), receipt.str("result_sha256"));
    CHECK(!std::filesystem::exists(d.dir + "/out.work"));
    std::ostringstream out, err;
    CHECK_EQ(research_command({"--check", d.dir + "/out", "--with-records"}, out, err, {}), 0);
    CHECK_EQ(out.str(), "sound: answered (answered), 3 pages, " + std::to_string(held.result.find("harvest")->find("ledger")->size()) + " steps\n");
    auto text = read_file(d.dir + "/out/result.json");
    write_file_atomic(d.dir + "/changed.json", replace_all(text, "The ports open in spring.", "The ports open in autumn."));
    CHECK_EQ(research_command({"--check", d.dir + "/changed.json"}, out, err, {}), 1);
    CHECK(out.str().find("not sound: ") != std::string::npos);
    CHECK_EQ(research_command({"--check", d.dir + "/nothing"}, out, err, {}), 2);
    // An output is never written over, and nothing is asked before that is known.
    const auto calls = d.wire.calls.size();
    CHECK_EQ(d.run(d.job()), 2);
    CHECK_EQ(d.word(), "command_io_failed");
    CHECK_EQ(d.wire.calls.size(), calls);
}

TEST(a_research_job_that_pauses_after_a_round_goes_on_from_its_checkpoint) {
    Jobs d;
    auto paused = execution("1", "run");
    paused.set("suspend_after_rounds", 1);
    CHECK_EQ(d.run(d.job("ghimera.collector-command/2", paused)), 3);
    const auto receipt = d.receipt();
    CHECK_EQ(receipt.str("schema") + " " + std::to_string(receipt.integer("completed_rounds")), "ghimera.checkpoint-receipt/1 1");
    const auto pages = d.asked.size();

    auto resume = execution("1", "resume");
    resume.set("checkpoint_sha256", std::string(64, 'a'));
    CHECK_EQ(d.run(d.job("ghimera.collector-command/2", resume)), 2);
    CHECK(d.complaint.find(receipt.str("sha256")) != std::string::npos);  // it says what the place is called now
    resume.set("checkpoint_sha256", receipt.str("sha256"));
    CHECK_EQ(d.run(d.job("ghimera.collector-command/2", resume)), 0);
    CHECK_EQ(d.sealed().result.str("status"), "answered");
    CHECK_EQ(d.asked.size(), pages + 1);  // only the page the second round found
}

TEST(a_research_run_that_pauses_after_every_round_still_ends_when_nothing_new_turns_up) {
    Jobs d;
    d.pages.erase("https://example.org/lead");
    auto step = execution("1", "run");
    step.set("suspend_after_rounds", 1);
    int code = d.run(d.job("ghimera.collector-command/2", step)), legs = 1;
    for (; code == 3 && legs < 9; ++legs) {
        step = execution("1", "resume");
        step.set("suspend_after_rounds", 1);
        step.set("checkpoint_sha256", d.receipt().str("sha256"));
        code = d.run(d.job("ghimera.collector-command/2", step));
    }
    CHECK_EQ(code, 1);
    CHECK_EQ(legs, 4);  // one round that finds pages, two that find nothing, and the end
    CHECK_EQ(d.sealed().result.str("stop_reason"), "saturated");
}

TEST(a_research_run_whose_answers_are_always_refused_still_ends) {
    Jobs d;
    d.refuses_answers = true;
    CHECK_EQ(d.run(d.job("ghimera.collector-command/2", execution("1", "run"))), 1);
    CHECK_EQ(d.sealed().result.str("status"), "partial");
    CHECK_EQ(d.sealed().result.str("stop_reason"), "saturated");
}

TEST(a_research_job_that_was_stopped_goes_on_with_the_same_file) {
    Jobs d;
    int assessments = 0;
    bool stop = false;
    d.cancelled = [&] { return stop; };
    d.before = [&](const std::string& what) { if (what == "assessment" && ++assessments == 2) stop = true; };
    CHECK_EQ(d.run(d.job()), 130);
    CHECK_EQ(d.word(), "command_interrupted");
    stop = false;
    const auto asked = d.asked.size(), calls = d.wire.calls.size();
    d.more = {"--go-on"};
    CHECK_EQ(d.run(d.job()), 0);
    CHECK_EQ(d.asked.size(), asked);  // every page and that answer are in the log
    CHECK_EQ(d.wire.calls.size(), calls + 2);  // the answer and its review
    const auto held = d.sealed();
    CHECK_EQ(held.result.str("status"), "answered");
    const auto recipe = Recipe::read(d.recipe);
    check_against_records(recipe, "r1", json::parse(read_file(d.dir + "/question.json")), held.result);

    auto changed = held.result;  // a word of it other than the log has it
    auto harvest = *changed.find("harvest");
    auto rows = harvest.find("ledger")->as_array();
    rows[3].set("reason", "another");
    harvest.set("ledger", rows);
    changed.set("harvest", harvest);
    CHECK_THROWS(check_against_records(recipe, "r1", json::parse(read_file(d.dir + "/question.json")), changed));
}

TEST(a_model_call_nobody_knows_the_end_of_is_decided_by_a_person_through_job_files) {
    Jobs d;
    d.table_recovery();
    d.before = [&](const std::string& what) { if (what == "answer") throw std::logic_error("the power went"); };  // sent, and no reply was written down
    d.run(d.job());
    CHECK(!std::filesystem::exists(d.dir + "/out/receipt.json"));
    d.before = [](const std::string&) {};
    const auto recipe = Recipe::read(d.recipe);
    const auto saved = sha256_hex(read_file(d.dir + "/runs/r1/research-control.json"));

    auto recover = execution("2", "recover");
    recover.set("snapshot_sha256", saved);
    CHECK_EQ(d.run(d.job("ghimera.collector-command/4", recover)), 2);
    CHECK_EQ(d.word(), "command_refused:model_unavailable");

    auto observe = execution("4", "observe_model_unknown");
    observe.set("snapshot_sha256", saved);
    CHECK_EQ(d.run(d.job("ghimera.collector-command/5", observe)), 0);
    const auto observed = d.receipt();
    CHECK_EQ(observed.str("schema"), "ghimera.model-unknown-observation/1");

    auto decide = execution("4", "reconcile_model");
    decide.set("snapshot_sha256", saved);
    decide.set("model_decision", fields({{"schema", "ghimera.model-reconciliation/1"}, {"action", "abandon_and_authorize_new_attempt"}, {"operation_id", "op-1"}, {"caller", "the operator"},
                                         {"reason", "the power went"}, {"observed", observed}, {"observed_sha256", record::digest(observed)}}));
    const auto job = d.job("ghimera.collector-command/5", decide);
    CHECK_EQ(d.run(job), 0);
    const auto attempt = d.receipt();
    CHECK_EQ(attempt.str("schema"), "ghimera.model-attempt/1");
    CHECK_EQ(d.run(job), 2);  // once

    auto again = execution("4", "recover");
    again.set("snapshot_sha256", saved);
    auto other = attempt;
    other.set("judge_reservation", attempt.integer("judge_reservation") + 1);
    again.set("model_attempt", other);
    CHECK_EQ(d.run(d.job("ghimera.collector-command/5", again)), 2);
    again.set("model_attempt", attempt);
    CHECK_EQ(d.run(d.job("ghimera.collector-command/5", again)), 0);
    CHECK_EQ(d.complaint, "");
    CHECK_EQ(d.sealed().result.str("status"), "answered");
}

TEST(a_finished_run_is_added_to_a_store_and_only_that_step_is_tried_again) {
    Jobs d;
    const auto all = json::parse(read_file(std::string(GHN_FIXTURES) + "/research_golden.json"));
    auto config = *all.find("runs")->as_array().at(2).find("store")->find("config");
    config.set("directory", d.dir + "/store");
    config.erase("encoding_recovery");  // with it a person decides about the failed call first
    write_file_atomic(d.dir + "/store.json", json::dump(config));
    const auto with_store = [&](const Value& command, const char* action, const std::vector<json::Member>& more) {
        auto binding = fields({{"schema", "ghimera.command-corpus/1"}, {"config_path", d.dir + "/store.json"}, {"config_sha256", sha256_hex(read_file(d.dir + "/store.json"))}, {"mode", "open"}, {"append_result", true}});
        for (const auto& [key, value] : more) binding.set(key, value);
        return fields({{"schema", "ghimera.collector-command/7"}, {"action", action}, {"command", command}, {"corpus", binding}});
    };
    bool down = true;
    const auto usual = d.wire.answer;
    d.wire.answer = [&](const FakeWire::Call& call) { return down && call.policy.endpoint.find(":10/") != std::string::npos ? FakeWire::json("", 503) : usual(call); };
    CHECK_EQ(d.run(with_store(d.job(), "execute", {{"mode", "create"}})), 2);
    auto whole = d.receipt();
    CHECK_EQ(whole.str("handoff"), "failed");
    CHECK_EQ(d.word(), "command_handoff_failed");
    CHECK_EQ(whole.find("command")->str("status"), "answered");
    down = false;
    const auto asked = d.asked.size();
    const std::vector<json::Member> open{{"corpus_id", whole.str("corpus_id")}, {"generation", whole.integer("generation")}};
    CHECK_EQ(d.run(with_store(d.job(), "handoff", open)), 0);
    whole = d.receipt();
    CHECK_EQ(d.complaint, "");
    if (!whole.has("appended")) return;
    CHECK_EQ(whole.find("appended")->integer("added_documents"), 3);
    CHECK_EQ(d.asked.size(), asked);
    CHECK_EQ(d.run(with_store(d.job(), "handoff", open)), 2);  // the store has moved on
    CHECK(d.complaint.find("at generation") != std::string::npos);
}

TEST(a_job_whose_parts_do_not_fit_is_refused_before_anything_is_asked) {
    Jobs d;
    const auto refused = [&](Value job, const std::string& why) {
        CHECK_EQ(d.run(job), 2);
        CHECK_EQ(d.word(), "command_input_invalid");
        if (d.complaint.find(why) == std::string::npos) CHECK_EQ(d.complaint, why);
    };
    const auto changed = [](Value job, const char* key, const Value& value) { job.set(key, value); return job; };
    refused(d.job("ghimera.collector-command/4"), "does not go with ghimera.command-execution/1");
    refused(changed(d.job(), "output_directory", "out"), "output_directory: is an absolute path");
    refused(changed(d.job(), "human_assistance", fields({{"schema", "ghimera.terminal-assistance/1"}, {"max_response_bytes", 100}, {"max_response_attempts", 1}})), "human_assistance");
    refused(d.job("ghimera.collector-command/2", execution("1", "resume")), "execution.checkpoint_sha256");
    auto wrong = execution("5", "recover");
    wrong.set("snapshot_sha256", std::string(64, 'a'));
    refused(d.job("ghimera.collector-command/6", wrong), "execution.recovery_boundary: is \"query_return\"");
    d.table("research_recovery").set("schema", "ghimera.research-recovery/5");
    d.table("research_recovery").erase("query_control");
    wrong.set("recovery_boundary", "query_return");
    refused(d.job("ghimera.collector-command/6", wrong), "saves no query_return");
    CHECK_EQ(d.wire.calls.size() + d.asked.size(), size_t{0});
    CHECK(!std::filesystem::exists(d.dir + "/out"));
    std::ostringstream out, err;
    CHECK_EQ(research_command({"--job"}, out, err, {}, d.world()), 2);
    CHECK(err.str().starts_with("command_arguments_invalid\n"));
}

// For test_records_python.py: a paused run and a finished one, in the folder it names.
TEST(native_research_runs_are_left_for_the_python_core_to_read) {
    const char* to = std::getenv("GHN_RESEARCH_RUNS");
    if (!to) return;
    for (const std::string name : {"paused", "finished"}) {
        std::filesystem::create_directory(std::string(to) + "/" + name);
        Jobs d(std::string(to) + "/" + name);
        auto step = execution("1", "run");
        if (name == "paused") step.set("suspend_after_rounds", 1);
        CHECK_EQ(d.run(d.job("ghimera.collector-command/2", step)), name == "paused" ? 3 : 0);
    }
}

TEST(the_python_cores_example_jobs_are_read_and_its_recovery_forms_held_to) {
    const std::string examples = std::string(GHN_FIXTURES) + "/../../../examples/";
    for (const char* name : {"command", "resumable", "resume", "recover", "source-recover", "acquisition-recover", "processing-recover", "model-unknown-observe"})
        check_job(record::read("CommandOptions", toml_to_json(read_file(examples + "collector-" + name + ".toml"))));
    // Each form of [research_recovery] holds its own settings and no other.
    const auto refused = [](const char* number, std::initializer_list<json::Member> more) {
        ResearchDesk d;
        auto policy = fields({{"schema", std::string("ghimera.research-recovery/") + number}, {"max_snapshot_bytes", 10000000}, {"clock_policy", "include_downtime"}, {"tail_policy", "acknowledged_model_return"}});
        for (const auto& [key, value] : more) policy.set(key, value);
        d.table("research_recovery") = policy;
        try { Recipe::read(d.recipe); } catch (const SpecError&) { return true; }
        return false;
    };
    const auto acquisition = fields({{"schema", "ghimera.source-acquisition-recovery/1"}, {"execution", "serial"}, {"max_capsule_bytes", 1000000}});
    const auto decisions = fields({{"schema", "ghimera.model-reconciliation-policy/1"}, {"max_decisions_per_run", 2}, {"max_decision_bytes", 65536}});
    CHECK(!refused("1", {}));
    CHECK(refused("1", {{"query_control", "serial_acknowledged"}}));
    CHECK(refused("2", {}));
    CHECK(refused("3", {}));
    CHECK(!refused("3", {{"model_reconciliation", decisions}}));
    CHECK(refused("4", {}));
    CHECK(!refused("4", {{"query_control", "serial_acknowledged"}}));
    CHECK(refused("4", {{"query_control", "serial_acknowledged"}, {"source_acquisition", acquisition}}));
    CHECK(!refused("5", {{"source_acquisition", acquisition}}));
    CHECK(!refused("6", {{"query_control", "serial_acknowledged"}, {"source_acquisition", acquisition}}));
    CHECK(refused("6", {{"query_control", "serial_acknowledged"}, {"source_acquisition", acquisition}, {"model_reconciliation", decisions}}));
    CHECK(refused("7", {{"source_acquisition", acquisition}}));
}

TEST(a_run_with_a_graph_joins_two_names_of_one_thing_and_its_result_proves_it) {
    Jobs d;
    const auto all = json::parse(read_file(std::string(GHN_FIXTURES) + "/graph_jobs.json"));
    const auto& other = *all.find("identity_merge")->find("recipe");
    for (const char* key : {"graph", "semantics", "identity_automation"}) d.recipe.set(key, *other.find(key));
    d.table("graph").set("sink_path", d.dir + "/graph");
    d.table("semantics").set("window_chars", 300);
    std::filesystem::create_directory(d.dir + "/graph");
    std::filesystem::permissions(d.dir + "/graph", std::filesystem::perms::owner_all);
    d.page("start", "The harbour bureau, which others call Port Office, spoke about new ports.");
    const auto usual = d.wire.answer;
    int proposals = 0;
    d.wire.answer = [&](const FakeWire::Call& call) {
        if (call.request.body.find("\"messages\"") == std::string::npos) return usual(call);
        const auto body = json::parse(call.request.body);
        const auto said = json::parse(body.find("messages")->as_array().back().str("content"));
        const auto task = said.str("task");
        Value reply;
        if (task == "semantic_extract") {
            const auto& window = said.find("evidence")->find("windows")->as_array().at(0);
            Array names;
            for (const std::string name : {"harbour bureau", "Port Office"})
                if (window.find("citation")->str("quote").find(name) != std::string::npos)
                    names.push_back(fields({{"key", "m" + std::to_string(names.size())}, {"role", "entity"}, {"surface", name}, {"citation_id", window.str("citation_id")}, {"occurrence", 0}, {"confidence", 0.95}}));
            reply = fields({{"mentions", names}, {"relations", Array{}}});
        } else if (task == "identity_propose") {
            ++proposals;
            const auto& asked = *said.find("identity_request");
            Array found;
            for (const auto& pair : asked.find("pairs")->as_array()) {
                const Value* context = nullptr;
                for (const auto& mention : asked.find("mentions")->as_array()) if (mention.str("node_id") == pair.find("members")->as_array().at(0).as_string()) context = mention.find("context");
                found.push_back(fields({{"pair_id", pair.str("id")}, {"operation", "merge"}, {"evidence", Array{*context}}, {"reason", "The page says so."}, {"valid_from", {}}, {"valid_to", {}}}));
            }
            reply = fields({{"schema", "ghimera.identity-proposal/1"}, {"request_digest", said.str("proposal_digest")}, {"hypotheses", found}});
        } else if (task == "identity_review") {
            Array looked;
            for (const auto& one : said.find("identity_request")->find("proposal")->find("hypotheses")->as_array())
                looked.push_back(fields({{"pair_id", one.str("pair_id")}, {"identity", "supported"}, {"role_compatibility", "supported"}, {"temporal", "supported"}, {"evidence", *one.find("evidence")}, {"reason", "Read again."}}));
            reply = fields({{"schema", "ghimera.identity-review/1"}, {"proposal_digest", said.str("proposal_digest")}, {"assessments", looked}});
        } else return usual(call);
        return ResearchDesk::completed(body.str("model"), reply);
    };
    CHECK_EQ(d.run(d.job()), 0);
    CHECK_EQ(d.complaint, "");
    if (d.said.empty()) return;
    const auto result = d.sealed().result;
    CHECK(proposals > 0);
    const auto& graph = *result.find("harvest")->find("graph");
    CHECK(graph.find("identity_decisions")->size() > 0);
    size_t names = 0;
    for (const auto& node : graph.find("nodes")->as_array()) names += node.str("role") == "entity";
    CHECK(names >= 2);
    std::ostringstream out, err;
    CHECK_EQ(research_command({"--check", d.dir + "/out", "--with-records"}, out, err, {}), 0);
    CHECK_EQ(out.str().substr(0, 6), "sound:");
}

TEST(a_run_reads_only_the_configured_sites_when_told_to_and_ends_when_its_planner_fails) {
    Jobs d;
    d.table("research").set("source_policy", "configured_only");
    d.table("research").set("allowed_hosts", Array{"other.test"});
    CHECK_EQ(d.run(d.job()), 1);
    CHECK_EQ(d.asked.size(), size_t{0});
    CHECK_EQ(d.sealed().result.str("stop_reason"), "saturated");
    check_result(d.sealed().result);

    Jobs bad;
    const auto usual = bad.wire.answer;
    bad.wire.answer = [&](const FakeWire::Call& call) {
        if (call.request.body.find("\\\"task\\\":\\\"plan\\\"") == std::string::npos) return usual(call);
        return ResearchDesk::completed("fixture-model", fields({{"questions", Array{fields({{"id", "q1"}, {"text", "x"}})}}, {"queries", Array{fields({{"text", "ports"}, {"url", "https://example.org/start"}, {"question_ids", Array{"q1"}}})}}}));
    };
    CHECK_EQ(bad.run(bad.job()), 1);
    CHECK_EQ(bad.sealed().result.str("status"), "failed");  // a plan has no place for addresses
    CHECK_EQ(bad.asked.size(), size_t{0});
    check_result(bad.sealed().result);
}

TEST(a_plain_job_needs_no_log_and_may_read_several_pages_at_once) {
    Jobs d;
    for (const char* key : {"continuation", "research_recovery", "source_work", "model_work", "journal"}) d.recipe.erase(key);
    d.recipe.set("execution", fields({{"schema", "ghimera.execution/1"}, {"active_sources", 3}, {"extraction_workers", 2}, {"scoring_workers", 2}, {"judge_workers", 2}, {"semantic_workers", 1}, {"visual_workers", 1}}));
    CHECK_EQ(d.run(d.job("chimera.collector-command/1", {})), 0);
    CHECK_EQ(d.complaint, "");
    CHECK(!std::filesystem::exists(d.dir + "/out/reservation.json"));
    CHECK_EQ(d.sealed().result.find("harvest")->find("documents")->size(), size_t{3});
    d.more = {"--go-on"};
    CHECK_EQ(d.run(d.job("chimera.collector-command/1", {})), 2);
    CHECK(d.complaint.find("keeps no reservation") != std::string::npos);
}
