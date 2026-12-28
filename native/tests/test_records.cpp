// What a run records: its chained log, model and encoding calls written down before they are sent,
// kept searches, pages kept as they came, and a person's decisions about calls with an unknown outcome.
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <map>
#include <sstream>

#include <sqlite3.h>

#include "fake_service.hpp"
#include "model_log.hpp"
#include "pace.hpp"
#include "policy.hpp"
#include "record_shapes.hpp"
#include "records_command.hpp"
#include "retained.hpp"
#include "run_journal.hpp"
#include "run_log.hpp"
#include "run_vectors.hpp"
#include "runner.hpp"
#include "search.hpp"
#include "search_history.hpp"
#include "source_versions.hpp"
#include "source_work.hpp"
#include "spec.hpp"
#include "state.hpp"
#include "testing.hpp"
#include "util.hpp"

using namespace ghn;
using json::Value;

std::string temp_dir();

namespace {

Value table(const std::string& toml) { return toml_to_json(toml); }

std::string journal_toml(const std::string& dir, const std::string& more = "") {
    return "schema = \"ghimera.records/1\"\n[journal]\nschema = \"chimera.run-journal-config/1\"\ndirectory = \"" + dir +
           "/runs\"\nmax_record_bytes = 200000\nmax_journal_bytes = 4000000\nmax_summary_bytes = 200000\nmax_records = 500\n" + more;
}
const std::string kPages = "[source_work]\nschema = \"ghimera.source-work/1\"\nmax_operations = 20\nmax_page_bytes = 100000\nmax_result_bytes = 100000\n"
                           "max_operation_bytes = 300000\nmax_store_bytes = 5000000\ndatabase_timeout_seconds = 2\n";
const std::string kModels = "[model_work]\nschema = \"ghimera.model-work/1\"\nuncertain_policy = \"hold\"\n"
                            "[model_work.results]\nschema = \"ghimera.model-results/1\"\nmax_result_bytes = 10000\n";
const std::string kDecisions = "[research_recovery]\nschema = \"ghimera.research-recovery/3\"\nmax_snapshot_bytes = 100000\nclock_policy = \"include_downtime\"\n"
                               "tail_policy = \"acknowledged_model_return\"\n[research_recovery.model_reconciliation]\n"
                               "schema = \"ghimera.model-reconciliation-policy/1\"\nmax_decisions_per_run = 1\nmax_decision_bytes = 16384\n";
const std::string kQueries = "[research_recovery]\nschema = \"ghimera.research-recovery/4\"\nmax_snapshot_bytes = 100000\nclock_policy = \"include_downtime\"\n"
                             "tail_policy = \"acknowledged_model_return\"\nquery_control = \"serial_acknowledged\"\n";

Value service(const std::string& prefix = "passage: ", int batch = 2) {
    return record::read("EmbeddingServiceConfig", table(
        "endpoint = \"https://encoder.test/v1/embeddings\"\napproved_addresses = [\"10.0.0.1\"]\nallow_plaintext = false\nallow_plaintext_credentials = false\n"
        "authorization = \"none\"\nmodel_id = \"e5\"\nrevision = \"r1\"\nserved_model = \"e5\"\ntimeout_seconds = 5\nmax_request_bytes = 100000\n"
        "max_response_bytes = 20000\nmax_header_bytes = 1000\nrequire_usage = false\nmax_input_chars = 500\nschema = \"chimera.embedding-service/1\"\n"
        "dimensions = 2\nrequest_dimensions = false\nmax_batch_texts = " + std::to_string(batch) + "\nmax_text_chars = 200\ntext_prefix = \"" + prefix + "\"\n"));
}

struct Journal {
    std::string dir = temp_dir();
    RecordsPolicy policy;
    Value config;
    explicit Journal(const std::string& more = "") : policy(records_policy(table(journal_toml(dir, more)))), config(policy.tables) {}
    std::unique_ptr<RunJournal> start(const std::string& id = "run") {
        auto goal = Value::object();
        goal.set("text", "find ports");
        return RunJournal::start(policy.journal, id, goal, config, model_identity("judge", "1"));
    }
    std::unique_ptr<RunJournal> again(const std::string& id = "run") { return RunJournal::resume(policy.journal, id); }
    JournalReport read(const std::string& id = "run") { return read_journal(policy.journal, id); }
    std::string file(const std::string& name, const std::string& id = "run") { return dir + "/runs/" + id + "/" + name; }
    std::string records_file() {
        const auto path = dir + "/records.toml";
        std::ofstream(path) << written;
        return path;
    }
    std::string written;
};

Value receipt_of(const RunJournal& journal, const std::string& stop) {
    auto receipt = Value::object();
    for (const char* key : {"fetches", "bytes_read", "judge_calls", "accepted_documents"}) receipt.set(key, 0);
    receipt.set("elapsed_seconds", 1);
    receipt.set("stop_reason", stop);
    receipt.set("effective_config", journal.config());
    receipt.set("judge", *journal.header().find("judge"));
    return receipt;
}

void overwrite(const std::string& path, const std::string& data) { std::ofstream(path, std::ios::binary | std::ios::trunc) << data; }

std::string why(const std::function<void()>& work) {
    try { work(); } catch (const std::exception& e) { return e.what(); }
    return "";
}
bool says(const std::string& text, const std::string& part) { return text.find(part) != std::string::npos; }

ModelCall plan(const std::string& request = "request") { return {"plan", model_identity("planner", "1"), request, false, ""}; }

}  // namespace

// ── the log ──

TEST(retained_records_require_one_bounded_member_and_exact_framing) {
    const auto base = temp_dir() + "/result.json";
    const auto compressed = base + ".gz";
    const auto text = std::string(2 * 65536, 'a');
    const auto bytes = gzip_deterministic(text);
    CHECK_THROWS(retained::read(base, text.size()));
    write_file_atomic(compressed, bytes);
    CHECK_EQ(retained::read(base, text.size()), text);
    CHECK_THROWS(retained::read(base, text.size() - 1));
    write_file_atomic(base, text);
    CHECK_THROWS(retained::read(base, text.size()));
    CHECK(std::filesystem::remove(base));
    auto damaged = bytes;
    damaged[damaged.size() - 5] ^= 1;
    for (const auto& invalid : {bytes.substr(0, bytes.size() - 1), damaged, bytes + "!", bytes + gzip_deterministic("")}) {
        write_file_atomic(compressed, invalid);
        CHECK_THROWS(retained::read(base, text.size()));
    }
}

TEST(a_run_log_is_chained_sealed_and_checked) {
    Journal j;
    {
        // This test edits individual uncompressed lines. The next test
        // damages gzip members at their independent recovery boundaries.
        constexpr auto key = "GHIMERA_JOURNAL_STORAGE";
        const auto previous = env(key);
        CHECK_EQ(::setenv(key, "plain", 1), 0);
        auto log = j.start();
        CHECK_EQ(previous.empty() ? ::unsetenv(key) : ::setenv(key, previous.c_str(), 1), 0);
        CHECK(!log->compressed());
        auto row = ledger_row("policy", "first observation");
        row.set("latency_seconds", 1);  // a whole number where the record holds a fraction
        CHECK_EQ(log->append(row), 0LL);
        log->append_all({ledger_row("policy", "二番目"), ledger_row("stop", "frontier_empty")});
        CHECK(!j.read().complete());
        CHECK(says(why([&] { log->finish(receipt_of(*log, "failed"), {}); }), "does not end"));
        CHECK(says(why([&] { log->append(ledger_row("policy", "late")); }), "takes no more"));
    }
    auto log = j.again();
    log->finish(receipt_of(*log, "frontier_empty"), {});
    CHECK_THROWS(log->append(ledger_row("policy", "late")));
    const auto report = j.read();
    CHECK(report.complete() && !report.incomplete_tail);
    CHECK_EQ(report.entries.size(), size_t(3));
    CHECK_EQ(report.entries[0].find("latency_seconds")->kind() == Value::Kind::Float, true);
    CHECK(says(why([&] { j.again(); }), "sealed"));
    struct stat info{};
    CHECK_EQ(::stat(j.file("ledger.jsonl").c_str(), &info), 0);
    CHECK_EQ(info.st_mode & 0777, 0600u);

    // Any change to a line, their order or their number shows.
    const auto original = read_file(j.file("ledger.jsonl"));
    const auto first = original.find('\n') + 1, second = original.find('\n', first) + 1;
    for (const auto& damaged : {replace_all(original, "first observation", "other observation"), original.substr(first), original.substr(0, second),
                                original.substr(first, second - first) + original.substr(0, first) + original.substr(second), original + "{",
                                original + original.substr(second), replace_all(original, "\"reason\":", "\"cause\":"), replace_all(original, "1.0", "1.00")}) {
        overwrite(j.file("ledger.jsonl"), damaged);
        CHECK_THROWS(j.read());
    }
    overwrite(j.file("ledger.jsonl"), original);
    CHECK(j.read().complete());
    overwrite(j.file("summary.json"), replace_all(read_file(j.file("summary.json")), "\"fetches\":0", "\"fetches\":1"));
    CHECK(says(why([&] { j.read(); }), "fetches"));
}

TEST(a_run_log_pins_its_encoding_and_checks_each_gzip_block) {
    Journal j;
    constexpr auto key = "GHIMERA_JOURNAL_STORAGE";
    ::setenv(key, "unknown", 1);
    CHECK_THROWS(j.start());
    ::setenv(key, "gzip", 1);
    auto log = j.start();
    ::unsetenv(key);
    const auto path = j.file("ledger.jsonl.bgz");
    CHECK(log->compressed());
    CHECK(j.read().entries.empty());
    log->append(ledger_row("policy", "first"));
    const auto first = read_file(path);
    log->append(ledger_row("policy", "second"));
    const auto both = read_file(path);
    log.reset();
    const auto second = both.substr(first.size());
    for (auto count : {size_t(1), size_t(11), second.size() / 2, second.size() - 1}) {
        overwrite(path, first + second.substr(0, count));
        auto report = j.read();
        CHECK(report.incomplete_tail);
        CHECK_EQ(report.entries.size(), size_t(1));
        CHECK_THROWS(j.again());
    }
    auto invalid = both;
    invalid.back() ^= 1;
    for (const auto& corrupt : {second + first, first + first, invalid, both + gzip_deterministic(""),
                                gzip_deterministic(gunzip(first) + gunzip(second))}) {
        overwrite(path, corrupt);
        CHECK_THROWS(j.read());
    }
    overwrite(path, both);
    log = j.again();
    CHECK(log->compressed());
    log->append(ledger_row("stop", "frontier_empty"));
    log->finish(receipt_of(*log, "frontier_empty"), {});
    const auto sealed = j.read();
    CHECK(sealed.complete());
    CHECK(sealed.stored_bytes < sealed.bytes);
    CHECK_EQ(sealed.entries.size(), size_t(3));
    const auto data = read_file(path);
    overwrite(path, both);
    CHECK_THROWS(j.read());
    overwrite(path, data.substr(0, data.size() - 1));
    CHECK_THROWS(j.read());
    overwrite(path, data);
    write_private_file_once(j.file("ledger.jsonl"), "");
    CHECK_THROWS(j.read());
}

TEST(a_cut_off_line_is_shown_and_never_repaired) {
    Journal j;
    j.start()->append(ledger_row("policy", "kept"));
    std::ofstream(j.file("ledger.jsonl"), std::ios::app) << "{\"schema\":";
    const auto report = j.read();
    CHECK(report.incomplete_tail && !report.complete());
    CHECK_EQ(report.entries.size(), size_t(1));
    CHECK(says(why([&] { j.again(); }), "cut off"));
    CHECK(ends_with(read_file(j.file("ledger.jsonl")), "{\"schema\":"));
}

TEST(a_run_log_keeps_to_its_place_its_one_writer_and_its_limits) {
    Journal j;
    auto log = j.start();
    CHECK(says(why([&] { j.start(); }), "already has a log"));
    CHECK(says(why([&] { j.again(); }), "another process"));
    CHECK_THROWS(j.start("../out"));
    CHECK_THROWS(j.start(""));
    CHECK(says(why([&] { log->check_capacity({200001}); }), "max_record_bytes"));
    CHECK(says(why([&] { log->check_capacity(std::vector<long long>(501, 10)); }), "no room"));
    log->append(ledger_row("policy", "one"));
    std::ofstream(j.file("ledger.jsonl"), std::ios::app) << "x";
    CHECK(says(why([&] { log->append(ledger_row("policy", "two")); }), "written by someone else"));
    CHECK_THROWS(log->check_open());

    log = j.start("other");
    CHECK_THROWS(log->append(ledger_row("policy", std::string(200000, 'x'))));
    CHECK_EQ(j.read("other").entries.size(), size_t(0));
    log = j.start("third");
    auto bad = ledger_row("model_replay", "no evidence");
    CHECK(says(why([&] { log->append(bad); }), "needs its model_replay"));

    ::chmod((j.dir + "/runs").c_str(), 0750);
    CHECK(says(why([&] { j.read("other"); }), "other users"));
    ::chmod((j.dir + "/runs").c_str(), 0700);
    std::filesystem::create_directory_symlink(j.dir + "/runs", j.dir + "/link");
    auto linked = j.policy.journal;
    linked.directory = j.dir + "/link";
    CHECK(says(why([&] { read_journal(linked, "other"); }), "symlink"));
}

TEST(the_run_log_command_says_how_a_run_stands) {
    Journal j;
    j.written = journal_toml(j.dir);
    auto log = j.start();
    std::ostringstream out, err;
    const std::vector<std::string> args{"--records", j.records_file(), "--run-id", "run"};
    CHECK_EQ(records_command("run-log", args, out, err), 1);
    CHECK_EQ(out.str(), std::string("run_id=run state=unsealed rows=0 incomplete_tail=false stop_reason=unsealed\n"));
    log->append(ledger_row("stop", "saturated"));
    log->finish(receipt_of(*log, "saturated"), {});
    out.str("");
    CHECK_EQ(records_command("run-log", args, out, err), 0);
    CHECK_EQ(out.str(), std::string("run_id=run state=complete rows=1 incomplete_tail=false stop_reason=saturated\n"));
    overwrite(j.file("ledger.jsonl"), "");
    CHECK_EQ(records_command("run-log", args, out, err), 2);
    CHECK_EQ(records_command("run-log", {"--records"}, out, err), 2);
    CHECK_EQ(records_command("run-log", {"--records", j.records_file(), "--run-id", "run", "--observe", "1"}, out, err), 2);
}

TEST(a_records_file_is_strict) {
    const auto refused = [](const std::string& toml) { return why([&] { records_policy(table(toml)); }); };
    CHECK_EQ(refused(journal_toml("/x", kPages + kModels + kDecisions)), std::string());
    CHECK(says(refused("schema = \"ghimera.records/1\"\n"), "[journal]"));
    CHECK(says(refused(journal_toml("/x", "keep = 1\n")), "keep"));
    CHECK(says(refused(journal_toml("/x", "[other]\n")), "other"));
    CHECK(says(refused(journal_toml("x")), "absolute"));
    CHECK(says(refused(replace_all(journal_toml("/x"), "max_record_bytes = 200000", "max_record_bytes = 5000000")), "max_record_bytes"));
    CHECK(says(refused(journal_toml("/x", replace_all(kPages, "300000", "200000"))), "max_operation_bytes"));
    CHECK(says(refused(journal_toml("/x", kPages + "[source_work.frontier]\nschema = \"ghimera.source-frontier/1\"\nmax_entries = 1\nmax_entry_bytes = 9\nmax_frontier_bytes = 8\n")), "max_entry_bytes"));
    CHECK(says(refused(journal_toml("/x", replace_all(kQueries, "/4", "/3"))), "research-recovery/3"));
    CHECK(says(refused(journal_toml("/x", replace_all(kModels, "max_result_bytes = 10000", "max_result_bytes = 10000\nmax_total_result_bytes = 1"))), "max_total_result_bytes"));
}

TEST(records_are_written_as_the_python_version_writes_them) {
    const auto held = json::parse(read_file(std::string(GHN_FIXTURES) + "/python-records.json"));
    size_t seen = 0;
    for (const auto& one : held.as_array()) {
        const auto shape = one.str("shape"), text = one.str("text");
        const auto read = record::parse(shape, text);
        CHECK_EQ(record::text(read), text);
        CHECK_EQ(sha256_hex(record::canonical(read)), one.str("canonical_sha256"));
        // The log holds its fields sorted; the declared order comes back with the shape.
        CHECK_EQ(record::text(record::parse(shape, record::canonical(read))), text);
        ++seen;
    }
    CHECK(seen > 20);
    CHECK_THROWS(record::parse("Goal", "{\"text\":\"a\",\"more\":1}"));
    CHECK_THROWS(record::parse("Goal", "{}"));
    CHECK_THROWS(record::parse("Goal", "{\"text\":\"\"}"));
    CHECK_EQ(record::unpack(record::pack("\xff\xfe\xfb?")), std::string("\xff\xfe\xfb?"));
    CHECK_THROWS(record::unpack("__8+"));
    CHECK_THROWS(record::unpack("_x=="));  // bits that no writer sets
}

// ── model calls ──

TEST(a_model_call_is_on_disk_before_it_is_sent_and_its_answer_is_read_not_asked_again) {
    Journal j(kModels);
    int sent = 0;
    const auto send = [&](const std::string& answer) {
        return [&, answer] {
            const auto rows = j.read();
            CHECK_EQ(rows.entries.back().str("event"), std::string("model_intent"));
            ++sent;
            return ModelAnswer{answer, 0, ""};
        };
    };
    {
        auto log = j.start();
        ModelLog models(*log);
        CHECK_EQ(models.call(plan(), send("one")).body, std::string("one"));
        CHECK_EQ(models.call(plan(), send("two")).body, std::string("two"));  // asked twice, so sent twice
        CHECK_EQ(models.call(plan("other"), send("three")).body, std::string("three"));
        auto outside = plan();
        outside.model = model_identity("planner", "1", "external");
        CHECK_THROWS(models.call(outside, send("no")));
    }
    CHECK_EQ(sent, 3);
    auto log = j.again();
    ModelLog models(*log);
    CHECK_EQ(models.call(plan("other"), send("new")).body, std::string("three"));
    CHECK_EQ(models.call(plan(), send("new")).body, std::string("one"));
    CHECK_EQ(models.call(plan(), send("new")).body, std::string("two"));
    CHECK_EQ(sent, 3);
    CHECK_EQ(models.call(plan(), send("four")).body, std::string("four"));
    CHECK_EQ(sent, 4);
    auto reviewer = plan("other");
    reviewer.phase = "review";
    CHECK_EQ(models.call(reviewer, send("five")).body, std::string("five"));
    const auto report = j.read();
    CHECK_EQ(report.entries.size(), size_t(6 + 3 + 4));
    CHECK_EQ(report.entries[2].find("model_intent")->integer("judge_reservation"), int64_t(2));
}

TEST(a_wire_answer_comes_back_with_its_status) {
    Journal j(kModels);
    auto call = plan();
    call.wire = true;
    call.url = "https://a.test/";
    { auto log = j.start(); ModelLog(*log).call(call, [] { return ModelAnswer{"{\"a\":1}\n", 201, "application/json"}; }); }
    auto log = j.again();
    const auto held = ModelLog(*log).call(call, []() -> ModelAnswer { throw std::logic_error("sent again"); });
    CHECK_EQ(held.body + std::to_string(held.status) + held.content_type, std::string("{\"a\":1}\n201application/json"));
}

TEST(nothing_is_sent_while_a_model_calls_outcome_is_unknown) {
    Journal j(kModels + kDecisions);
    {
        auto log = j.start();
        ModelLog models(*log);
        CHECK_THROWS(models.call(plan(), []() -> ModelAnswer { throw AiError("model_unavailable", "dropped"); }));
        // The caller saw it fail and may go on in this process.
        CHECK_EQ(models.call(plan("next"), [] { return ModelAnswer{"fine", 0, ""}; }).body, std::string("fine"));
    }
    auto log = j.again();
    ModelLog models(*log);
    CHECK_EQ(models.held().size(), size_t(1));
    CHECK_EQ(models.call(plan("next"), []() -> ModelAnswer { throw std::logic_error("sent"); }).body, std::string("fine"));
    bool held = false;
    try { models.call(plan("third"), []() -> ModelAnswer { throw std::logic_error("sent"); }); }
    catch (const ModelHeld& e) { held = e.calls == std::vector<long long>{0}; }
    CHECK(held);
}

TEST(an_answer_that_was_a_complete_no_leaves_nothing_unknown) {
    const auto held = json::parse(read_file(std::string(GHN_FIXTURES) + "/python-records.json"));
    Value refusal;
    for (const auto& one : held.as_array())
        if (one.str("shape") == "ModelCallEvidence") refusal = json::parse(one.str("text"));
    Journal j(kModels);
    auto call = plan();
    call.model = model_identity(refusal.find("service")->str("model_id"), refusal.find("service")->str("revision"));
    {
        auto log = j.start();
        CHECK_THROWS(ModelLog(*log).call(call, [&]() -> ModelAnswer { throw AiCallError("model_output_invalid", "not the schema", refusal); }));
    }
    CHECK(unknown_calls(j.read().rows()).empty());
    auto log = j.again();
    CHECK_EQ(ModelLog(*log).call(call, [] { return ModelAnswer{"ok", 0, ""}; }).body, std::string("ok"));
}

TEST(a_person_gives_an_unknown_call_up_and_allows_one_new_attempt) {
    Journal j(kModels + kDecisions);
    j.written = journal_toml(j.dir, kModels + kDecisions);
    const auto lost = []() -> ModelAnswer { throw std::runtime_error("the process died"); };
    { auto log = j.start(); CHECK_THROWS(ModelLog(*log).call(plan(), lost)); }
    std::ostringstream out, err;
    const auto command = [&](std::vector<std::string> more) {
        out.str("");
        std::vector<std::string> args{"--records", j.records_file(), "--run-id", "run"};
        args.insert(args.end(), more.begin(), more.end());
        return records_command("model-calls", args, out, err);
    };
    CHECK_EQ(command({}), 0);
    CHECK(says(out.str(), "{\"row\":0,\"phase\":\"plan\",\"model\":\"planner\""));
    CHECK_EQ(command({"--observe", "0"}), 0);
    const auto pin = out.str().substr(out.str().find("observed ") + 9, 64);
    const std::vector<std::string> decide{"--give-up", "0", "--observed", pin, "--operation-id", "first", "--caller", "owner", "--reason", "server log has no such request"};
    auto other = decide;
    other[3] = std::string(64, '0');
    CHECK_EQ(command(other), 2);
    CHECK_EQ(command(decide), 0);
    CHECK_EQ(command(decide), 2);  // the log has moved on
    CHECK_EQ(j.read().entries.size(), size_t(3));

    int sent = 0;
    {
        auto log = j.again();
        ModelLog models(*log);
        CHECK(models.held().empty());
        CHECK_THROWS(models.call(plan(), [&]() -> ModelAnswer { ++sent; throw std::runtime_error("died again"); }));
    }
    CHECK_EQ(sent, 1);
    const auto report = j.read();
    CHECK_EQ(report.entries[2].find("model_intent")->integer("judge_reservation"), int64_t(2));
    CHECK_EQ(report.entries[3].str("event"), std::string("model_attempt"));
    auto log = j.again();
    CHECK_EQ(ModelLog(*log).held().size(), size_t(1));
    CHECK(says(why([&] { observe_unknown_call(j.read(), 2); }), "no third"));
}

TEST(a_decision_needs_the_recipes_leave_a_name_and_the_state_that_was_seen) {
    Journal without(kModels);
    const auto lost = []() -> ModelAnswer { throw std::runtime_error("died"); };
    { auto log = without.start(); CHECK_THROWS(ModelLog(*log).call(plan(), lost)); }
    auto log = without.again();
    CHECK(says(why([&] { decide_unknown_call(*log, observe_unknown_call(without.read(), 0), "a", "me", "why"); }), "does not allow"));
    log->check_open();  // a refused decision does not close the log

    Journal j(kModels + kDecisions);
    { auto one = j.start(); CHECK_THROWS(ModelLog(*one).call(plan(), lost)); }
    auto open = j.again();
    const auto seen = observe_unknown_call(j.read(), 0);
    CHECK(says(why([&] { decide_unknown_call(*open, seen, "a", " ", "why"); }), "who made it"));
    CHECK_THROWS(decide_unknown_call(*open, seen, "a b", "me", "why"));
    auto changed = seen;
    changed.find("intent")->set("input_bytes", 5);
    CHECK_THROWS(decide_unknown_call(*open, changed, "a", "me", "why"));
    open->append(ledger_row("policy", "something else happened"));
    CHECK(says(why([&] { decide_unknown_call(*open, seen, "a", "me", "why"); }), "look again"));
}

TEST(a_logged_record_is_read_back_as_it_was) {
    Journal j(kModels);
    int asked = 0;
    const auto ask = [&](RunJournal& log) {
        ModelLog models(log);
        return models.record(plan(port_input({table("text = \"港口\"")}, table("limit = 3"))), [&] { ++asked; return table("said = \"港口\"\nconfidence = 1.0"); });
    };
    { auto log = j.start(); ask(*log); }
    CHECK_EQ(j.read().entries[0].find("model_intent")->str("input_sha256"), sha256_hex("{\"records\":[{\"text\":\"港口\"}],\"values\":{\"limit\":3}}"));
    auto log = j.again();
    CHECK(ask(*log) == table("said = \"港口\"\nconfidence = 1.0"));
    CHECK_EQ(asked, 1);
}

// ── encoding calls ──

namespace {

struct FakeEncoder : ai::BatchEncoder {
    ai::EmbeddingService settings;
    int asked = 0;
    std::function<void()> before;
    double value = 1;
    explicit FakeEncoder(const Value& service) : settings(ai::read_embedding_service(service, "encoder")) {}
    const ai::EmbeddingService& service() const override { return settings; }
    ai::EncodingBatch encode_batch(const std::vector<std::string>& texts) override {
        ++asked;
        if (before) before();
        auto call = ai::encoding_record(settings, texts, ai::encoding_request(settings, texts));
        call.set("response_sha256", sha256_hex("vectors"));
        call.set("response_bytes", 7);
        call.set("status", 200);
        call.set("latency_seconds", 0.25);
        call.set("usage", usage);
        call.set("outcome", "success");
        return {std::vector<std::vector<double>>(texts.size(), {value, 0.00001}), call};
    }
    Value usage;
};

struct Scored {
    Journal j;
    Value scope;
    std::vector<std::string> texts;
    Scored() {
        auto scoring = table("schema = \"ghimera.scoring/3\"\nreference_source = \"intent\"\nwindow_chars = 20\noverlap_chars = 5\nmax_windows = 3\nmax_links = 4\n"
                             "max_reference_chunks = 1\nmax_anchor_chars = 50\nkeyword_weight = 0.5\n[run_encoding_recovery]\n"
                             "schema = \"ghimera.run-encoding-recovery/1\"\nmax_result_bytes = 20000\nunknown_policy = \"hold\"\n");
        scoring.set("encoder", service());
        scoring.set("query_encoder", service("query: "));
        j.config.set("scoring", scoring);
    }
    std::unique_ptr<RunJournal> start() {
        auto log = j.start();
        const std::string text = "The harbour has two ports. 港口有很多船隻,每天都有新的消息。 Ports again at the very end.";
        const auto url = std::string("https://a.test/one"), source = sha256_hex("bytes");
        Value sample;
        const auto held = json::parse(read_file(std::string(GHN_FIXTURES) + "/python-records.json"));
        for (const auto& one : held.as_array())
            if (const auto row = json::parse(one.str("text")); row.str("event") == "extraction") sample = *row.find("source_feed");
        sample.set("source_url", url);
        sample.set("source_sha256", source);
        sample.set("title", text);  // a feed without entries reads as its title
        sample.set("entries", Value::array());
        auto parsed = ledger_row("extraction", "parsed");
        parsed.set("url", url);
        parsed.set("source_feed", sample);
        log->append(parsed);
        auto reading = Value::object();
        reading.set("schema", "ghimera.scoring-native-reading/1");
        reading.set("source_url", url);
        reading.set("source_sha256", source);
        reading.set("text_sha256", sha256_hex(text));
        reading.set("parser_sequence", 0);
        reading.set("parser_sha256", record::digest(*log->rows()[0]->find("source_feed")));
        reading.set("native_text", text);
        auto row = ledger_row("scoring_source", "native_reading");
        row.set("url", url);
        row.set("scoring_reading", reading);
        log->append(row);
        auto binding = Value::object();
        binding.set("schema", "ghimera.scoring-source/1");
        binding.set("source_url", url);
        binding.set("source_sha256", source);
        binding.set("text_sha256", sha256_hex(text));
        binding.set("reading_sequence", 1);
        binding.set("reading_sha256", record::digest(*log->rows()[1]));
        auto windows = Value::array(), links = Value::array();
        for (const auto& [from, to] : ai::scored_windows(text, "find ports", ai::read_scoring(*j.config.find("scoring")))) {
            auto pair = Value::array();
            pair.push(from);
            pair.push(to);
            windows.push(pair);
            const auto letters = utf8_decode(text);
            texts.push_back(utf8_encode(std::vector<uint32_t>(letters.begin() + from, letters.begin() + to)));
        }
        links.push("https://a.test/two\nnext port");
        texts.push_back("https://a.test/two\nnext port");
        scope = Value::object();
        scope.set("goal_text", "find ports");
        scope.set("document_sha256", source);
        scope.set("canonical_url", url);
        scope.set("source", binding);
        scope.set("windows", windows);
        scope.set("link_inputs", links);
        return log;
    }
    ai::RunSpend spend;
    ai::RunVectors vectors(RunJournal& log) {
        return {ai::read_scoring(*j.config.find("scoring")), log.header().str("run_id"), log.header_sha256(), log, spend, [&](const auto& sizes) { log.check_capacity(sizes); }};
    }
};

}  // namespace

TEST(a_runs_vectors_are_paid_for_once) {
    Scored s;
    FakeEncoder passages(service()), queries(service("query: "));
    std::vector<std::vector<double>> first;
    {
        auto log = s.start();
        auto encodings = s.vectors(*log);
        CHECK_EQ(s.texts.size(), size_t(4));
        queries.before = [&] { CHECK_EQ(s.j.read().entries.back().str("event"), std::string("run_encoding_intent")); };
        encodings.encode(s.scope, "intent", queries, {"find ports"});
        first = encodings.encode(s.scope, "source", passages, s.texts);
        CHECK_EQ(first.size(), size_t(4));
    }
    CHECK_EQ(passages.asked, 2);  // four texts, two to a request
    const auto spent = ai::check_encoding_rows(s.j.config, s.j.read().rows());
    CHECK_EQ(spent.calls, 3LL);
    {
        auto log = s.j.again();
        auto encodings = s.vectors(*log);
        CHECK(encodings.encode(s.scope, "source", passages, s.texts) == first);
        CHECK_EQ(passages.asked, 2);
        CHECK_EQ(ai::check_encoding_rows(s.j.config, log->rows()).calls, 3LL);  // reading the log is free
        // The same page a second time in one process is a new call.
        encodings.encode(s.scope, "source", passages, s.texts);
        CHECK_EQ(passages.asked, 4);
        auto wrong = s.texts;
        wrong[0] += "!";
        CHECK_THROWS(encodings.encode(s.scope, "source", passages, wrong));
        CHECK_EQ(passages.asked, 4);
    }
    CHECK(!s.j.read().complete());
}

TEST(a_run_scores_no_more_pages_after_an_encoding_call_without_vectors) {
    Scored s;
    FakeEncoder passages(service());
    auto log = s.start();
    {
        auto encodings = s.vectors(*log);
        passages.before = [] { throw AiError("model_unavailable", "gone"); };
        CHECK_THROWS(encodings.encode(s.scope, "source", passages, s.texts));
        passages.before = {};
        CHECK(says(why([&] { encodings.encode(s.scope, "source", passages, s.texts); }), "no known outcome"));
    }
    CHECK_EQ(passages.asked, 1);
    const auto report = s.j.read();
    CHECK_EQ(report.entries.back().find("encoding_call")->str("telemetry"), std::string("unavailable"));
    CHECK_EQ(ai::unknown_encodings(report.rows()).size(), size_t(1));

    Scored zero;
    auto other = zero.start();
    passages.value = 0;
    auto encodings = zero.vectors(*other);
    passages.before = {};
    struct Flat : FakeEncoder {
        using FakeEncoder::FakeEncoder;
        ai::EncodingBatch encode_batch(const std::vector<std::string>& texts) override {
            auto out = FakeEncoder::encode_batch(texts);
            for (auto& vector : out.vectors) vector = {0, 0};
            return out;
        }
    } flat(service());
    CHECK(says(why([&] { encodings.encode(zero.scope, "source", flat, zero.texts); }), "all zeros"));
    CHECK_EQ(zero.j.read().entries.back().find("encoding_call")->str("outcome"), std::string("refused"));
}

// ── searches ──

namespace {

struct Searches {
    Journal j;
    State state{j.dir + "/state", true};
    FakeWire wire;
    std::unique_ptr<Searcher> searcher;
    std::unique_ptr<RunJournal> log;
    std::unique_ptr<SearchHistory> history;
    SearchUse use;
    explicit Searches(const std::string& more = kQueries, const std::string& routing = "") : j(more) {
        const auto engine = [](const std::string& id) {
            return "[[discovery.providers]]\nid = \"" + id + "\"\ndomains = [\"open_web\"]\nquery_disclosure = \"planned_query\"\nuse_contract = \"crawl_and_retain\"\n"
                   "[discovery.providers.binding]\nschema = \"chimera.searxng/1\"\nendpoint = \"https://" + id + ".example/search\"\nlanguage = \"all\"\n";
        };
        searcher = std::make_unique<Searcher>(search_plan(table("[discovery]\nschema = \"ghimera.discovery/1\"\ntarget_domains = [\"open_web\"]\n" + routing + engine("one") + engine("two"))),
                                              wire, [](double) {});
        wire.answer = [](const FakeWire::Call& call) {
            return FakeWire::json("{\"results\":[{\"url\":\"https://" + call.policy.endpoint.substr(8, 3) + "/1\",\"title\":\"港口\"}]}");
        };
        log = j.start();
        history = std::make_unique<SearchHistory>(*log);
    }
    void again() {
        history.reset();
        log.reset();
        log = j.again();
        history = std::make_unique<SearchHistory>(*log);
    }
    double seconds = 20;
    std::string find(const std::string& text, int index = 0) {
        history->at(1, index, {"q1"});
        SearchAsk ask;
        ask.text = text;
        ask.results = 3;
        ask.language = "zh-TW";
        ask.timeout_seconds = seconds;
        ask.now = 1796808000.0;
        ask.log = history.get();
        std::string urls;
        for (const auto& hit : searcher->find(ask, state, use).hits) urls += hit.url + " " + hit.title + ";";
        return urls;
    }
};

}  // namespace

TEST(search_answers_are_kept_and_read_again_and_calls_are_counted_by_engine) {
    Searches s;
    CHECK_EQ(s.find("ports"), std::string("https://one/1 港口;"));
    CHECK_EQ(s.find("ports", 1), std::string("https://one/1 港口;"));  // a second question in the same words
    CHECK_EQ(s.wire.calls.size(), size_t(2));
    s.again();
    CHECK_EQ(s.find("ports"), std::string("https://one/1 港口;"));
    CHECK_EQ(s.find("ports", 1), std::string("https://one/1 港口;"));
    CHECK_EQ(s.wire.calls.size(), size_t(2));
    CHECK_EQ(s.find("ships", 2), std::string("https://one/1 港口;"));
    CHECK_EQ(s.wire.calls.size(), size_t(3));
    const auto kept = s.history->observations();
    CHECK_EQ(kept.size(), size_t(3));
    CHECK_EQ(kept[2].find("query")->str("text") + kept[2].find("query")->str("language"), std::string("shipszh-TW"));
    CHECK(starts_with(record::unpack(kept[0].find("response")->str("raw")), "{\"results\""));
    CHECK_EQ(s.history->calls().begin()->second, 3LL);
    const auto rows = s.j.read();
    CHECK_EQ(count_fetches(s.j.config, rows.rows()), 3LL);
    CHECK_EQ(rows.entries.back().integer("bytes_read") > 0, true);
}

TEST(a_search_over_the_recipes_allowance_is_not_sent) {
    Searches s;
    s.log.reset();
    s.j.config.set("research", table("max_query_chars = 10\nresults_per_query = 3\n"));
    s.j.config.set("request_timeout_seconds", 30.0);
    s.log = s.j.start("second");
    s.history = std::make_unique<SearchHistory>(*s.log);
    CHECK_EQ(s.find("ports"), std::string("https://one/1 港口;"));
    CHECK_EQ(s.find("eleven char"), std::string());
    s.seconds = 31;
    CHECK_EQ(s.find("ports", 1), std::string());
    CHECK_EQ(s.wire.calls.size(), size_t(1));
    CHECK_EQ(s.j.read("second").entries.size(), size_t(2));
}

TEST(a_search_whose_answer_never_came_is_asked_again_under_its_first_number) {
    Searches s;
    const pid_t child = ::fork();
    if (!child) {
        s.wire.answer = [&](const FakeWire::Call&) -> ServiceResponse { ::_exit(s.j.read().entries.back().str("event") == "query_intent" ? 7 : 2); };
        s.find("ports");
        ::_exit(1);
    }
    int status = 0;
    ::waitpid(child, &status, 0);
    CHECK_EQ(WEXITSTATUS(status), 7);
    s.again();
    CHECK_EQ(check_query_rows(s.j.config, s.log->rows()).size(), size_t(1));
    s.wire.answer = [](const FakeWire::Call&) { return FakeWire::json("{\"results\":[{\"url\":\"https://x/1\",\"title\":\"X\"}]}"); };
    CHECK_EQ(s.find("ports"), std::string("https://x/1 X;"));
    CHECK_EQ(s.j.read().entries.size(), size_t(2));
    CHECK_EQ(s.history->calls().begin()->second, 1LL);
}

TEST(engines_that_answer_together_are_asked_one_after_another_when_answers_are_kept) {
    Searches s(kQueries, "mode = \"fanout\"\nprovider_concurrency = 2\n");
    CHECK_EQ(s.find("ports"), std::string("https://one/1 港口;https://two/1 港口;"));
    const auto rows = s.j.read();
    CHECK_EQ(rows.entries.size(), size_t(4));
    CHECK_EQ(rows.entries[2].find("query_reservation")->find("cursor")->integer("provider_index"), int64_t(1));

    Searches plain("", "mode = \"fanout\"\nprovider_concurrency = 2\n");
    plain.wire.answer = [](const FakeWire::Call& call) { return says(call.policy.endpoint, "one.") ? FakeWire::json("", 500) : FakeWire::json("{\"results\":[]}"); };
    CHECK_EQ(plain.find("ports"), std::string());
    const auto counted = plain.j.read();
    CHECK_EQ(counted.entries.size(), size_t(2));  // what each engine was asked and how it ended, without the answer
    CHECK_EQ(std::count_if(counted.entries.begin(), counted.entries.end(), [](const auto& row) { return row.str("refusal") == "search_unavailable"; }), 1L);
    CHECK(plain.history->observations().empty());
}

TEST(new_answers_also_keep_a_search_with_its_engine) {
    Searches s("", "stagnation_window = 1\nmin_new_documents = 1\nmin_new_answers = 2\nmax_strategy_changes = 1\n");
    const auto first = [&] {
        SearchAsk ask;
        ask.text = "ports";
        ask.now = 1796808000.0;
        return s.searcher->find(ask, s.state, s.use, "run:q").hits.front().url;
    };
    s.searcher->learned(s.state, "run:q", 0, 2);
    CHECK_EQ(first(), std::string("https://one/1"));
    s.searcher->learned(s.state, "run:q", 0, 1);
    CHECK_EQ(first(), std::string("https://two/1"));
}

// ── pages ──

TEST(a_page_is_kept_before_it_is_worked_on_and_a_crash_leaves_it_there) {
    Journal j(kPages);
    const auto page = [](const std::string& url, const std::string& body) {
        auto out = Value::object();
        out.set("url", url);
        out.set("final_url", url);
        out.set("status", 200);
        out.set("content_type", "text/html");
        out.set("body", record::pack(body));
        return out;
    };
    std::string done, half, never;
    {
        auto log = j.start();
        auto work = SourceWork::create(*log);
        done = work->begin(source_request("https://a.test/1", {}), 0);
        CHECK_THROWS(work->processing(done));
        CHECK_THROWS(work->acquired(done, page("https://a.test/other", "x")));
        work->acquired(done, page("https://a.test/1", "one"));
        CHECK_THROWS(work->acquired(done, page("https://a.test/1", "changed")));
        work->processing(done);
        work->processed(done, 0);
        CHECK_THROWS(work->refused(done, "late", 0));
        CHECK(says(why([&] { work->begin(source_request("https://a.test/1", {}), 0); }), "already"));
        half = work->begin(source_request("https://a.test/2", {}), 0);
        work->acquired(half, page("https://a.test/2", "二"));
        never = work->begin(source_request("https://a.test/3", {}), 0);
        CHECK_THROWS(work->acquired(never, page("https://a.test/3", std::string(100000, 'x'))));  // over max_page_bytes
        auto seen = SourceWork::open(j.policy.journal, "run");
        CHECK(!seen->take_over());
        CHECK(seen->report().writer_active && seen->report().unresolved.empty());
    }
    j.written = journal_toml(j.dir, kPages);
    std::ostringstream out, err;
    CHECK_EQ(records_command("originals", {"--records", j.records_file(), "--run-id", "run"}, out, err), 0);
    CHECK_EQ(out.str(), std::string("run_id=run operations=3 writer_active=False unresolved=2\n"));
    auto work = SourceWork::open(j.policy.journal, "run");
    CHECK(work->unfinished() == (std::vector<std::string>{half, never}));
    CHECK_EQ(record::unpack(work->operation(half).find("page")->str("body")), std::string("二"));
    CHECK_THROWS(work->processing(half));  // only its owner changes it
    CHECK(work->take_over());
    work->processing(half);
    work->processed(half, 5);
    CHECK(says(why([&] { work->report(); }), "rows that the run's log does not have"));
    PrivateDatabase database(j.dir + "/runs/run/source-work", "operations.sqlite", 2, false);
    database.script("UPDATE operations SET payload=replace(payload,'processed','Processed') WHERE sequence=1");
    CHECK(says(why([&] { SourceWork::open(j.policy.journal, "run"); }), "changed"));
    database.script("DELETE FROM operations WHERE sequence=2");
    CHECK_THROWS(SourceWork::open(j.policy.journal, "run"));
}

TEST(room_for_a_page_is_there_before_it_is_asked_for) {
    Journal j(replace_all(kPages, "max_store_bytes = 5000000", "max_store_bytes = 500000"));
    auto log = j.start();
    auto work = SourceWork::create(*log);
    const auto one = work->begin(source_request("https://a.test/1", {}), 0);
    CHECK(says(why([&] { work->begin(source_request("https://a.test/2", {}), 0); }), "max_store_bytes"));
    work->refused(one, "HTTP 404", 0);
    work->begin(source_request("https://a.test/2", {}), 0);
    CHECK_THROWS(source_request("not a url", {}).size() && (work->begin(source_request("ftp://a.test/", {}), 0), true));
}

TEST(a_queue_keeps_its_order_its_most_urgent_wish_and_what_was_dropped) {
    Journal j(kPages + "[source_work.frontier]\nschema = \"ghimera.source-frontier/1\"\nmax_entries = 3\nmax_entry_bytes = 2000\nmax_frontier_bytes = 6000\n");
    auto log = j.start();
    auto work = SourceWork::create(*log);
    const auto at = [](const std::string& path) { return source_request("https://a.test/" + path, {}); };
    CHECK(says(why([&] { work->begin(at("1"), 0); }), "not queued"));
    work->enqueue({at("1"), at("2"), at("1")}, -0.25, 0);
    work->enqueue({at("2")}, -1, 0);
    work->enqueue({at("2")}, 0, 0);
    CHECK_EQ(work->queued().size(), size_t(2));
    CHECK_EQ(work->queued()[1].find("priority")->as_number(), -1.0);
    auto moved = at("2");
    moved.set("reference_hops", 1);
    CHECK_THROWS(work->enqueue({moved}, 0, 0));  // the same page with another history
    work->begin(at("1"), 0);
    work->discard(at("2"), "out_of_scope", 0);
    CHECK(work->queued().empty());
    CHECK_THROWS(work->enqueue({at("2")}, 0, 0));
    work->enqueue({at("3")}, 0, 0);
    CHECK(says(why([&] { work->enqueue({at("4")}, 0, 0); }), "frontier"));
    work.reset();
    const auto report = SourceWork::open(j.policy.journal, "run")->report();
    CHECK_EQ(report.queued, 1LL);
    CHECK_EQ(report.unresolved.size(), size_t(1));
}

// ── a watch with records ──

namespace {

struct Net : Transport {
    std::map<std::string, std::pair<std::string, std::string>> pages;  // url: type, body
    std::map<std::string, int> asked;
    Response get(const FetchRequest& request) override {
        ++asked[request.url];
        Response out;
        out.url = out.final_url = request.url;
        const auto page = pages.find(request.url);
        out.status = page == pages.end() ? 404 : 200;
        out.headers["content-type"] = page == pages.end() ? "text/html" : page->second.first;
        out.headers["set-cookie"] = "id=secret";
        if (page != pages.end()) out.body = page->second.second;
        return out;
    }
    std::string impersonation(const std::string&) const override { return "none"; }
};

struct Watching {
    std::string dir;
    double clock = 1796808000.0;
    State state{dir + "/state", !path_exists(dir + "/state")};
    Pacer pacer{state, 4, [this] { return clock; }, [this](double s) { clock += s; }, 11, 1e9};
    Decisions decisions;
    Net net;
    RunnerOptions options;
    RecordsPolicy records;
    explicit Watching(const std::string& where, const std::string& more = kPages) : dir(where), records(records_policy(table(journal_toml(where, more)))) {
        decisions.load_toml("schema = \"ghimera.decisions/1\"\n[[decision]]\nid = \"t\"\nsources = [\"outlet_fetch\"]\nhosts = [\"site.test\"]\ndecision = \"collect\"\nrobots = \"obey\"\n");
        net.pages["https://site.test/"] = {"text/html", "<a href=\"/news/1\">one</a><a href=\"/news/2\">two</a><a href=\"/news/3\">three</a>"};
        for (const std::string n : {"1", "2"})
            net.pages["https://site.test/news/" + n] = {"text/html; charset=utf-8", "<html><head><title>Title " + n + "</title></head><body><h1>Title " + n +
                                                        "</h1><article><p>The harbour has two ports and this is article " + n + " about them.</p></article></body></html>"};
        options.robots = std::make_shared<RobotsCache>();
        options.egress = "node";
        options.records = &records;
    }
    RunResult run(const std::string& id) {
        const auto spec = load_spec_toml("schema = \"ghimera.watch/2\"\nwatch_id = \"w\"\ntitle = \"W\"\nrecord_source = \"outlet_fetch\"\nschedule = \"*/30 * * * *\"\n[[sites]]\n"
                                         "site_id = \"s\"\nhosts = [\"site.test\"]\nseeds = [{ url = \"https://site.test/\", kind = \"list\" }]\nfollow = ['/news/\\d+$']\n");
        return Runner(net, state, pacer, decisions, options).run(spec, id);
    }
};

}  // namespace

TEST(a_watch_run_without_records_is_as_before) {
    Watching w(temp_dir());
    w.options.records = nullptr;
    const auto result = w.run("r1");
    CHECK_EQ(result.items.size(), size_t(2));
    CHECK(!result.receipt.has("run_log"));
    CHECK(!path_exists(w.dir + "/runs"));
    CHECK(w.state.control_list("run_log_open:w").empty());
}

TEST(a_watch_run_leaves_a_sealed_log_and_its_pages) {
    Watching w(temp_dir());
    const auto result = w.run("r1");
    CHECK_EQ(json::dump(*result.receipt.find("run_log")).substr(0, 15), std::string("{\"run_id\":\"r1\","));
    CHECK(result.receipt.find("run_log")->find("sealed")->as_bool());
    const auto log = read_journal(w.records.journal, "r1");
    CHECK(log.complete());
    std::map<std::string, int> events;
    for (const auto& row : log.entries) ++events[row.str("event") + ":" + row.str("reason")];
    CHECK_EQ(events["fetch:http_response"], 5);  // robots.txt, the list and three pages
    CHECK_EQ(events["refusal:item_unavailable"], 1);
    CHECK_EQ(events["extraction:item_kept"], 2);
    CHECK_EQ(log.summary.find("documents")->size(), size_t(2));
    const auto pages = SourceWork::open(w.records.journal, "r1");
    CHECK_EQ(pages->report().operations, 4LL);
    CHECK(pages->unfinished().empty());
    CHECK_EQ(read_file(w.dir + "/runs/r1/source-work/operations.sqlite").find("id=secret"), std::string::npos);
    CHECK(w.state.control_list("run_log_open:w").empty());
    // The same run id again is another log.
    CHECK_EQ(w.run("r1").receipt.find("run_log")->str("run_id"), std::string("r1.2"));
}

TEST(a_page_that_came_before_a_crash_is_not_asked_for_again) {
    const auto dir = temp_dir();
    const pid_t child = ::fork();
    if (!child) {
        Watching w(dir);
        w.options.on_items = [](auto&&, auto&&) {};
        w.options.stage_items = [](const Value&, const json::Array&, const RawBody&) { ::_exit(7); };  // while the first item is saved
        w.run("r1");
        ::_exit(1);
    }
    int status = 0;
    ::waitpid(child, &status, 0);
    CHECK_EQ(WEXITSTATUS(status), 7);
    Watching w(dir);
    CHECK_EQ(w.state.control_list("run_log_open:w").size(), size_t(1));
    const auto old = SourceWork::open(w.records.journal, "r1");
    CHECK_EQ(old->unfinished().size(), size_t(2));  // the page, and the list it was found on
    const auto result = w.run("r2");
    CHECK_EQ(result.items.size(), size_t(2));
    CHECK_EQ(result.receipt.find("run_log")->integer("originals_reused"), int64_t(1));
    int articles = 0;
    for (const auto& [url, count] : w.net.asked) articles += says(url, "/news/") ? count : 0;
    CHECK_EQ(articles, 2);  // of three
    CHECK_EQ(w.net.asked["https://site.test/"], 1);
    CHECK(SourceWork::open(w.records.journal, "r1")->unfinished().empty());
    CHECK(w.state.control_list("run_log_open:w").empty());
    const auto log = read_journal(w.records.journal, "r2");
    CHECK(log.complete());
    CHECK_EQ(std::count_if(log.entries.begin(), log.entries.end(), [](const auto& row) { return row.str("reason") == "saved_original_reused"; }), 1L);
    CHECK(!read_journal(w.records.journal, "r1").complete());
}

TEST(a_run_that_can_no_longer_be_recorded_stops_asking) {
    Watching w(temp_dir());
    w.records.journal = journal_policy([&] {
        auto small = w.records.journal.record;
        small.set("max_records", 3);
        return small;
    }());
    w.records.tables.set("journal", w.records.journal.record);
    const auto result = w.run("r1");
    CHECK(!result.receipt.find("run_log")->find("sealed")->as_bool());
    CHECK_EQ(result.receipt.find("run_log")->str("why"), std::string("it takes no more, since the run log is full"));
    int asked = 0;
    for (const auto& [_, count] : w.net.asked) asked += count;
    CHECK_EQ(asked, 4);  // the fourth answer could not be written down
}

// Run by tests/test_records_python.py: goes on with logs that the Python version began.
TEST(logs_begun_in_python_are_continued) {
    const auto dir = env("GHN_PYTHON_RUNS");
    if (dir.empty()) return;
    for (const auto& entry : std::filesystem::directory_iterator(dir)) {
        const auto id = entry.path().filename().string();
        const auto policy = journal_policy(*json::parse(read_file(entry.path() / "header.json")).find("config")->find("journal"));
        auto log = RunJournal::resume(policy, id);
        const auto* recovery = log->config().find("research_recovery");
        if (recovery && recovery->has("model_reconciliation")) {
            ModelLog models(*log);
            models.call(plan("港口"), [] { return ModelAnswer{"{\"answer\":\"港\"}", 0, ""}; });
            CHECK_THROWS(models.call(plan("lost"), []() -> ModelAnswer { throw std::runtime_error("died"); }));
            const auto seen = observe_unknown_call(read_journal(policy, id), log->size() - 2, std::string(64, 'a'));
            decide_unknown_call(*log, seen, "op-1", "owner", "nothing in the server's log");
            log.reset();
            log = RunJournal::resume(policy, id);
            ModelLog later(*log);
            later.call(plan("港口"), []() -> ModelAnswer { throw std::logic_error("asked again"); });
            later.call(plan("lost"), [] { return ModelAnswer{"second", 0, ""}; });
        }
        if (log->config().has("source_work")) {
            auto work = SourceWork::create(*log);
            const auto request = source_request("https://example.org/a?b=1", {"text/html"});
            work->enqueue({request, source_request("https://example.org/later", {})}, -0.5, log->size());
            const auto id2 = work->begin(request, log->size());
            auto held = Value::object();
            held.set("url", "https://example.org/a?b=1");
            held.set("final_url", "https://example.org/a");
            held.set("status", 200);
            held.set("content_type", "text/html");
            held.set("body", record::pack(std::string("\xff\xfe\0 bytes", 9)));
            work->acquired(id2, held);
            work->processing(id2);
            work->processed(id2, log->size());
        }
        if (log->config().find("scoring") && log->config().find("scoring")->has("run_encoding_recovery")) {
            const auto scope = json::parse(read_file(dir + "/../scope.json"));
            // Reopening below destroys the first journal and its configuration.
            const auto scoring = *log->config().find("scoring");
            FakeEncoder passages(*scoring.find("encoder")), queries(*scoring.find("query_encoder"));
            passages.usage = queries.usage = json::parse("{\"prompt_tokens\":1,\"total_tokens\":1,\"completion_tokens\":0}");
            ai::RunSpend spend;
            const auto vectors = [&]() -> ai::RunVectors { return {ai::read_scoring(scoring), id, log->header_sha256(), *log, spend}; };
            auto encodings = vectors();
            encodings.encode(scope, "intent", queries, {scope.str("goal_text")});
            std::vector<std::string> texts;
            const auto listed = json::parse(read_file(dir + "/../texts.json"));
            for (const auto& text : listed.as_array()) texts.push_back(text.as_string());
            encodings.encode(scope, "source", passages, texts);
            log.reset();
            log = RunJournal::resume(policy, id);
            vectors().encode(scope, "intent", queries, {scope.str("goal_text")});
        }
        if (log->config().find("research_recovery") && log->config().find("research_recovery")->has("query_control")) {
            Searches s;
            s.log = std::move(log);
            s.history = std::make_unique<SearchHistory>(*s.log);
            CHECK_EQ(s.find("ports 港口"), std::string("https://one/1 港口;"));
            s.wire.answer = [](const FakeWire::Call&) { return FakeWire::json("", 500); };
            CHECK_EQ(s.find("nothing", 1), std::string());
        }
        CHECK(!read_journal(policy, id).complete());
    }
}

TEST(every_version_of_a_chosen_address_is_kept_and_a_changed_store_is_refused) {
    const auto dir = temp_dir();
    const auto settings = [&](const std::string& folder, int versions = 5) {
        return "[source_refresh]\nschema = \"ghimera.source-refresh/1\"\ndirectory = \"" + folder + "\"\ncreate_if_missing = true\nurls = [\"https://site.test/\"]\nmax_versions = " +
               std::to_string(versions) + "\nmax_record_bytes = 5000\nmax_store_bytes = 20000\nmax_validator_age_seconds = 86400.0\ndatabase_timeout_seconds = 2\n";
    };
    write_file_atomic(dir + "/versions.toml", settings(dir + "/store", 4));
    double clock = 1796808000.0;
    const std::string start = "schema = \"ghimera.decisions/1\"\n[[decision]]\nid = \"test.versions\"\nsources = [\"outlet_fetch\"]\nhosts = [\"site.test\"]\ndecision = \"collect\"\nrobots = \"obey\"\n";
    struct Site : Transport {
        std::string body = "<a href='/news/1'>One</a>", cache;
        std::vector<decltype(FetchRequest::headers)> asked;
        Response get(const FetchRequest& req) override {
            Response r;
            r.url = r.final_url = req.url;
            r.headers["content-type"] = "text/html";
            r.status = ends_with(req.url, "/robots.txt") ? 404 : 200;
            if (req.url != "https://site.test/") { r.body = "<h1>One</h1><article>text</article>"; return r; }
            asked.push_back(req.headers);
            r.headers["etag"] = "\"" + sha256_hex(body).substr(0, 8) + "\"";
            r.headers["set-cookie"] = "sid=secret";
            if (!cache.empty()) r.headers["cache-control"] = cache;
            for (const auto& [name, value] : req.headers) if (name == "If-None-Match" && value == r.headers["etag"]) r.status = 304;
            if (r.status == 200) r.body = body;
            return r;
        }
        std::string impersonation(const std::string&) const override { return "none"; }
    } net;
    State state(dir + "/state", true);
    Pacer pacer(state, 4, [&] { return clock; }, [&](double s) { clock += s; }, 11, 1e9);
    Decisions decisions;
    decisions.load_toml(start);
    const auto spec = load_spec_toml("schema = \"ghimera.watch/2\"\nwatch_id = \"v\"\ntitle = \"V\"\nrecord_source = \"outlet_fetch\"\nschedule = \"0 * * * *\"\n[[sites]]\nsite_id = \"s\"\n"
                                     "hosts = [\"site.test\"]\nseeds = [{ url = \"https://site.test/\", kind = \"list\" }]\nfollow = ['/news/']\n");
    std::optional<SourceVersions> store;
    const auto run = [&] {
        RunnerOptions options;
        options.egress = "node";
        options.robots = std::make_shared<RobotsCache>();
        options.versions = store ? &*store : nullptr;
        Runner runner(net, state, pacer, decisions, options);
        clock += 3600;
        return runner.run(spec, utc_stamp(clock));
    };
    run();  // read once before the store was asked for
    store.emplace(dir + "/versions.toml", [&] { return clock; });
    run();
    CHECK(net.asked.back().empty());  // so the first version comes whole
    CHECK_EQ(store->versions().size(), size_t(1));
    run();
    CHECK(!net.asked.back().empty());
    CHECK_EQ(store->versions().size(), size_t(1));  // 304
    net.body = "<a href='/news/1'>One</a> and more";
    run();
    net.cache = "no-store";
    net.body = "<p>not to be kept</p>";
    run();
    run();
    auto kept = store->versions();
    CHECK_EQ(kept.size(), size_t(3));
    CHECK_EQ(record::unpack(kept[1].find("page")->str("body")), std::string("<a href='/news/1'>One</a> and more"));
    CHECK_EQ(kept[1].str("previous_sha256"), record::digest(kept[0]));
    CHECK(kept[2].find("page")->is_null());
    CHECK(json::dump(kept[0]).find("secret") == std::string::npos);
    net.cache.clear();
    run();
    net.body = "a fifth";
    const auto full = run();
    CHECK(json::dump(*full.receipt.find("refusals")).find("original_not_kept") != std::string::npos);
    CHECK_EQ(store->versions().size(), size_t(4));

    std::ostringstream out;
    CHECK_EQ(source_versions_command({"--config", dir + "/versions.toml", "--save", dir + "/saved"}, out), 0);
    const auto listed = out.str();
    CHECK_EQ(std::count(listed.begin(), listed.end(), '\n'), 4);
    CHECK_EQ(std::distance(std::filesystem::directory_iterator(dir + "/saved"), std::filesystem::directory_iterator()), 3);
    store.reset();
    write_file_atomic(dir + "/other.toml", settings(dir + "/store", 9));
    CHECK_THROWS(SourceVersions(dir + "/other.toml"));  // other settings than the store was made with
    sqlite3* db = nullptr;
    sqlite3_open((dir + "/store/versions.sqlite").c_str(), &db);
    sqlite3_exec(db, "UPDATE versions SET payload=replace(payload,'site','sitf') WHERE sequence=1", nullptr, nullptr, nullptr);
    sqlite3_close(db);
    CHECK_THROWS(SourceVersions(dir + "/versions.toml").versions());
}
