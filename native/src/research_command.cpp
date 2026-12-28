#include "research_command.hpp"
#include "deployment.hpp"
#include "retained.hpp"

#include <algorithm>
#include <chrono>
#include <climits>
#include <iostream>
#include <filesystem>
#include <map>
#include <ostream>
#include <set>
#include <thread>

#include "credentials.hpp"
#include "model_log.hpp"
#include "pace.hpp"
#include "policy.hpp"
#include "record_json.hpp"
#include "record_shapes.hpp"
#include "research.hpp"
#include "research_check.hpp"
#include "result_archive.hpp"
#include "run_tools.hpp"
#include "source_rules.hpp"
#include "source_work.hpp"
#include "store_command.hpp"
#include "util.hpp"

namespace ghn::research {

using ai::fields;
using record::given;
using strict::refuse;

namespace {

const char* kUsage =
    "ghimera-native research --job FILE --max-job-bytes N --decisions FILE [options]\n"
    "ghimera-native research --check OUTPUT [--with-records [--journal-directory DIR]] [--bindings FILE]\n"
    "  Runs one research question as the job file says and seals the whole result in its output directory:\n"
    "  a question is broken into searches, sites are found and read, and rounds go on until every part is\n"
    "  answered with quotes and a second AI has checked it, or nothing new turns up.\n\n"
    "  --job FILE         a job (chimera.collector-command/1, ghimera.collector-command/2 to /9), TOML or JSON\n"
    "  --job-stdin ID     read a command for this run ID from stdin (up to PIPE_BUF bytes) instead of a file\n"
    "  --max-job-bytes N  the most the job may hold\n"
    "  --decisions FILE   which sites may be read (repeatable)\n"
    "  --source NAME      the record source the decisions name (web_news)\n"
    "  --go-on            take up the job's own run where it was last saved, after a pause, a stop or a crash\n"
    "  --store FILE       the store of kept pages that the recipe begins from or searches, opened to read\n"
    "  --documents FILE   ghimera.native-documents/1: this machine's libraries for PDF, Word and picture files, needed\n"
    "                     with [document_extraction], [visuals], [pdf_transcription] and [local_inputs]\n"
    "  --state DIR        remembers when each site was last asked, for several runs at a time (else beside the output)\n"
    "  --test-server ADDRESS:PORT  your own test server on a private address; then nothing else is contacted (repeatable)\n\n"
    "  --check OUTPUT     works a finished result out again from the pages and the log it carries: its counts, scores,\n"
    "                     copies, names and relations, quotes and claims. OUTPUT is an output directory or a result file.\n"
    "                     --with-records also holds it against the run's own log, originals and graph on this machine.\n"
    "                     Ends with 0 when it is sound, 1 when it is not\n\n"
    "  Ends with 0 when it was answered, 1 when it ended without an answer, 2 when it was refused, 3 when it paused,\n"
    "  130 when it was stopped. The receipt is one line of JSON.\n";

Value table_of(const std::string& text) {
    const auto start = text.find_first_not_of(" \t\r\n");
    return start != std::string::npos && text[start] == '{' ? json::parse(text) : toml_to_json(text);
}

Value pipe_job(const std::string& run, long long most) {
    char bytes[PIPE_BUF + 1];
    std::cin.read(bytes, std::min<long long>(most, PIPE_BUF) + 1);
    const auto count = std::cin.gcount();
    if (std::cin.bad()) throw DatabaseError("cannot read the worker command");
    if (count <= 0 || count > most || count > PIPE_BUF) throw std::invalid_argument("job outside its byte limit");
    auto job = table_of(std::string(bytes, static_cast<size_t>(count)));
    if (job.str("run_id") != run) throw std::invalid_argument("job has a different run ID");
    return job;
}

// Which execution form goes with which command form, and which boundary each one means.
const std::map<std::string, std::set<std::string>> kForms{{"chimera.collector-command/1", {""}}, {"ghimera.collector-command/2", {"1"}}, {"ghimera.collector-command/3", {"", "1"}}, {"ghimera.collector-command/4", {"2", "3"}},
                                                          {"ghimera.collector-command/5", {"4"}}, {"ghimera.collector-command/6", {"5"}}, {"ghimera.collector-command/8", {"6"}},
                                                          {"ghimera.collector-command/9", {"7"}}};
const std::map<std::string, std::string> kBoundaries{{"3", "source_completion"}, {"5", "query_return"}, {"6", "source_acquisition"}, {"7", "source_processing"}};

std::string form_of(const Value* execution) { return execution ? execution->str("schema").substr(execution->str("schema").rfind('/') + 1) : ""; }

}  // namespace

// The whole-run services a recipe names, each with its secret at hand before anything is sent.
void check_credentials(const Recipe& recipe, const std::vector<const ServicePolicy*>& others) {
    std::vector<const ServicePolicy*> used{&recipe.scoring.encoder.http, &recipe.scoring.intent_encoder().http};
    for (const auto* model : {&recipe.models.planner, &recipe.models.analyst, &recipe.models.reviewer, &recipe.models.judge}) used.push_back(&model->http);
    used.insert(used.end(), others.begin(), others.end());
    for (const auto* service : used)
        if (service->credential_missing()) throw std::invalid_argument("a research service credential is missing from the configured bindings");
    std::set<std::string> known;
    for (const auto* model : {&recipe.models.planner, &recipe.models.analyst, &recipe.models.reviewer, &recipe.models.judge}) known.insert(model->http.endpoint);
    for (const auto* service : others) known.insert(service->endpoint);
    for (const auto& [endpoint, _] : bound_credentials().completions)
        if (!known.count(endpoint)) throw std::invalid_argument("the credentials file names a service which the recipe does not use");
    const auto& sessions = recipe.record.find("source_sessions");
    ai::check_sessions_bound(sessions && sessions->is_array() ? ai::read_sessions(*sessions) : std::vector<Value>{});
}

bool uses_store(const Recipe& recipe) {
    const auto* search = recipe.section("search");
    return recipe.reuse || (search && search->str("schema") == "ghimera.corpus-search/1") || (recipe.section("discovery") && json::dump(*recipe.section("discovery")).find("\"ghimera.corpus-search/1\"") != std::string::npos);
}

namespace {
struct Desk {  // the files of a job, read and checked
    Recipe recipe;
    Value request;
    std::optional<Saved> saved;
};

Desk read_job(const Value& job, bool go_on) {
    const auto most = job.integer("max_input_bytes");
    // Before the recipe: its services take the variable bound to their address.
    if (given(job, "bindings_path")) bind_credentials(read_credentials(json::parse(bounded_file(job.str("bindings_path"), most))));
    Desk desk{Recipe::read(table_of(bounded_file(job.str("config_path"), most))), {}, {}};
    const auto& recipe = desk.recipe;
    const auto* run = given(job, "execution") ? job.find("execution") : nullptr;
    const auto how = run ? run->str("operation") : "run", run_id = job.str("run_id");
    if ((how == "run" || how == "resume") && run && !recipe.section("continuation")) refuse("execution", "a run that can be paused needs [continuation] in the recipe");
    if (how != "run" && how != "resume" && !recipe.section("research_recovery")) refuse("execution", how + " needs [research_recovery] in the recipe");
    if (run && given(*run, "recovery_boundary") && !recipe.recovery(run->str("recovery_boundary") == "query_return" ? "query_control" : run->str("recovery_boundary").c_str()))
        refuse("execution.recovery_boundary", "the recipe's [research_recovery] saves no " + run->str("recovery_boundary"));
    if (how == "run") {
        desk.request = read_request(recipe, json::parse(bounded_file(job.str("request_path"), most)));
        if (!go_on) return desk;
        if (!run) refuse("execution", "a job without it keeps no reservation to go on with; use ghimera.collector-command/2");
        desk.saved = last_saved(recipe, run_id);
        return desk;
    }
    desk.saved = how == "resume" ? saved_checkpoint(recipe, run_id) : last_saved(recipe, run_id);
    const auto wanted = run->str(how == "resume" ? "checkpoint_sha256" : "snapshot_sha256");
    if (!desk.saved) throw std::invalid_argument("nothing of the run " + run_id + " was saved");
    if (desk.saved->sha256 != wanted) throw std::invalid_argument("the run was last saved as " + desk.saved->sha256 + ", not " + wanted);
    desk.request = *desk.saved->record.find("request");
    return desk;
}

corpus::EncoderMaker encoders(const CommandWorld& world) {
    return [wire = world.services](const corpus::EmbeddingService& service) { return corpus::connect_encoder(service, wire); };
}

double steady() { return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count(); }

}  // namespace

Value settle_unknown_call(const Recipe& recipe, const std::string& run_id, const std::string& snapshot, const Value* decision) {
    const auto observe = [&] {
        const auto report = read_journal(*recipe.journal, run_id);
        const auto open = unknown_calls(report.rows());
        if (open.size() != 1) throw std::invalid_argument(open.empty() ? "no model call of the run has an unknown outcome" : "several model calls of the run have an unknown outcome; ghimera-native model-calls settles them one by one");
        return observe_unknown_call(report, open.front(), snapshot);
    };
    if (!decision) return observe();
    const auto journal = RunJournal::resume(*recipe.journal, run_id);
    const auto& observed = *decision->find("observed");
    if (observed.str("run_id") != run_id || !(observe() == observed) || decision->str("observed_sha256") != record::digest(observed))
        throw std::invalid_argument("the decision is about another state of the run; observe it again");
    return decide_unknown_call(*journal, observed, decision->str("operation_id"), decision->str("caller"), decision->str("reason")).authorization;
}

void check_job(const Value& job) {
    const auto need = [](bool holds, const std::string& where, const std::string& why) { if (!holds) refuse(where, why); };
    const auto* help = given(job, "human_assistance") ? job.find("human_assistance") : nullptr;
    const bool terminal = help && help->str("schema") == "ghimera.terminal-assistance/1";
    need((job.str("schema") == "ghimera.collector-command/3") == terminal || (help && !terminal), "human_assistance", "at the terminal goes with ghimera.collector-command/3, and that form with it; a directory (ghimera.assistance-directory/1) goes with every form");
    const auto* run = given(job, "execution") ? job.find("execution") : nullptr;
    const auto form = form_of(run), how = run ? run->str("operation") : "run";
    need(kForms.at(job.str("schema")).count(form), "schema", job.str("schema") + " does not go with " + (run ? run->str("schema") : "a job without execution"));
    if (run) {
        static const std::map<std::string, std::set<std::string>> goes{{"1", {"run", "resume"}}, {"4", {"observe_model_unknown", "reconcile_model", "recover"}}};
        const auto known = goes.find(form);
        need(known == goes.end() ? how == "recover" : known->second.count(how), "execution.operation", how + " does not go with " + run->str("schema"));
        const auto boundary = kBoundaries.find(form);
        need(boundary == kBoundaries.end() ? !given(*run, "recovery_boundary") : given(*run, "recovery_boundary") && run->str("recovery_boundary") == boundary->second, "execution.recovery_boundary",
             boundary == kBoundaries.end() ? "does not go with " + run->str("schema") : "is \"" + boundary->second + "\" with " + run->str("schema"));
        need(given(*run, "checkpoint_sha256") == (how == "resume"), "execution.checkpoint_sha256", "goes with resume, and resume with it");
        need(given(*run, "snapshot_sha256") == (how != "run" && how != "resume"), "execution.snapshot_sha256", "names the saved place that recover, observe_model_unknown and reconcile_model are about");
        need(!given(*run, "suspend_after_rounds") || form == "1", "execution.suspend_after_rounds", "goes with run and resume");
        need(given(*run, "model_decision") == (how == "reconcile_model"), "execution.model_decision", "goes with reconcile_model, and reconcile_model with it");
        need(!given(*run, "model_attempt") || (form == "4" && how == "recover"), "execution.model_attempt", "goes with recover in ghimera.command-execution/4");
        need(!given(*run, "model_decision") || run->find("model_decision")->find("observed")->str("snapshot_sha256") == run->str("snapshot_sha256"), "execution.model_decision", "is about another saved place");
    }
    need(given(job, "request_path") == (how == "run"), "request_path", "names the question of a new run; every other operation has it from what was saved");
    for (const char* path : {"config_path", "request_path", "output_directory", "bindings_path", "references_path"})
        need(!given(job, path) || job.str(path).starts_with('/'), path, "is an absolute path");
}

Value run_job(const Value& raw, const JobOptions& options, const std::function<bool()>& cancelled, const CommandWorld& world, std::shared_ptr<corpus::Library> store) {
    const auto job = record::read("CommandOptions", raw);
    check_job(job);
    const auto desk = read_job(job, options.go_on);
    const auto& recipe = desk.recipe;
    const auto most = job.integer("max_input_bytes");
    const auto run_id = job.str("run_id"), out = job.str("output_directory");
    const auto* run = given(job, "execution") ? job.find("execution") : nullptr;
    const auto how = run ? run->str("operation") : "run";
    if (recipe.scoring.by_intent == given(job, "references_path")) refuse("references_path", "goes with [scoring] by pinned vectors (references_sha256), and only with it");
    std::optional<ai::References> references;
    if (given(job, "references_path")) {
        bounded_file(job.str("references_path"), most);
        references.emplace(ai::read_references(job.str("references_path"), recipe.scoring));
    }
    CurlServiceWire wire;
    auto& services = world.services ? *world.services : wire;
    const bool settles = how == "observe_model_unknown" || how == "reconcile_model";
    Decisions decisions;
    for (const auto& path : options.decisions) decisions.load_file(path);
    if (options.decisions.empty() && !settles) throw std::invalid_argument("--decisions FILE says which sites may be read");
    std::unique_ptr<ai::RunTools> tools;
    if (!settles) {
        // Standalone jobs can reserve an output and spend provider units without the API.
        retained::compress(retained::Store::result);
        if (recipe.journal) retained::compress(retained::Store::journal);
        ai::RunTools::Given with{.documents = options.documents, .assistance = {}, .local_documents = {},
                                 .now = world.clock, .connect = world.browser};
        if (given(job, "human_assistance")) with.assistance = *job.find("human_assistance");
        if (desk.request.has("local_documents")) with.local_documents = *desk.request.find("local_documents");
        for (const char* reads : {"document_extraction", "visuals"})
            if (options.documents.empty() && recipe.section(reads)) throw std::invalid_argument(std::string("--documents FILE names the libraries that [") + reads + "] reads with on this machine");
        tools = std::make_unique<ai::RunTools>(recipe.raw, with, services, cancelled);
        tools->files->check(recipe.collect, recipe.scoring);
        if (options.native_only) {
            if (tools->documents) deployment::isolator(tools->documents->settings().bubblewrap);
            if (tools->browser) deployment::browser(tools->browser->policy());
        }
    }
    check_credentials(recipe, tools ? tools->files->services() : std::vector<const ServicePolicy*>{});
    if (!store && uses_store(recipe) && !settles) {
        if (options.store.empty()) throw std::invalid_argument("--store FILE names the store of kept pages that the recipe uses");
        auto config = corpus::load_corpus_config(options.store);
        if (options.native_only) deployment::store(config);
        store = std::make_shared<corpus::Library>(config, encoders(world));
    }

    const auto reservation = reservation_of(run_id, recipe, desk.request);
    // Before any paid work: an output that exists is never written over.
    auto archive = !run ? ResultArchive::create(out, run_id) : how == "run" && !options.go_on ? ResultArchive::reserve(out, reservation, most) : ResultArchive::resume(out, reservation, most);
    if (settles) return settle_unknown_call(recipe, run_id, run->str("snapshot_sha256"), how == "reconcile_model" ? run->find("model_decision") : nullptr);
    if (run && given(*run, "model_attempt")) {
        const auto given_out = granted_attempts(read_journal(*recipe.journal, run_id).rows());
        if (std::none_of(given_out.begin(), given_out.end(), [&](const Value& one) { return one == *run->find("model_attempt"); })) refuse("execution.model_attempt", "is not one that the run's log allows");
    }

    std::unique_ptr<CurlTransport> curl;
    if (!world.net) {
        curl = std::make_unique<CurlTransport>();
        for (const auto& address : options.test_servers) curl->declare_test_server(address);
    }
    const auto sleep = world.sleep ? world.sleep : [](double seconds) { std::this_thread::sleep_for(std::chrono::duration<double>(seconds)); };
    const auto now = world.clock ? world.clock : [] { return now_seconds(); };
    const auto work = options.state.empty() ? out + ".work" : options.state;
    Value result;
    {
        State state(work, true);
        Pacer pacer(state, static_cast<int>(std::min<long long>(64, recipe.record.integer("global_concurrency"))), now, sleep);
        pacer.limit_rate(recipe.record.find("global_requests_per_second")->as_number());
        RunnerOptions how_read;
        how_read.egress = "research";
        how_read.cancelled = cancelled;
        auto settings = ai::page_settings(recipe.raw);
        settings.record_source = options.source;
        settings.extraction_sha256 = record::digest(*recipe.record.find("extraction"));
        if (recipe.journal) settings.max_row_bytes = recipe.journal->max_record_bytes;
        if (std::ranges::any_of(settings.readers, [](const auto& reader) { return reader.second.dynamic.has_value(); }))
            how_read.page_namespace = "research:" + sha256_hex(out + "\n" + run_id);
        tools->give(how_read, settings);
        ai::RunnerPages pages(world.net ? *world.net : *curl, state, pacer, decisions, how_read, std::move(settings));
        tools->files->over(pages);
        World with{*tools->files, services, state};
        with.files = &*tools->files;
        with.store = store;
        with.references = std::move(references);
        with.clock = world.clock ? world.clock : steady;
        with.now = now;
        with.sleep = sleep;
        with.cancelled = cancelled;
        ResearchRun research(recipe, std::move(with));
        const auto rounds = run && given(*run, "suspend_after_rounds") ? run->integer("suspend_after_rounds") : 0;
        try {
            result = desk.saved ? research.go_on(*desk.saved, run_id, rounds) : options.go_on ? research.begin_again(desk.request, run_id, rounds) : research.run(desk.request, run_id, rounds);
        } catch (const Paused& paused) {
            return paused.receipt;
        }
    }
    auto receipt = archive.write(result, job.integer("max_result_bytes"));
    if (options.state.empty()) std::filesystem::remove_all(work);
    // Sealed first: a run that was paid for is kept, sound or not.
    check_result(result);
    return receipt;
}

StoreJob run_store_job(const Value& raw, const JobOptions& options, const std::function<bool()>& cancelled, const CommandWorld& world) {
    const auto job = record::read("CorpusCommandOptions", raw);
    const auto &command = *job.find("command"), &binding = *job.find("corpus");
    const auto need = [](bool holds, const std::string& where, const std::string& why) { if (!holds) refuse(where, why); };
    check_job(command);
    const auto* run = given(command, "execution") ? command.find("execution") : nullptr;
    const auto how = run ? run->str("operation") : "";
    const bool create = binding.str("mode") == "create", append = binding.find("append_result")->as_bool(), hand_over = job.str("action") == "handoff";
    need(how == "run" || how == "resume" || how == "recover", "command.execution", "a job with a store runs, resumes or recovers");
    need(binding.str("config_path").starts_with('/'), "corpus.config_path", "is an absolute path");
    need(create != (given(binding, "corpus_id") && given(binding, "generation")) && !(create && (given(binding, "corpus_id") || given(binding, "generation"))), "corpus", "open names the store's corpus_id and generation, create neither");
    need(!create || (append && !hand_over && how == "run" && !options.go_on), "corpus.mode", "create goes with a new run whose result is added");
    need(!hand_over || (!create && append && how == "run"), "action", "handoff adds the finished run of the job's own request to an open store");

    const auto most = command.integer("max_input_bytes");
    if (given(command, "bindings_path")) bind_credentials(read_credentials(json::parse(bounded_file(command.str("bindings_path"), most))));
    const auto text = bounded_file(binding.str("config_path"), most);
    if (sha256_hex(text) != binding.str("config_sha256")) throw std::invalid_argument("the store's settings file is not the one the job names (config_sha256)");
    const auto recipe = Recipe::read(table_of(bounded_file(command.str("config_path"), most)));
    if (!recipe.journal) refuse("journal", "is needed for a job with a store");
    const bool uses = uses_store(recipe);
    need(!create || !uses, "corpus.mode", "a new store holds nothing for the recipe to search or begin from");
    const auto make = encoders(world);
    const auto config = corpus::read_corpus_config(table_of(text));
    if (options.native_only) deployment::store(config);
    if (create) corpus::Corpus(config, true);
    const auto store = std::make_shared<corpus::Library>(config, make);
    store->corpus.check_ready();
    if (!create && (store->corpus.id() != binding.str("corpus_id") || store->corpus.generation() != binding.integer("generation")))
        throw std::invalid_argument("the store is " + store->corpus.id() + " at generation " + std::to_string(store->corpus.generation()) + ", not the one the job names");

    Value receipt, result;
    if (hand_over) {
        const auto request = read_request(recipe, json::parse(bounded_file(command.str("request_path"), most)));
        auto sealed = finished_output(command.str("output_directory"), reservation_of(command.str("run_id"), recipe, request), command.integer("max_result_bytes"), most);
        check_against_records(recipe, command.str("run_id"), request, sealed.result);
        receipt = std::move(sealed.receipt);
        result = std::move(sealed.result);
    } else {
        receipt = run_job(command, options, cancelled, world, uses ? store : nullptr);
        if (append && receipt.str("schema") == "chimera.research-archive/1") result = read_archive(command.str("output_directory"), command.integer("max_result_bytes")).result;
    }
    auto out = fields({{"schema", "ghimera.corpus-command-result/1"}, {"command", receipt}, {"corpus_config", config.record}, {"config_sha256", binding.str("config_sha256")}, {"corpus_id", store->corpus.id()},
                       {"generation", store->corpus.generation()}, {"handoff", append ? "pending" : "not_requested"}});
    std::string problem;
    if (!result.is_null()) {
        const auto failed = [&](const char* category, const std::exception& e) { out.set("handoff", "failed"), out.set("failure", fields({{"category", category}})), problem = e.what(); };
        try {
            const auto added = store->corpus.append(*result.find("harvest"), *make(config.encoder), cancelled);
            out.set("generation", added.integer("generation"));
            out.set("handoff", "complete");
            out.set("appended", added);
        } catch (const DatabaseError& e) {  // the run is finished and sealed; only this step is tried again
            failed("io", e);
        } catch (const std::exception& e) {
            failed("invalid", e);
        }
    }
    return {record::read("CorpusCommandResult", out), problem};
}

namespace {

int check_output(const std::string& path, bool with_records, const std::string& journal, std::ostream& out, std::ostream& err) {
    constexpr long long kMost = 1LL << 32;
    const bool whole = std::filesystem::is_directory(path);
    try {
        const auto full = std::filesystem::absolute(path).lexically_normal().string();
        const auto result = whole ? read_archive(full.ends_with('/') ? full.substr(0, full.size() - 1) : full, kMost).result : record::parse("ResearchResult", bounded_file(full, kMost));
        const auto& harvest = *result.find("harvest");
        if (with_records) {
            if (!whole) throw std::invalid_argument("--with-records needs the output directory, whose receipt names the run");
            auto recipe = Recipe::of_record(*harvest.find("receipt")->find("effective_config"));
            // Relocate the reader only. The sealed recipe and header remain unchanged.
            if (!journal.empty() && recipe.journal) {
                check_private_directory(journal);
                recipe.journal->directory = journal;
            }
            const auto& goal = *harvest.find("goal");
            check_against_records(recipe, read_archive(full, kMost).receipt.str("run_id"), fields({{"intent", goal.str("text")}, {"seeds", *goal.find("seeds")}}), result);
        } else check_result(result);
        out << "sound: " << result.str("status") << " (" << result.str("stop_reason") << "), " << harvest.find("documents")->size() << " pages, " << harvest.find("ledger")->size() << " steps\n";
        return 0;
    } catch (const std::filesystem::filesystem_error& e) {
        err << "command_io_failed\n" << e.what() << "\n";
        return 2;
    } catch (const DatabaseError& e) {
        err << "command_io_failed\n" << e.what() << "\n";
        return 2;
    } catch (const std::exception& e) {
        out << "not sound: " << e.what() << "\n";
        return 1;
    }
}

}  // namespace

int research_command(const std::vector<std::string>& arguments, std::ostream& out, std::ostream& err, const std::function<bool()>& cancelled, const CommandWorld& world) {
    std::string file, output, bindings, journal, stream_run;
    long long most = 0;
    bool with_records = false;
    JobOptions options;
    try {
        for (size_t i = 0; i < arguments.size(); ++i) {
            const auto& a = arguments[i];
            const auto next = [&]() -> const std::string& {
                if (i + 1 >= arguments.size()) throw std::invalid_argument(a + " needs a value");
                return arguments[++i];
            };
            if (a == "--help" || a == "-h") { out << kUsage; return 0; }
            else if (a == "--check") output = next();
            else if (a == "--bindings") bindings = next();
            else if (a == "--journal-directory") journal = next();
            else if (a == "--with-records") with_records = true;
            else if (a == "--job") file = next();
            else if (a == "--job-stdin") {
                stream_run = next();
                if (!valid_run_id(stream_run)) throw std::invalid_argument("--job-stdin needs a valid run ID");
            }
            else if (a == "--max-job-bytes") {
                const auto& value = next();
                if (value.empty() || value.size() > 12 || value.find_first_not_of("0123456789") != std::string::npos) throw std::invalid_argument("--max-job-bytes is a whole number above 0");
                most = std::stoll(value);
            }
            else if (a == "--decisions") options.decisions.push_back(next());
            else if (a == "--source") options.source = next();
            else if (a == "--store") options.store = next();
            else if (a == "--state") options.state = next();
            else if (a == "--documents") options.documents = next();
            else if (a == "--native-only") options.native_only = true;
            else if (a == "--go-on") options.go_on = true;
            else if (a == "--test-server") options.test_servers.push_back(next());
            else throw std::invalid_argument("unknown option " + a);
        }
        if (!stream_run.empty() && (!file.empty() || !output.empty()))
            throw std::invalid_argument("--job-stdin cannot be combined with --job or --check");
        if (!journal.empty() && (!with_records || output.empty() || !file.empty() || journal.front() != '/'))
            throw std::invalid_argument("--journal-directory requires --check --with-records and an absolute directory");
        if (!output.empty() && file.empty()) {
            if (!bindings.empty()) bind_credentials(read_credentials(json::parse(bounded_file(bindings, 1048576))));
            return check_output(output, with_records, journal, out, err);
        }
        if (!bindings.empty()) throw std::invalid_argument("--bindings requires --check");
        if ((file.empty() && stream_run.empty()) || !most || !output.empty() || with_records) throw std::invalid_argument("--job and --max-job-bytes are needed");
    } catch (const std::invalid_argument& e) {
        err << "command_arguments_invalid\n" << e.what() << "\n" << kUsage;
        return 2;
    }
    // The first line is the Python version's word for it, the second says what to change.
    const auto refused = [&](const std::string& word, const std::exception& e) { err << word << "\n" << e.what() << "\n"; return 2; };
    try {
        const auto job = stream_run.empty() ? table_of(bounded_file(file, most)) : pipe_job(stream_run, most);
        Value receipt;
        if (job.str("schema") == "ghimera.collector-command/7") {
            const auto [whole, problem] = run_store_job(job, options, cancelled, world);
            out << record::text(whole) << std::endl;
            if (!problem.empty()) {
                err << "command_handoff_failed\n" << problem << "\n";
                return 2;
            }
            receipt = *whole.find("command");
        } else {
            receipt = run_job(job, options, cancelled, world);
            out << record::text(receipt) << std::endl;
        }
        const auto kind = receipt.str("schema");
        if (kind == "ghimera.checkpoint-receipt/1") return 3;
        return kind != "chimera.research-archive/1" || receipt.str("status") == "answered" ? 0 : 1;
    } catch (const Interrupted& e) {
        refused("command_interrupted", e);
        return 130;
    } catch (const SourceWorkError& e) {
        return refused("command_source_work_failed", e);
    } catch (const AiError& e) {
        return refused("command_refused:" + e.code, e);
    } catch (const DatabaseError& e) {
        return refused("command_io_failed", e);
    } catch (const std::filesystem::filesystem_error& e) {
        return refused("command_io_failed", e);
    } catch (const std::exception& e) {
        return refused("command_input_invalid", e);
    }
}

}  // namespace ghn::research
