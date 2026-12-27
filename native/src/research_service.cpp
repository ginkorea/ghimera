#include "delegated_evidence.hpp"
#include "coverage.hpp"
#include "research_service.hpp"
#include "deployment.hpp"

#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <sys/file.h>
#include <sys/prctl.h>
#include <sys/random.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <chrono>
#include <cstring>
#include <filesystem>
#include <set>

#include "credentials.hpp"
#include "model_log.hpp"
#include "record_json.hpp"
#include "record_shapes.hpp"
#include "research.hpp"
#include "research_check.hpp"
#include "research_records.hpp"
#include "result_archive.hpp"
#include "publication_research.hpp"
#include "store_command.hpp"
#include "util.hpp"
#include "url.hpp"

namespace ghn::research {

using ai::fields;
using record::given;
using strict::refuse;

namespace {

using Lock = std::unique_lock<std::recursive_mutex>;

std::set<std::string> scheduled_hosts(const Recipe& recipe) {
    const auto& policy = recipe.research();
    std::set<std::string> hosts;
    if (policy.str("source_policy") == "configured_only")
        for (const auto& host : policy.find("allowed_hosts")->as_array()) hosts.insert(host.as_string());
    return hosts;  // open discovery reserves capacity on every host
}

const std::vector<std::string> kPhases{"queued", "running", "paused", "handoff_pending", "held", "completed", "failed", "cancelled"};
const std::vector<std::string> kHolds{"policy_changed", "recipe_changed", "not_admissible", "attempts_exhausted", "manual_required", "recovery_failed"};

struct ManifestFailure : DatabaseError {
    ManifestFailure() : DatabaseError("research manifest unavailable") {}
};

struct Conflict : std::invalid_argument {  // not now, or not for this job
    using std::invalid_argument::invalid_argument;
};
void need(bool holds, const std::string& why) {
    if (!holds) throw Conflict(why);
}

std::string number_of(const std::string& schema) { return schema.substr(schema.rfind('/') + 1); }
std::string recovery_form(const Value& config) { return given(config, "recovery") ? number_of(config.find("recovery")->str("schema")) : ""; }

// Each form of [recovery] names what a cut-off job may go on from.
void check_recovery(const Value& r) {
    const auto form = number_of(r.str("schema")), where = std::string("research.recovery");
    const auto must = [&](bool holds, const std::string& why) { if (!holds) refuse(where, why); };
    static const std::map<std::string, std::string> boundaries{{"2", "source_completion"}, {"4", "query_return"}, {"5", "source_acquisition"}, {"7", "source_processing"}};
    const auto boundary = boundaries.find(form);
    must(boundary == boundaries.end() ? !given(r, "boundary") : given(r, "boundary") && r.str("boundary") == boundary->second,
         boundary == boundaries.end() ? r.str("schema") + " names no boundary" : r.str("schema") + " needs boundary = \"" + boundary->second + "\"");
    must(given(r, "model_reconciliation") == (form == "3"), "model_reconciliation = \"caller_only\" goes with ghimera.service-recovery/3, and that form with it");
    must(given(r, "permitted_boundaries") == (form == "6"), "permitted_boundaries goes with ghimera.service-recovery/6, and that form with it");
    if (form != "6") return;
    std::set<std::string> named;
    for (const auto& one : r.find("permitted_boundaries")->as_array()) named.insert(one.as_string());
    must(r.str("on_restart") == "hold" && named == std::set<std::string>{"query_return", "source_acquisition"} && r.find("permitted_boundaries")->size() == 2,
         "ghimera.service-recovery/6 holds, and permits query_return and source_acquisition");
}

std::string new_id() {
    unsigned char bytes[16];
    if (::getrandom(bytes, sizeof bytes, 0) != sizeof bytes) throw std::runtime_error("no random numbers for a new job");
    return hex(bytes, sizeof bytes);
}

ApiReply reply(int status, const Value& value) { return {status, record::text(value)}; }
ApiReply trouble(int status, const char* code, const std::string& detail = "") {
    auto out = fields({{"error", code}});
    if (!detail.empty()) out.set("detail", detail);
    return {status, json::dump(out)};
}

}  // namespace

// ── one job as a process ──

Executor own_process(const std::string& program, const std::string& directory, JobOptions options) {
    return [=](const Value& job, const std::string& run_id, const std::function<bool()>& stopped) -> Value {
        const auto file = directory + "/" + run_id + ".job";
        const auto text = record::text(record::read("CommandOptions", job));
        write_file_atomic(file, text, 0600);
        std::vector<std::string> arguments{program, "research", "--job", file, "--max-job-bytes", std::to_string(text.size()), "--source", options.source, "--state", directory + "/work"};
        for (const auto& one : options.decisions) arguments.insert(arguments.end(), {"--decisions", one});
        for (const auto& one : options.test_servers) arguments.insert(arguments.end(), {"--test-server", one});
        if (!options.store.empty()) arguments.insert(arguments.end(), {"--store", options.store});
        if (options.native_only) arguments.push_back("--native-only");
        if (!options.documents.empty()) arguments.insert(arguments.end(), {"--documents", options.documents});
        std::vector<char*> given_out;
        for (auto& one : arguments) given_out.push_back(one.data());
        given_out.push_back(nullptr);
        int ends[2];
        if (::pipe2(ends, O_CLOEXEC)) throw std::runtime_error("cannot make a pipe for a research job");
        Descriptor from(ends[0]), to(ends[1]);
        const Descriptor log(::open((directory + "/" + run_id + ".log").c_str(), O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC | O_NOFOLLOW, 0600));
        if (!log) throw DatabaseError("cannot write the log of a research job");
        const auto parent = ::getpid();
        const auto child = ::fork();
        if (child < 0) throw std::runtime_error("cannot start a process for a research job");
        if (!child) {  // only calls that are safe between fork and exec
            ::prctl(PR_SET_PDEATHSIG, SIGTERM);  // it does not outlive the service
            if (::getppid() != parent || ::dup2(to.get(), STDOUT_FILENO) < 0 || ::dup2(log.get(), STDERR_FILENO) < 0) ::_exit(127);
            ::execv(given_out[0], given_out.data());
            ::_exit(127);
        }
        to.reset();
        std::string said;
        std::optional<double> told;
        for (bool open = true; open;) {
            pollfd wait{from.get(), POLLIN, 0};
            if (::poll(&wait, 1, 100) > 0) {
                char part[4096];
                const auto got = ::read(from.get(), part, sizeof part);
                open = got > 0;
                if (open && said.size() < 1000000) said.append(part, static_cast<size_t>(got));
            }
            if (stopped() && !told) told = now_seconds(), ::kill(child, SIGTERM);
            // It is on the disk up to its last step, so being cut off here is a stop like any other.
            else if (told && now_seconds() > *told + 5) ::kill(child, SIGKILL);
        }
        int status = 0;
        while (::waitpid(child, &status, 0) < 0 && errno == EINTR) {}
        const int code = WIFEXITED(status) ? WEXITSTATUS(status) : -1;
        if (code == 130 || (told && code != 0 && code != 1 && code != 3)) throw Interrupted("the research job was stopped");
        if (code != 0 && code != 1 && code != 3) throw std::runtime_error("the research job ended with code " + std::to_string(code) + "; its reason is in " + run_id + ".log");
        return json::parse(said);
    };
}

// ── the service ──

Recipe RunService::read_base(const Value& command) {
    check_job(command);
    // Bound here for the encoder of the store; each job reads the file itself.
    if (given(command, "bindings_path")) {
        auto bindings = read_credentials(json::parse(bounded_file(command.str("bindings_path"), command.integer("max_input_bytes"))));
        bindings.check();
        const auto& held = bound_credentials();
        if (!held.completions.empty() || !held.encoder.empty() || !held.sources.empty())
            refuse("research.command.bindings_path", "and --credentials cannot both name secrets");
        bind_credentials(std::move(bindings));
    }
    return Recipe::read(toml_to_json(bounded_file(command.str("config_path"), command.integer("max_input_bytes"))));
}

RunService::RunService(const Value& table, JobOptions options, Executor run, ServiceWire* services,
                       std::shared_ptr<Resources> resources, std::shared_ptr<publication::Research> publication)
    : publication_(std::move(publication)), run_(std::move(run)), services_(services) {
    resources_ = std::move(resources);
    source_ = options.source;
    decisions_ = options.decisions;
    config_ = [&] {
        try { return record::read("CollectionServiceConfig", table); }
        catch (const record::RecordError& e) { refuse("research", e.what()); }
    }();
    const auto must = [](bool holds, const std::string& where, const std::string& why) { if (!holds) refuse("research." + where, why); };
    const auto& command = *config_.find("command");
    directory_ = config_.str("directory");
    must((config_.str("schema") == "ghimera.collection-service/2") == given(config_, "recovery"), "recovery", "goes with ghimera.collection-service/2, and that form with it");
    must(directory_.starts_with('/') && directory_ != "/" && directory_.find("..") == std::string::npos, "directory", "is an absolute path of its own");
    must(command.str("schema") == "ghimera.collector-command/2", "command.schema", "is ghimera.collector-command/2, whose runs can pause");
    must(config_.integer("max_active_jobs") <= config_.integer("max_jobs"), "max_active_jobs", "is at most max_jobs");
    if (given(config_, "recovery")) check_recovery(*config_.find("recovery"));
    policy_ = record::digest(config_);
    most_input_ = command.integer("max_input_bytes"), most_result_ = command.integer("max_result_bytes");

    recipe_ = read_base(command);
    if (options.native_only) deployment::research_tools(*recipe_, options.documents);
    recipe_sha256_ = record::digest(recipe_->record);
    base_digest_ = ai::content_digest_of(recipe_->raw);
    must(recipe_->journal && recipe_->section("continuation"), "command.config_path", "the recipe needs [journal] and [continuation]");
    if (const auto form = recovery_form(config_); !form.empty()) {
        const auto& recovery = *config_.find("recovery");
        must(recipe_->section("research_recovery"), "recovery", "the recipe needs [research_recovery]");
        std::vector<std::string> kinds;
        if (given(recovery, "boundary")) kinds.push_back(recovery.str("boundary"));
        if (form == "6") kinds = {"query_return", "source_acquisition"};
        if (form == "3") kinds = {"model_reconciliation"};
        for (const auto& kind : kinds) must(recipe_->recovery(kind == "query_return" ? "query_control" : kind.c_str()), "recovery", "the recipe's [research_recovery] has no " + kind);
    }

    if (given(config_, "corpus")) {
        store_ = corpus::read_corpus_config(*config_.find("corpus"));
        if (options.native_only) deployment::store(*store_);
    } else if (options.native_only && uses_store(*recipe_)) {
        refuse("research.corpus", "the selected research recipe needs a configured store");
    }
    refuse_symlinks(directory_);
    if (::mkdir(directory_.c_str(), 0700) && errno != EEXIST) throw DatabaseError("cannot make " + directory_ + ": " + std::strerror(errno));
    check_private_directory(directory_);
    lock_.reset(::open(directory_.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC));
    if (!lock_ || ::flock(lock_.get(), LOCK_EX | LOCK_NB)) throw DatabaseError("another service is using " + directory_);
    require_unfenced(directory_);
    if (store_) {
        library_ = std::make_unique<corpus::Library>(*store_, [this](const corpus::EmbeddingService& service) { return corpus::connect_encoder(service, services_); });
        library_->corpus.check_ready();
        options.store = directory_ + "/store.settings/corpus.json";
        std::filesystem::create_directory(directory_ + "/store.settings");
        write_file_atomic(options.store, json::dump(store_->record), 0600);
    }
    if (given(config_, "outbox")) outbox_ = std::make_unique<DeliveryOutbox>(read_outbox(*config_.find("outbox"), "research.outbox"));
    if (!run_) run_ = own_process("/proc/self/exe", directory_, options);
    open_jobs();
    for (long long i = 0; i < config_.integer("max_active_jobs"); ++i) workers_.emplace_back([this] { work(); });
}

RunService::~RunService() { stop(); }

// What earlier processes left behind.
void RunService::open_jobs() {
    const Lock lock(mu_);
    for (const auto& entry : std::filesystem::directory_iterator(directory_)) {
        if (entry.path().extension() == ".retired") ++retired_;
        const auto extension = entry.path().extension().string();
        if (extension != ".json" && extension != ".prepared") continue;
        auto job = record::parse("CollectionJob", read_private_file(entry.path().string(), config_.integer("max_manifest_bytes")));
        const auto id = job.str("run_id");
        if (entry.path().filename().string() != id + extension || jobs_.contains(id) ||
            std::filesystem::exists(std::filesystem::symlink_status(directory_ + "/" + id + ".retired")))
            throw std::runtime_error("conflicting research job manifests");
        if (extension == ".prepared") {
            need(job.str("phase") == "queued", "invalid staged research return");
            staged_returns_.insert(id);
        }
        jobs_[id].record = std::move(job);
    }
    if (static_cast<long long>(jobs_.size()) > config_.integer("max_jobs")) refuse("research.max_jobs", "is below the " + std::to_string(jobs_.size()) + " jobs already kept in " + directory_);
    std::vector<std::string> ids;
    for (const auto& [id, _] : jobs_) ids.push_back(id);
    for (const auto& id : ids) {
        auto& held = at(id);
        const auto job = held.record;
        const auto phase = job.str("phase");
        const bool ended = phase == "completed" || phase == "cancelled" || phase == "failed", old = job.str("schema") == "ghimera.collection-job/1";
        const char* other = nullptr;
        if (job.str("policy_sha256") == policy_) {
            if (job.str("recipe_sha256") != recipe_sha256_) other = "recipe_changed";
            else if (resources_ && !ended) held.hosts = scheduled_hosts(*recipe_);
        } else {
            try {
                const auto plan = effective(job);
                if (resources_ && !ended) held.hosts = scheduled_hosts(plan);
            } catch (const std::exception&) { other = "policy_changed"; }
        }
        if (staged_returns_.contains(id)) continue;
        if (other) {
            // The Python service refuses to start here. This one also runs the standing watches, so it holds the job.
            if (!old) change(id, ended ? phase : "held", {{"failure", *job.find("failure")}, {"recovery_hold", other}});
            else if (!ended) change(id, "held", {{"failure", "interrupted"}});
            continue;
        }
        if (phase == "queued" || phase == "handoff_pending") {
            launch(id);
            continue;
        }
        if (phase == "running" || phase == "pausing" || phase == "recovering") change(id, "held", {{"failure", "interrupted"}});
        const auto now = at(id).record;
        const auto hold = now.str("recovery_hold");
        if (now.str("phase") != "held" || now.str("failure") != "interrupted" || !given(config_, "recovery") || hold == "policy_changed" || hold == "recipe_changed" || has_ended(id)) continue;
        if (config_.find("recovery")->str("on_restart") == "adopt_acknowledged" && recovery_form(config_) != "6") recover(id, {});
        else change(id, "held", {{"failure", "interrupted"}, {"recovery_hold", "manual_required"}});
    }
}

RunService::Job& RunService::at(const std::string& run_id) {
    const auto found = jobs_.find(run_id);
    need(found != jobs_.end(), "there is no such run");
    return found->second;
}

void RunService::save(Job& job, Value next) {
    if (storage_hold_) throw ManifestFailure();
    next = record::read("CollectionJob", next);
    const auto text = record::text(next);
    if (static_cast<long long>(text.size()) > config_.integer("max_manifest_bytes")) throw std::invalid_argument("the job's record is over research.max_manifest_bytes");
    try {
        const auto id = next.str("run_id");
        write_file_atomic(directory_ + "/" + id + (staged_returns_.contains(id) ? ".prepared" : ".json"), text, 0600);
    } catch (const std::runtime_error&) {
        // Rename may already have succeeded. Only a restart can establish
        // which manifest is durable. Do not publish a conflicting failure.
        storage_hold_ = true;
        throw ManifestFailure();
    }
    job.record = std::move(next);
    changed_.notify_all();
}

// `more` gives fields a new value; a failure and a hold last only until the next change.
Value RunService::change(const std::string& run_id, const std::string& phase, const std::vector<json::Member>& more) {
    const Lock lock(mu_);
    auto& job = at(run_id);
    auto next = job.record;
    next.set("phase", phase);
    next.set("updated_at", now_seconds());
    next.set("failure", {});
    next.erase("recovery_hold");
    for (const auto& [key, value] : more) next.set(key, value);
    if (given(next, "model_attempt")) next.set("schema", "ghimera.collection-job/4");
    save(job, std::move(next));
    return job.record;
}

void RunService::launch(const std::string& run_id) {
    need(!closing_, "the service is stopping");
    auto& job = at(run_id);
    need(!job.active, "the run is at work already");
    job.active = true;
    job.cancelled = false;
    waiting_.push_back(run_id);
    changed_.notify_all();
}

void RunService::work() {
    for (;;) {
        std::string next;
        Permit permit;
        {
            Lock lock(mu_);
            changed_.wait(lock, [&] { return closing_ || (!storage_hold_ && !waiting_.empty()); });
            if (closing_) return;  // what waits stays queued for the next start
            auto selected = waiting_.begin();
            if (resources_) {
                for (; selected != waiting_.end(); ++selected) {
                    const auto& job = at(*selected);
                    permit = resources_->acquire({"research", source_, job.record.str("recipe_sha256"), job.hosts});
                    if (permit) break;
                }
                if (!permit) {
                    changed_.wait_for(lock, std::chrono::milliseconds(100));
                    continue;
                }
            }
            next = *selected;
            waiting_.erase(selected);
            // A resume that observes "paused" must also see the worker released.
            // rounds and hand_over drop this lock during external work.
            try {
                run(next, lock);
            } catch (const ManifestFailure&) {
                if (!lock) lock.lock();
                storage_hold_ = true;
            }
            at(next).active = false;
            changed_.notify_all();
        }
    }
}

void RunService::run(const std::string& run_id, Lock& lock) {
    try {
        const auto job = at(run_id).record;
        const auto phase = job.str("phase");
        if (phase == "paused" || phase == "cancelled") return;
        if (given(job, "archive")) return hand_over(run_id, lock);
        if (phase != "recovering") change(run_id, "running");
        rounds(run_id, lock);
    } catch (const ManifestFailure&) {
        throw;
    } catch (const Interrupted&) {
        if (!lock) lock.lock();
        if (at(run_id).cancelled) return;
        change(run_id, given(at(run_id).record, "archive") ? "handoff_pending" : "held", {{"failure", "interrupted"}});
    } catch (const std::exception& e) {
        if (!lock) lock.lock();
        const auto job = at(run_id).record;
        if (at(run_id).cancelled) return;
        if (given(job, "archive")) change(run_id, "handoff_pending", {{"failure", "handoff_failed"}});
        else if (job.str("phase") == "recovering") change(run_id, "held", {{"failure", "recovery_failed"}, {"recovery_hold", "recovery_failed"}});
        else change(run_id, "failed", {{"failure", "execution_failed"}});
    }
}

// The next leg of a run as a job file.
Value RunService::next_job(const Value& job) const {
    auto out = *config_.find("command");
    const auto run_id = job.str("run_id");
    if (job.str("policy_sha256") != policy_) out.set("config_path", snapshot_path(run_id));
    out.set("run_id", run_id);
    out.set("output_directory", output(run_id));
    out.erase("request_path");
    if (job.str("phase") != "recovering") {
        const bool more = given(job, "checkpoint");
        if (!more) out.set("request_path", directory_ + "/" + run_id + ".request");
        auto run = fields({{"schema", "ghimera.command-execution/1"}, {"operation", more ? "resume" : "run"}, {"suspend_after_rounds", config_.integer("rounds_per_checkpoint")}});
        if (more) run.set("checkpoint_sha256", job.find("checkpoint")->str("sha256"));
        out.set("execution", run);
        return out;
    }
    const auto boundary = job.str("recovery_boundary");
    const bool attempt = given(job, "model_attempt") && job.find("model_attempt")->str("snapshot_sha256") == job.str("snapshot_sha256");
    static const std::map<std::string, std::pair<const char*, const char*>> forms{{"", {"4", "2"}}, {"source_completion", {"4", "3"}}, {"query_return", {"6", "5"}}, {"source_acquisition", {"8", "6"}}, {"source_processing", {"9", "7"}}};
    const auto form = attempt ? std::pair<const char*, const char*>{"5", "4"} : forms.at(boundary);
    auto run = fields({{"schema", std::string("ghimera.command-execution/") + form.second}, {"operation", "recover"}, {"snapshot_sha256", job.str("snapshot_sha256")}});
    if (!boundary.empty()) run.set("recovery_boundary", boundary);
    if (attempt) run.set("model_attempt", *job.find("model_attempt"));
    out.set("schema", std::string("ghimera.collector-command/") + form.first);
    out.set("execution", run);
    return out;
}

void RunService::rounds(const std::string& run_id, Lock& lock) {
    for (;;) {
        const auto job = at(run_id).record;
        need(unchanged(job), "the recipe changed since the run was taken in");
        const auto next = next_job(job);
        lock.unlock();
        const auto receipt = run_(next, run_id, [&] {
            const Lock guard(mu_);
            return cut_off_ || jobs_.at(run_id).cancelled;
        });
        lock.lock();
        if (receipt.str("schema") != "ghimera.checkpoint-receipt/1") {
            change(run_id, "handoff_pending", {{"archive", receipt}});
            return hand_over(run_id, lock);
        }
        if (at(run_id).cancelled) return;
        const bool rest = at(run_id).record.str("phase") == "pausing";
        // Stopped here, nothing is in doubt, so the next start takes it up. The Python service leaves it paused.
        change(run_id, rest ? "paused" : closing_ ? "queued" : "running", {{"checkpoint", receipt}});
        if (rest || closing_) return;
    }
}

void RunService::hand_over(const std::string& run_id, Lock& lock) {
    const auto most = config_.integer("max_handoff_attempts");
    while (!closing_ && !at(run_id).cancelled) {
        const auto tried = at(run_id).record.integer("handoff_attempts");
        if (tried >= most) return;
        change(run_id, "handoff_pending", {{"handoff_attempts", tried + 1}});
        try {
            return hand_over_once(run_id, lock);
        } catch (const ManifestFailure&) {
            throw;
        } catch (const std::exception&) {
            if (!lock) lock.lock();
            if (at(run_id).cancelled) return;
            change(run_id, "handoff_pending", {{"failure", "handoff_failed"}});
            if (tried + 1 >= most) return;
            changed_.wait_for(lock, std::chrono::duration<double>(config_.find("handoff_retry_seconds")->as_number()), [&] { return closing_ || at(run_id).cancelled; });
        }
    }
}

void RunService::hand_over_once(const std::string& run_id, Lock& lock) {
    const auto job = at(run_id).record;
    lock.unlock();
    const auto held = read_archive(output(run_id), most_result_);
    if (!(held.receipt == *job.find("archive"))) throw std::runtime_error("the sealed output is not the one the job ended with");
    auto kept = given(job, "corpus") ? *job.find("corpus") : Value();
    if (store_ && kept.is_null()) {
        const std::lock_guard one(adding_);
        corpus::Corpus store(*store_);
        kept = store.append(*held.result.find("harvest"), *corpus::connect_encoder(store_->encoder, services_), [&] { const Lock guard(mu_); return cut_off_ || jobs_.at(run_id).cancelled; });
        // On the disk before the queue is asked: the same parcel has to come out again after a crash.
        change(run_id, "handoff_pending", {{"corpus", kept}});
    }
    if (publication_) publication_->handoff(job, request_of(run_id), held.result);
    else if (std::filesystem::exists(directory_ + "/" + run_id + ".publication"))
        throw std::runtime_error("the original publication policy is required");
    std::vector<json::Member> last;
    if (outbox_) {
        const auto result = record::text(held.result);
        const auto parcel = kept.is_null() ? result : "{\"schema\":\"ghimera.persistent-collection/1\",\"result\":" + result + ",\"corpus\":" + record::text(kept) + "}";
        last.emplace_back("delivery_id", outbox_->enqueue(parcel).delivery_id);
    }
    lock.lock();
    if (!at(run_id).cancelled) change(run_id, "completed", last);
}

bool RunService::unchanged(const Value& job) const {
    const auto current = toml_to_json(bounded_file(config_.find("command")->str("config_path"), most_input_));
    if (job.str("policy_sha256") == policy_) return job.str("recipe_sha256") == record::digest(Recipe::read(current).record);
    if (current != recipe_->raw) return false;
    (void)effective(job);
    return true;
}

Value RunService::request_of(const std::string& run_id) const {
    const auto request = record::parse("ResearchRequest", read_private_file(directory_ + "/" + run_id + ".request", most_input_));
    const auto job = inspect(run_id);
    need(!job.is_null(), "unknown research request");
    need(!given(job, "request_sha256") || job.str("request_sha256") == ai::content_digest_of(request), "the job's question changed");
    return request;
}

// A job that was cut off after its result was sealed: only the handing over is left.
bool RunService::has_ended(const std::string& run_id) {
    if (!std::filesystem::exists(output(run_id) + "/receipt.json")) return false;
    try {
        const auto request = request_of(run_id);
        need(unchanged(at(run_id).record), "the recipe changed");
        const auto recipe = effective(at(run_id).record);
        const auto held = finished_output(output(run_id), reservation_of(run_id, recipe, request), most_result_, most_input_);
        check_against_records(recipe, run_id, request, held.result);
        change(run_id, "handoff_pending", {{"archive", held.receipt}});
    } catch (const std::exception&) {
        return false;  // it stays held, with all its files
    }
    launch(run_id);
    return true;
}

Value RunService::submit(const std::string& body) {
    auto request = read_request(*recipe_, json::parse(body));
    need(!request.has("delegation"), "select an approved profile binding");
    return enqueue(request, *recipe_, "");
}

std::string RunService::binding(const std::string& snapshot, const std::string& request) const {
    // The command reads these files again in each child, including on recovery.
    // A change of access must invalidate both the reviewed plan and any queued continuation.
    auto access = sha256_hex(source_);
    try {
        for (const auto& path : decisions_) access += sha256_hex(read_file(path));
        const auto& command = *config_.find("command");
        if (given(command, "bindings_path")) access += sha256_hex(bounded_file(command.str("bindings_path"), most_input_));
    } catch (const std::exception&) {
        throw Conflict("research access settings unavailable");
    }
    return sha256_hex("profile/1:" + policy_ + access + base_digest_ + sha256_hex(snapshot) + sha256_hex(request));
}

Recipe RunService::effective(const Value& job) const {
    if (job.str("policy_sha256") == policy_) return *recipe_;
    const auto id = job.str("run_id");
    const auto snapshot = read_private_file(snapshot_path(id), most_input_);
    const auto request = read_private_file(directory_ + "/" + id + ".request", most_input_);
    need(binding(snapshot, request) == job.str("policy_sha256"), "profile policy, snapshot or request changed");
    std::shared_ptr<const Prepared> match;
    {
        std::lock_guard lock(plans_);
        if (prepared_snapshot_ == snapshot) match = prepared_;
    }
    auto recipe = match ? match->first : Recipe::read(json::parse(snapshot));
    need(record::digest(recipe.record) == job.str("recipe_sha256"), "profile recipe changed");
    return recipe;
}

std::pair<Recipe, Value> RunService::derive(const profiles::Plan& plan, const Recipe& recipe, const std::string& source, long long max_input) {
    need(plan.mode == "research" && plan.spec.record_source == source, "research source differs from service");
    auto raw = recipe.raw;
    const auto& base = recipe.research();
    auto& policy = *raw.find("research");
    const auto& hosts = *plan.research.find("hosts");
    for (const auto& host : hosts.as_array()) {
        const auto& allowed = base.find("allowed_hosts")->as_array();
        need(base.str("source_policy") != "configured_only" || std::find(allowed.begin(), allowed.end(), host) != allowed.end(),
             "profile host outside research.allowed_hosts");
    }
    policy.set("allowed_hosts", hosts);
    policy.set("source_policy", "configured_only");
    for (const auto& [key, limit] : plan.limits.members()) {
        need(limit.as_int() <= base.integer(key), "profile exceeds research." + key);
        policy.set(key, limit);
    }
    policy.set("search_concurrency", std::min(base.integer("search_concurrency"), policy.integer("max_queries_per_round")));
    raw.find("extraction")->set("profiles", *plan.research.find("profiles"));
    need(static_cast<long long>(json::dump(raw).size()) <= max_input, "derived recipe exceeds max_input_bytes");
    auto derived = Recipe::read(raw);
    auto request = read_request(derived, *plan.research.find("request"));
    SourcePolicy scope(derived.research());
    for (const auto& seed : request.find("seeds")->as_array())
        need(scope.accept(seed.as_string()), "research seed outside the approved hosts or ports");
    need(static_cast<long long>(record::text(request).size()) <= max_input, "question exceeds max_input_bytes");
    return {std::move(derived), std::move(request)};
}

std::shared_ptr<const RunService::Prepared> RunService::prepare(const profiles::Plan& plan) const {
    // Derivation depends only on the immutable service recipe and these inputs.
    // Preserve member order because the private snapshot is byte-bound.
    const auto key = json::dump(json::Array{plan.mode, plan.spec.record_source, plan.limits, plan.research});
    {
        std::lock_guard lock(plans_);
        if (prepared_key_ == key) return prepared_;
    }
    auto value = std::make_shared<const Prepared>(derive(plan, *recipe_, source_, most_input_));
    auto snapshot = json::dump(value->first.raw);
    std::lock_guard lock(plans_);
    prepared_key_ = key;
    prepared_snapshot_ = std::move(snapshot);
    prepared_ = value;
    return value;
}

std::string RunService::preview(const profiles::Plan& plan) const {
    const auto held = prepare(plan);
    const auto& [recipe, request] = *held;
    return binding(json::dump(recipe.raw), record::text(request));
}

Value RunService::inspect(const std::string& id) const {
    const Lock lock(mu_);
    if (jobs_.contains(id)) return jobs_.at(id).record;
    if (id.size() != 32 || id.find_first_not_of("0123456789abcdef") != std::string::npos) return {};
    const auto path = directory_ + "/" + id + ".retired";
    if (!std::filesystem::exists(std::filesystem::symlink_status(path))) return {};
    auto job = record::parse("CollectionJob", read_private_file(path, config_.integer("max_manifest_bytes")));
    need(job.str("run_id") == id && job.str("phase") == "completed", "invalid retired research job");
    return job;
}

bool RunService::contains_origin(const std::string& id, const std::string& origin) const {
    const auto job = inspect(id);
    if (origin.empty() || job.str("phase") != "completed") return false;
    const auto held = read_archive(output(id), most_result_);
    if (held.receipt != *job.find("archive")) return false;
    for (const auto& doc : held.result.find("harvest")->find("documents")->as_array())
        if (public_http_origin(doc.str("url")) == origin) return true;
    return false;
}

Value RunService::submit_profile(const profiles::Plan& plan, const std::string& key, const std::string& approved) {
    need(!key.empty(), "missing profile admission key");
    const auto held = prepare(plan);
    return enqueue(held->second, held->first, key, approved);
}

long long RunService::input_room(const profiles::Plan& plan) const {
    const auto held = prepare(plan);
    return most_input_ - static_cast<long long>(record::text(held->second).size());
}

Value RunService::submit_delegated(const profiles::Plan& plan, const std::string& key, const std::string& approved, const Value& evidence) {
    need(!key.empty() && !approved.empty() && preview(plan) == approved, "research policy changed");
    const auto& p = *evidence.find("request");
    need(p.str("caller_revision") == plan.revision && p.str("research_sha256") == approved, "another research authorization");
    const auto consumed = evidence.find("usage")->integer("requests");
    auto bounded = plan;
    auto left = plan.limits.integer("max_pages_per_round") - consumed;
    need(left > 0, "research page budget exhausted");
    bounded.limits.set("max_pages_per_round", left);
    const auto held = prepare(bounded);
    auto request = held->second;
    delegation::verify(evidence, sha256_hex("research:" + key).substr(0, 32), request);
    request.set("delegation", evidence);
    const auto reviewed = binding(json::dump(held->first.raw), record::text(request));
    need(preview(plan) == approved, "research policy changed");
    return enqueue(request, held->first, key, reviewed);
}

Value RunService::enqueue(const Value& request, const Recipe& recipe, const std::string& key, const std::string& approved) {
    need(!request.has("local_documents"), "a caller of the service names no files of this machine");
    const auto text = record::text(request);
    need(static_cast<long long>(text.size()) <= most_input_, "the question is over command.max_input_bytes");
    const Lock lock(mu_);
    need(!closing_, "the service is stopping");
    const auto run_id = key.empty() ? new_id() : sha256_hex("research:" + key).substr(0, 32);
    const auto snapshot = key.empty() ? "" : json::dump(recipe.raw);
    const auto policy = key.empty() ? policy_ : binding(snapshot, text);
    need(approved.empty() || approved == policy, "research access changed since review");
    if (const auto held = inspect(run_id); !held.is_null()) {
        need(!key.empty(), "duplicate run id");
        need(held.str("policy_sha256") == policy && request_of(run_id) == request, "profile admission key conflict");
        return held;
    }
    if (resources_) {
        const auto pressure = resources_->pressure_reason();
        need(pressure.empty(), pressure);
    }
    need(!draining_, "the service is draining");
    if (storage_hold_) throw ManifestFailure();
    const auto occupied = jobs_.size() + reservations_.size() - reservations_.count(run_id);
    need(occupied < static_cast<size_t>(config_.integer("max_jobs")), "research.max_jobs jobs are kept or reserved already");
    static const std::map<std::string, const char*> forms{{"", "1"}, {"1", "2"}, {"3", "2"}, {"2", "3"}, {"4", "5"}, {"5", "6"}, {"6", "7"}, {"7", "8"}};
    const auto form = recovery_form(config_);
    auto job = fields({{"schema", std::string("ghimera.collection-job/") + forms.at(form)}, {"run_id", run_id}, {"policy_sha256", policy}, {"recipe_sha256", record::digest(recipe.record)}, {"phase", "queued"}, {"updated_at", now_seconds()}});
    if (!form.empty()) {
        job.set("request_sha256", ai::content_digest_of(request));
        if (given(*config_.find("recovery"), "boundary")) job.set("recovery_boundary", config_.find("recovery")->str("boundary"));
    }
    if (publication_) {
        try { publication_->reserve(job, request, !key.empty()); }
        catch (const publication::Refusal& e) { need(false, e.what()); }
    }
    // Publish the manifest last. An interrupted admission can reuse only byte-identical inputs.
    auto stage = [&](const std::string& path, const std::string& bytes) {
        if (!key.empty() && std::filesystem::exists(path))
            need(read_private_file(path, most_input_) == bytes, "conflicting pending research admission");
        else write_private_file_once(path, bytes);
    };
    if (!key.empty()) stage(snapshot_path(run_id), snapshot);
    stage(directory_ + "/" + run_id + ".request", text);
    // A worker may start only after the controller commits this exact return.
    // Older collectors ignore the prepared manifest on a rollback.
    const bool delegated = request.has("delegation");
    if (delegated) staged_returns_.insert(run_id);
    auto& held = jobs_[run_id];
    try {
        if (resources_) held.hosts = scheduled_hosts(recipe);
        save(held, job);
    } catch (...) {
        jobs_.erase(run_id);
        staged_returns_.erase(run_id);
        throw;
    }
    reservations_.erase(run_id);
    if (!delegated) launch(run_id);
    return held.record;
}

Value RunService::cancel(const std::string& run_id, Lock& lock) {
    const auto phase = at(run_id).record.str("phase");
    need(phase != "completed" && phase != "cancelled", "the run has ended");
    at(run_id).cancelled = true;
    std::erase(waiting_, run_id);
    changed_.notify_all();
    if (phase == "queued" && at(run_id).active) at(run_id).active = false;
    changed_.wait_for(lock, std::chrono::seconds(15), [&] { return !at(run_id).active; });
    return change(run_id, "cancelled");
}

// Lets a job that was cut off go on, from the last place it was saved at. Its records decide, never the caller's word.
Value RunService::recover(const std::string& run_id, const Value& selector) {
    const Lock lock(mu_);
    const auto job = at(run_id).record;
    need(given(config_, "recovery"), "[research.recovery] is not set");
    need(!closing_ && job.str("phase") == "held" && job.str("failure") == "interrupted" && !given(job, "archive") && !at(run_id).active, "only a run that was cut off and is held can go on");
    const auto held = [&](const char* why) { return change(run_id, "held", {{"failure", "interrupted"}, {"recovery_hold", why}}); };
    if (!unchanged(job)) return held("policy_changed");
    const auto recipe = effective(job);
    const auto& policy = *config_.find("recovery");
    const auto form = recovery_form(config_), wanted = selector.is_null() ? "" : selector.str("schema");
    const bool attempt = wanted == "ghimera.model-attempt/1";
    std::string boundary;
    if (form == "6") {
        need(wanted == "ghimera.service-recovery-request/1" && !given(selector, "snapshot_sha256") && selector.str("boundary") != "source_processing", "say from where: a ghimera.service-recovery-request/1 with a permitted boundary");
        boundary = selector.str("boundary");
    } else if (form == "7") need(selector.is_null() || (wanted == "ghimera.service-recovery-request/2" && selector.str("boundary") == "source_processing" && given(selector, "snapshot_sha256")), "say from where: a ghimera.service-recovery-request/2 with the saved place's digest");
    else need(selector.is_null() || attempt, "this service's recovery takes no selector");
    if (attempt) {
        const auto allowed = granted_attempts(read_journal(*recipe_->journal, run_id).rows());
        need(form == "3" && std::any_of(allowed.begin(), allowed.end(), [&](const Value& one) { return one == selector; }) && (!given(job, "model_attempt") || *job.find("model_attempt") == selector), "that attempt is not one the run's log allows");
    }
    if (has_ended(run_id)) return at(run_id).record;
    if (form == "7" && selector.is_null()) need(policy.str("on_restart") == "adopt_acknowledged", "the run is not finished; name the saved place to go on from");
    if (job.integer("adoption_attempts") >= policy.integer("max_adoption_attempts")) return held("attempts_exhausted");
    std::string place;
    try {
        need(unchanged(job), "the recipe changed");
        const auto request = request_of(run_id);
        const auto saved = last_saved(recipe, run_id);
        need(saved && *saved->record.find("request") == request, "nothing of the run was saved");
        need(!selector.is_object() || !given(selector, "snapshot_sha256") || attempt || selector.str("snapshot_sha256") == saved->sha256, "the run was saved elsewhere since");
        const auto rows = read_journal(*recipe_->journal, run_id).entries;
        ai::MemoryLog log({}, Array(rows.begin(), rows.end()));
        need(ModelLog(log, recipe.record).held().empty(), "a model call of the run has no known outcome");
        ResultArchive::resume(output(run_id), reservation_of(run_id, recipe, request), most_input_);
        place = saved->sha256;
    } catch (const std::exception&) {
        return held("not_admissible");
    }
    std::vector<json::Member> more{{"snapshot_sha256", place}, {"adoption_attempts", job.integer("adoption_attempts") + 1}};
    if (attempt) more.emplace_back("model_attempt", selector);
    if (!boundary.empty()) more.emplace_back("recovery_boundary", boundary);
    const auto taken = change(run_id, "recovering", more);  // counted before it starts
    launch(run_id);
    return taken;
}

// Shows, or lets a person decide about, the one model call whose outcome nobody knows. Nothing is sent.
Value RunService::unknown_call(const std::string& run_id, const std::string& body, bool decide) {
    const auto asked = record::parse(decide ? "ModelReconciliationDecision" : "ModelObservationRequest", body);
    const Lock lock(mu_);
    const auto job = at(run_id).record;
    need(recovery_form(config_) == "3" && !closing_ && job.str("phase") == "held" && job.str("failure") == "interrupted" && !given(job, "archive") && !at(run_id).active && unchanged(job) && job.integer("adoption_attempts") < config_.find("recovery")->integer("max_adoption_attempts"),
         "a model call is decided on for a run that was cut off and is held");
    const auto request = request_of(run_id);
    const auto recipe = effective(job);
    const auto& observed = decide ? *asked.find("observed") : asked;
    const auto saved = last_saved(recipe, run_id);
    need(saved && saved->sha256 == observed.str("snapshot_sha256") && *saved->record.find("request") == request, saved ? "the run was last saved as " + saved->sha256 : "nothing of the run was saved");
    if (!decide) return settle_unknown_call(recipe, run_id, saved->sha256);
    const auto allowed = settle_unknown_call(recipe, run_id, saved->sha256, &asked);
    change(run_id, "held", {{"failure", "interrupted"}, {"recovery_hold", "manual_required"}, {"snapshot_sha256", saved->sha256}, {"model_attempt", allowed}});
    return allowed;
}

Value RunService::search(const std::string& body) {
    const auto asked = record::parse("CorpusSearchRequest", body);
    if (!library_) throw Conflict("[research.corpus] is not set");
    corpus::Question question;
    question.text = asked.str("text");
    question.top_k = asked.integer("top_k");
    for (const auto& one : asked.find("languages")->as_array()) question.languages.push_back(one.as_string());
    const std::lock_guard one(asking_);
    return library_->corpus.search(question, *library_->query_encoder);
}

// ── what the port answers ──

std::optional<ApiReply> RunService::answer(const ApiRequest& request) {
    const auto parts = split(request.target, '/');
    const bool runs = parts.size() >= 2 && parts[1] == "runs", asks = request.target == "/corpus/query";
    if (!runs && !asks) return std::nullopt;
    try {
        return route(request.method, parts, request.body);
    } catch (const DatabaseError&) {
        return trouble(503, "storage_unavailable");
    } catch (const std::filesystem::filesystem_error&) {
        return trouble(503, "storage_unavailable");
    } catch (const Conflict& e) {
        return trouble(409, "operation_refused", e.what());
    } catch (const SpecError& e) {
        return trouble(409, "operation_refused", e.what());
    } catch (const record::RecordError& e) {
        return trouble(409, "operation_refused", e.what());
    } catch (const std::invalid_argument&) {
        return trouble(409, "operation_refused");
    } catch (const JournalError&) {
        return trouble(409, "operation_refused", "the run's records do not allow it");
    } catch (const std::exception&) {
        return trouble(503, "dependency_unavailable");
    }
}

ApiReply RunService::route(const std::string& method, const std::vector<std::string>& parts, const std::string& body) {
    const bool get = method == "GET", post = method == "POST";
    if (parts[1] == "corpus") return post ? reply(200, search(body)) : trouble(404, "unknown_route");
    if (parts.size() == 2) return post ? reply(202, submit(body)) : trouble(404, "unknown_route");
    if (parts.size() > 4) return trouble(404, "unknown_route");
    const auto& run_id = parts[2];
    const auto what = parts.size() == 4 ? parts[3] : "";
    if (post && what == "observe-model-unknown") return reply(200, unknown_call(run_id, body, false));
    if (post && what == "reconcile-model") return reply(200, unknown_call(run_id, body, true));
    Lock lock(mu_);
    if (get && (what.empty() || what == "coverage")) {
        const auto job = inspect(run_id);
        need(!job.is_null(), "there is no such run");
        if (what.empty()) return reply(200, job);
        lock.unlock();
        if (!given(job, "archive")) {
            auto report = Coverage{}.report(job.str("failure") == "interrupted");
            report.set("state", job.str("phase"));
            report.set("observed", false);
            report.set("checkpoint", given(job, "checkpoint"));
            return {200, json::dump(report)};
        }
        const auto held = read_archive(output(run_id), most_result_);
        need(held.receipt == *job.find("archive"), "research archive receipt mismatch");
        auto report = research_coverage(held.result, given(job, "delivery_id"));
        report.set("observed", true);
        report.set("state", job.str("phase"));
        return {200, json::dump(report)};
    }
    if (get && what == "model-attempts") {
        need(unchanged(at(run_id).record), "the run was taken in with another recipe");
        auto out = Value::array();
        for (const auto& one : granted_attempts(read_journal(*recipe_->journal, run_id).rows())) out.push(one);
        return {200, json::dump(out)};
    }
    if (!post) return trouble(404, "unknown_route");
    if (storage_hold_) throw ManifestFailure();
    need(!staged_returns_.contains(run_id), "delegated return awaiting settlement");
    if (what == "recover") {
        Value selector;
        if (!body.empty()) {
            const auto raw = json::parse(body);
            selector = record::read(raw.str("schema") == "ghimera.model-attempt/1" ? "ModelAttemptAuthorization" : "RecoveryBoundaryRequest", raw);
        }
        const auto job = recover(run_id, selector);
        const auto phase = job.str("phase");
        return reply(phase == "recovering" || phase == "handoff_pending" ? 202 : 409, job);
    }
    if (!body.empty()) return trouble(404, "unknown_route");
    const auto phase = at(run_id).record.str("phase");
    if (what == "pause") {
        need(phase == "queued" || phase == "running", "only a run that waits or is at work can pause");
        return reply(202, change(run_id, phase == "queued" ? "paused" : "pausing"));
    }
    if (what == "resume") {
        need(phase == "paused" || phase == "handoff_pending", "only a paused run, or one whose result is not handed over, can resume");
        const auto job = change(run_id, given(at(run_id).record, "archive") ? "handoff_pending" : "queued", {{"handoff_attempts", 0}});
        if (!at(run_id).active) launch(run_id);
        return reply(202, job);
    }
    if (what == "cancel") return reply(200, cancel(run_id, lock));
    return trouble(404, "unknown_route");
}

void RunService::drain(bool enabled) {
    const Lock lock(mu_);
    draining_ = enabled;
}

bool RunService::reserve_return(const std::string& id) {
    const Lock lock(mu_);
    if (storage_hold_ || closing_ || draining_ || jobs_.size() + reservations_.size() >= static_cast<size_t>(config_.integer("max_jobs")))
        return false;
    return reservations_.insert(id).second;
}

void RunService::pending_returns(std::set<std::string> pending) {
    const Lock lock(mu_);
    std::erase_if(pending, [&](const auto& id) { return jobs_.contains(id); });
    reservations_ = std::move(pending);
}

std::set<std::string> RunService::staged_returns() const {
    const Lock lock(mu_);
    return staged_returns_;
}

void RunService::resolve_return(const std::string& id, const Value& decision) {
    const Lock lock(mu_);
    if (!staged_returns_.contains(id) || closing_ || storage_hold_) return;
    const auto& job = at(id).record;
    const auto prefix = directory_ + "/" + id;
    const bool accepted = decision.str("phase") == "accepted";
    try {
        if (accepted) {
            const auto request = request_of(id);
            const auto* evidence = request.find("delegation");
            const auto* receipt = decision.find("return");
            need(receipt && evidence && !receipt->str("sha256").empty() &&
                 receipt->str("sha256") == evidence->str("sha256") &&
                 job.str("policy_sha256") != policy_ && unchanged(job), "unverified research return");
        } else {
            need(decision.str("phase") == "authorization_refused", "unresolved research return");
        }
        need(record::parse("CollectionJob", read_private_file(prefix + ".prepared", config_.integer("max_manifest_bytes"))) == job,
             "staged research manifest changed");
    } catch (const std::exception&) {
        // A missing or changed grant, input or receipt cannot authorize the job.
        return;
    }
    try {
        const auto path = prefix + (accepted ? ".json" : ".refused");
        if (::renameat2(AT_FDCWD, (prefix + ".prepared").c_str(), AT_FDCWD, path.c_str(), RENAME_NOREPLACE))
            throw ManifestFailure();
        sync_directory(directory_);
    } catch (const std::runtime_error&) {
        storage_hold_ = true;
        return;
    }
    staged_returns_.erase(id);
    if (accepted) launch(id);
    else jobs_.erase(id);
}

// Release a scheduler slot only. Keep the immutable manifest, inputs, log,
// journal, result and delivery proof for lookup and admission-key replay.
Value RunService::retire(const std::string& id, bool apply) {
    Lock lock(mu_);
    const auto job = inspect(id);
    need(!job.is_null(), "unknown research run");
    auto report = fields({{"run_id", id}, {"applied", false}, {"retired", !jobs_.contains(id)}});
    if (!jobs_.contains(id)) return report;
    need(!at(id).active && job.str("phase") == "completed" && given(job, "archive") &&
         !given(job, "recovery_hold"), "only completed, settled research can be retired");
    lock.unlock();
    if (publication_) need(publication_->settled(id), "publication not verified");
    else need(!std::filesystem::exists(directory_ + "/" + id + ".publication"), "publication status unavailable");
    if (given(job, "delivery_id"))
        need(outbox_ && outbox_->state(job.str("delivery_id")).acknowledged.has_value(), "delivery not acknowledged");
    const auto held = read_archive(output(id), most_result_);
    need(held.receipt == *job.find("archive"), "research archive receipt mismatch");
    report.set("result_bytes", held.receipt.integer("result_bytes"));
    report.set("action", "retain_evidence_release_slot");
    if (!apply) return report;
    lock.lock();
    need(!closing_ && at(id).record == job && !at(id).active, "research job changed");
    const auto prefix = directory_ + "/" + id;
    need(record::parse("CollectionJob", read_private_file(prefix + ".json", config_.integer("max_manifest_bytes"))) == job,
         "research manifest changed");
    if (::renameat2(AT_FDCWD, (prefix + ".json").c_str(), AT_FDCWD, (prefix + ".retired").c_str(), RENAME_NOREPLACE))
        throw DatabaseError("cannot retire job");
    jobs_.erase(id);
    ++retired_;
    sync_directory(directory_);
    report.set("applied", true);
    report.set("retired", true);
    return report;
}

bool RunService::retired_return(const std::string& id, const Value& receipt) const {
    Lock lock(mu_);
    if (storage_hold_ || jobs_.contains(id)) return false;
    const auto job = inspect(id);
    if (!given(job, "archive") || !given(job, "request_sha256")) return false;
    lock.unlock();
    const auto request = request_of(id);
    const auto* evidence = request.find("delegation");
    return evidence && delegation::summary(*evidence) == receipt &&
           read_archive(output(id), most_result_).receipt == *job.find("archive");
}

Value RunService::health() const {
    const Lock lock(mu_);
    std::map<std::string, long long> phases, holds;
    long long active = 0, archives = 0, checkpoints = 0, attempts = 0, tasks = 0;
    for (const auto& [_, one] : jobs_) {
        const auto phase = one.record.str("phase");
        ++phases[phase];
        ++holds[one.record.str("recovery_hold")];
        active += phase == "running" || phase == "pausing" || phase == "recovering";
        tasks += one.active;
        attempts += one.record.integer("adoption_attempts");
        if (given(one.record, "archive")) archives += one.record.find("archive")->integer("result_bytes");
        if (given(one.record, "checkpoint")) checkpoints += one.record.find("checkpoint")->integer("size_bytes");
    }
    struct statvfs disk{};
    const bool measured = ::statvfs(directory_.c_str(), &disk) == 0;
    auto states = Value::object(), held = Value::object();
    for (const auto& phase : kPhases) states.set(phase, phases[phase]);
    auto out = fields({{"schema", "ghimera.collection-health/1"}, {"policy_sha256", policy_}, {"phase", closing_ ? "stopping" : "running"}, {"jobs", jobs_.size()}, {"active", active}, {"tasks", tasks},
                       {"active_capacity", config_.integer("max_active_jobs")}, {"capacity", config_.integer("max_jobs")}, {"retained_archive_bytes", archives}, {"retained_checkpoint_bytes", checkpoints},
                       {"disk_free_bytes", measured ? Value(static_cast<long long>(disk.f_bavail) * static_cast<long long>(disk.f_frsize)) : Value()}});
    if (given(config_, "recovery")) {
        states.set("recovering", phases["recovering"]);
        for (const auto& hold : kHolds) held.set(hold, holds[hold]);
    }
    out.set("states", states);
    const auto occupied = static_cast<long long>(jobs_.size() + reservations_.size());
    out.set("occupied", occupied);
    out.set("pending_returns", reservations_.size() + staged_returns_.size());
    out.set("awaiting_settlement", staged_returns_.size());
    out.set("retired", retired_);
    const auto free = std::max(0LL, config_.integer("max_jobs") - occupied);
    out.set("available", free);
    double oldest = 0;
    const auto now = now_seconds();
    for (const auto& id : waiting_) {
        const auto* when = jobs_.at(id).record.find("updated_at");
        if (when && when->is_number()) oldest = std::max(oldest, now - when->as_number());
    }
    out.set("oldest_wait_seconds", oldest);
    out.set("storage_hold", storage_hold_);
    out.set("admission", storage_hold_ ? "restore_storage_then_restart" : closing_ ? "stopping" : draining_ ? "draining" : free ? "available" : "research_capacity");
    if (given(config_, "recovery")) out.set("adoption_attempts", attempts), out.set("recovery_holds", held);
    return out;
}

Value RunService::manifest() const { return fields({{"schema", "ghimera.collection-manifest/1"}, {"service", config_}, {"collector", recipe_->record}}); }

void RunService::closing() {
    const Lock lock(mu_);
    closing_ = true;
    changed_.notify_all();
}

void RunService::stop() {
    closing();
    {
        Lock lock(mu_);
        changed_.wait_for(lock, std::chrono::duration<double>(config_.find("shutdown_grace_seconds")->as_number()), [&] {
            return std::none_of(jobs_.begin(), jobs_.end(), [&](const auto& one) { return one.second.active && std::find(waiting_.begin(), waiting_.end(), one.first) == waiting_.end(); });
        });
        cut_off_ = true;
    }
    for (auto& worker : workers_) worker.join();
    workers_.clear();
}

}  // namespace ghn::research
