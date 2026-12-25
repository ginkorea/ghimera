#include "records_command.hpp"

#include <algorithm>
#include <map>
#include <optional>

#include "browser_records.hpp"
#include "model_log.hpp"
#include "record_shapes.hpp"
#include "run_log.hpp"
#include "source_work.hpp"
#include "spec.hpp"
#include "util.hpp"

namespace ghn {

using json::Value;

namespace {

const char* kUsage =
    "ghimera-native run-log --records FILE --run-id ID\n"
    "    checks a run's log. Ends with 0 for a sealed run, 1 for one that was not sealed, 2 when the log does not hold together\n"
    "ghimera-native originals --records FILE --run-id ID\n"
    "    counts the pages the run kept, and those it did not finish\n"
    "ghimera-native model-calls --records FILE --run-id ID [--observe ROW [--snapshot SHA256]]\n"
    "    lists the model calls with an unknown outcome, or shows all that is known of one\n"
    "ghimera-native model-calls --records FILE --run-id ID --give-up ROW --observed SHA256 --operation-id ID --caller NAME --reason TEXT [--snapshot SHA256]\n"
    "    gives that call up and allows one new attempt, which is charged again. SHA256 is what --observe printed. Nothing is sent\n"
    "The encoder calls of a store of kept pages: ghimera-native store lost, store decide\n";

void say(std::ostream& out, const Value& value) { out << record::text(value) << "\n"; }

Value call_line(const Value& row, const Value* ack) {
    const auto& intent = *row.find("model_intent");
    auto line = Value::object();
    line.set("row", row.integer("sequence"));
    line.set("phase", intent.str("phase"));
    line.set("model", row.find("model")->str("model_id"));
    line.set("input_sha256", intent.str("input_sha256"));
    line.set("input_bytes", intent.integer("input_bytes"));
    line.set("ended", ack ? ack->str("outcome") : "no answer was written down");
    return line;
}

}  // namespace

int records_command(const std::string& command, const std::vector<std::string>& arguments, std::ostream& out, std::ostream& err) {
    std::map<std::string, std::string> given;
    for (size_t i = 0; i < arguments.size(); i += 2) {
        static const std::vector<std::string> run{"--records", "--run-id"}, decide{"--observe", "--give-up", "--observed", "--caller", "--reason", "--operation-id", "--snapshot"};
        const auto& name = arguments[i];
        const auto in = [&](const auto& names) { return std::find(names.begin(), names.end(), name) != names.end(); };
        const bool known = in(run) || (command == "model-calls" && in(decide));
        if (!known || i + 1 == arguments.size() || !given.emplace(name, arguments[i + 1]).second) {
            err << kUsage;
            return 2;
        }
    }
    const auto need = [&](const char* name) -> const std::string& {
        const auto found = given.find(name);
        if (found == given.end()) throw std::invalid_argument(std::string(name) + " is missing\n" + kUsage);
        return found->second;
    };
    const auto row_of = [&](const char* name) {
        const auto& text = need(name);
        if (text.empty() || text.size() > 12 || text.find_first_not_of("0123456789") != std::string::npos) throw std::invalid_argument(std::string(name) + " is a row number");
        return std::stoll(text);
    };
    const auto observed = [&](const Value& state) {
        if (record::digest(state) != need("--observed")) throw std::invalid_argument("the call is not as it was observed; run --observe again and look at it");
    };
    try {
        const auto policy = load_records_file(need("--records"));
        const auto& run_id = need("--run-id");
        if (command == "run-log") {
            const auto report = read_journal(policy.journal, run_id);
            browser::check_rows(*report.header.find("config"), report.rows());
            out << "run_id=" << run_id << " state=" << (report.complete() ? "complete" : "unsealed") << " rows=" << report.entries.size()
                << " incomplete_tail=" << (report.incomplete_tail ? "true" : "false")
                << " stop_reason=" << (report.complete() ? report.summary.find("receipt")->str("stop_reason") : "unsealed") << "\n";
            return report.complete() ? 0 : 1;
        }
        if (command == "originals") {
            const auto report = SourceWork::open(policy.journal, run_id)->report();
            out << "run_id=" << run_id << " operations=" << report.operations << " writer_active=" << (report.writer_active ? "True" : "False")
                << " unresolved=" << report.unresolved.size();
            if (report.frontier) out << " queued=" << report.queued;
            if (report.local_queued) out << " local_queued=" << report.local_queued;
            out << "\n";
            return 0;
        }
        const auto snapshot = given.contains("--snapshot") ? given["--snapshot"] : std::string();
        if (given.contains("--give-up")) {
            const auto row = row_of("--give-up");
            const auto journal = RunJournal::resume(policy.journal, run_id);  // no other process may be writing
            const auto state = observe_unknown_call(read_journal(policy.journal, run_id), row, snapshot);
            observed(state);
            say(out, decide_unknown_call(*journal, state, need("--operation-id"), need("--caller"), need("--reason")).authorization);
            return 0;
        }
        const auto report = read_journal(policy.journal, run_id);
        if (given.contains("--observe")) {
            const auto state = observe_unknown_call(report, row_of("--observe"), snapshot);
            say(out, state);
            out << "observed " << record::digest(state) << "\n";
            return 0;
        }
        const auto rows = report.rows();
        for (const auto place : unknown_calls(rows)) {
            const Value* ack = nullptr;
            for (const auto* row : rows)
                if (const auto* one = row->find("model_ack"); one && one->integer("intent_sequence") == place) ack = one;
            say(out, call_line(*rows[static_cast<size_t>(place)], ack));
        }
        for (const auto& attempt : granted_attempts(rows)) say(out, attempt);
        return 0;
    } catch (const std::exception& e) {
        err << command << ": " << e.what() << "\n";
        return 2;
    }
}

}  // namespace ghn
