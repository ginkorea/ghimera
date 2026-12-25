#include "question.hpp"

#include <fcntl.h>
#include <sys/file.h>
#include <unistd.h>

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <memory>
#include <ostream>
#include <thread>

#include "ai_client.hpp"
#include "credentials.hpp"
#include "docx.hpp"
#include "fetch.hpp"
#include "html.hpp"
#include "pace.hpp"
#include "policy.hpp"
#include "page_record.hpp"
#include "question_documents.hpp"
#include "record_json.hpp"
#include "refusals.hpp"
#include "run_tools.hpp"
#include "run_vectors.hpp"
#include "source_rules.hpp"
#include "spec.hpp"
#include "state.hpp"
#include "strict.hpp"
#include "url.hpp"
#include "util.hpp"

namespace ghn::ai {

using strict::refuse;

namespace {

const char* kUsage =
    "ghimera-native question FILE --question TEXT --start URL --decisions FILE --out DIR [options]\n"
    "  Collects pages that help answer a question: follows the most promising links from the start\n"
    "  pages, has the AI judge named in FILE read each page, and keeps pages and log in DIR.\n"
    "  The same call again goes on with a run that was stopped.\n\n"
    "  FILE               a ghimera recipe (chimera.config/1) with [models], [scoring] and the run's limits\n"
    "  --start URL        a page to start from (repeat it); its host may be read\n"
    "  --host NAME        another host whose pages may be read (repeatable; besides research.allowed_hosts)\n"
    "  --depth N          links followed from a start page (research.max_depth, else 1)\n"
    "  --decisions FILE   which sites may be read (repeatable)\n"
    "  --source NAME      the record source the decisions name (web_news)\n"
    "  --references FILE  the pinned vectors, when [scoring] has references_sha256\n"
    "  --documents FILE   ghimera.native-documents/1: reads PDF and Word files, and serves [visuals], [pdf_transcription] and [local_inputs]\n"
    "  --local-documents FILE  ghimera.local-documents/1: [[document]] tables (path, sha256, content_type) of your own files to start from\n"
    "  --credentials FILE chimera.command-credentials/1: the variables that hold the headers of [[source_sessions]]\n"
    "  --assistance FILE  [human_assistance]: how you are asked to deal with a login or a check in the browser of [human_browser]\n"
    "  --test-server ADDRESS:PORT  your own test server on a private address; then nothing else is contacted (repeatable)\n";

json::Value page_record(const KeptPage& page) {
    json::Array links;
    for (const auto& link : page.links) links.push_back(fields({{"url", link.url}, {"anchor", link.anchor}}));
    return fields({{"schema", "ghimera.kept-page/1"}, {"url", page.url}, {"sha256", page.sha256}, {"title", page.title}, {"text", page.text}, {"language", page.language},
                   {"canonical_url", page.canonical_url ? json::Value(*page.canonical_url) : json::Value()}, {"links", links}, {"parsed_as", page.parsed_as}, {"parse", page.parse},
                   {"verdict", page.reading.json()}, {"duplicate_urls", strings(page.duplicate_urls)}, {"about", page.about}});
}

KeptPage page_from(const std::string& path) {
    const auto held = json::parse(read_file(path + ".json"));
    KeptPage page;
    page.raw = read_file(path + ".raw");
    page.url = held.str("url");
    page.sha256 = held.str("sha256");
    if (sha256_hex(page.raw) != page.sha256) throw std::runtime_error(path + ".raw is not the page that was kept");
    page.title = held.str("title");
    page.text = held.str("text");
    page.language = held.str("language");
    if (!held.find("canonical_url")->is_null()) page.canonical_url = held.str("canonical_url");
    for (const auto& link : held.find("links")->as_array()) page.links.push_back({link.str("url"), link.str("anchor"), 0});
    page.parsed_as = held.str("parsed_as");
    page.parse = *held.find("parse");
    page.reading = PageReading::from(*held.find("verdict"));
    if (const auto* call = held.find("verdict")->find("model_call")) page.reading.call = *call;
    for (const auto& url : held.find("duplicate_urls")->as_array()) page.duplicate_urls.push_back(url.as_string());
    if (const auto* about = held.find("about")) page.about = *about;
    take_about(page);
    return page;
}

class Descriptor {
public:
    explicit Descriptor(int fd) : fd_(fd) {}
    ~Descriptor() { if (fd_ >= 0) ::close(fd_); }
    Descriptor(const Descriptor&) = delete;
    Descriptor& operator=(const Descriptor&) = delete;
    operator int() const { return fd_; }

private:
    int fd_;
};

// The run's folder: run.json (what was asked), ledger.jsonl (every step, on the disk before it counts),
// pages/, unread/ (bytes of pages without text), state.json (where to go on) and receipt.json (the end).
class Folder {
public:
    explicit Folder(const std::string& path) : path_(path), lock_(open_lock(path)) {
        if (::flock(lock_, LOCK_EX | LOCK_NB)) throw std::runtime_error("another run is using " + path);
    }
    bool has(const std::string& name) const { return std::filesystem::exists(path_ + "/" + name); }
    std::string at(const std::string& name) const { return path_ + "/" + name; }
    void write(const std::string& name, const json::Value& value) const { write_file_atomic(at(name), json::dump(value) + "\n"); }

    // The rows so far. A last line that a crash cut off never counted, so it goes.
    json::Array rows() const {
        json::Array out;
        if (!has("ledger.jsonl")) return out;
        const auto text = read_file(at("ledger.jsonl"));
        size_t start = 0;
        for (size_t end; (end = text.find('\n', start)) != std::string::npos; start = end + 1) out.push_back(json::parse(text.substr(start, end - start)));
        if (start < text.size()) std::filesystem::resize_file(at("ledger.jsonl"), start);
        return out;
    }
    void open_log() { log_ = std::make_unique<Descriptor>(::open(at("ledger.jsonl").c_str(), O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0600)); }
    void append(const json::Value& row) const {
        const auto line = record_json(row) + "\n";
        for (size_t sent = 0; sent < line.size();) {
            const auto n = ::write(*log_, line.data() + sent, line.size() - sent);
            if (n <= 0) throw AiError("ledger_sink_failed", "the run's log could not be written");
            sent += static_cast<size_t>(n);
        }
        if (::fdatasync(*log_)) throw AiError("ledger_sink_failed", "the run's log could not be written");
    }
    void keep(const KeptPage& page) const {
        write_file_atomic(at("pages/" + page.sha256 + ".raw"), page.raw);
        write("pages/" + page.sha256 + ".json", page_record(page));
    }

private:
    static int open_lock(const std::string& path) {
        for (const char* part : {"", "/pages", "/unread"}) {
            std::filesystem::create_directories(path + part);
            std::filesystem::permissions(path + part, std::filesystem::perms::owner_all);
        }
        const int fd = ::open((path + "/lock").c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0600);
        if (fd < 0) throw std::runtime_error("cannot write in " + path);
        return fd;
    }
    std::string path_;
    Descriptor lock_;
    std::unique_ptr<Descriptor> log_;
};

struct Recipe {
    json::Value raw;
    CollectRules rules;
    ModelBindings models;
    std::optional<ScoringRules> scoring;
    RunnerPages::Settings pages;
    Scope scope;
    std::optional<long long> max_depth, pages_per_round;
    long long saturation_rounds = 2;
    bool types_named = false;
    std::vector<std::string> unused;  // settings for other parts of the program
};

Recipe read_recipe(const std::string& path) {
    Recipe r;
    r.raw = toml_to_json(read_file(path));
    refuse_removed_settings(r.raw);
    strict::Model m(r.raw, "");
    m.literal("schema", "", {"chimera.config/1"}, true);
    r.rules = read_collect(m);
    if (!m.get("models")) refuse("models", "is required: it names the server and model that read the pages");
    r.models = read_model_bindings(*m.get("models"));
    if (const auto* raw = m.get("scoring")) r.scoring = read_scoring(*raw);
    check_together(r.rules, r.models.judge, r.scoring);
    r.scope.content_types = {"text/html", "application/xhtml+xml"};
    bool distinct = true;
    if (const auto* raw = m.get("research")) {
        strict::Model research(*raw, "research");  // its other settings are the question loop's
        r.scope.allowed_hosts = research.strs("allowed_hosts");
        if (research.get("content_types")) { r.scope.content_types = research.strs("content_types"); r.types_named = true; }
        if (research.get("allowed_ports")) r.scope.allowed_ports = research.ints("allowed_ports", {});
        if (research.get("max_depth")) r.max_depth = research.integer("max_depth", 0, 0);
        if (research.get("max_pages_per_round")) r.pages_per_round = research.integer("max_pages_per_round", 0, 1);
        if (research.get("saturation_rounds")) r.saturation_rounds = research.integer("saturation_rounds", 0, 1);
        distinct = research.boolean("require_distinct_reviewer", true);
    }
    if (distinct) r.models.require_distinct_reviewer();
    m.get("extraction");
    for (const char* read : {"per_host_delay_seconds", "request_timeout_seconds", "impersonation_profile", "http", "retry_budget", "user_agent", "cadence", "transport", "source_feeds", "source_sessions"}) m.get(read);
    r.pages = page_settings(r.raw);
    for (const char* other :
         {"per_host_concurrency", "global_concurrency", "global_requests_per_second", "egress_feature", "model_policy", "visuals", "graph", "journal", "document_extraction", "pdf_transcription",
          "search", "discovery", "references", "challenges", "local_inputs", "semantics",
          "identity_automation", "continuation", "research_recovery", "source_work", "model_work"})
        if (m.get(other)) r.unused.push_back(other);
    for (const char* read : {"browser", "human_browser", "source_refresh"}) m.get(read);
    m.finish();
    r.rules.record = r.raw;
    return r;
}

// A file that holds one table and, when it has a form of its own, its name.
json::Value only_table(const std::string& path, const char* name, const std::string& schema) {
    const auto file = toml_to_json(read_file(path));
    const auto* found = file.find(name);
    if (!found || file.size() != (schema.empty() ? 1u : 2u) || (!schema.empty() && file.str("schema") != schema))
        refuse(path, std::string("holds ") + (schema.empty() ? "" : "schema = \"" + schema + "\" and ") + name + ", and nothing else");
    return *found;
}

std::string line_of(const std::string& text, size_t length) {
    const auto flat = collapse(text);
    return py_len(flat) > length ? py_prefix(flat, length) + "…" : flat;
}

}  // namespace

int question_command(const std::vector<std::string>& arguments, std::ostream& out, const std::function<bool()>& cancelled, const QuestionWorld& world) {
    std::string file, text, out_dir, references_file, documents_file, local_file, credentials_file, assistance_file, source = "web_news";
    std::vector<std::string> starts, hosts, decision_files, test_servers;
    std::optional<long long> depth;
    Recipe recipe;
    Decisions decisions;
    std::optional<References> references;
    std::unique_ptr<RunTools> tools;
    CurlServiceWire wire;
    auto& services = world.services ? *world.services : wire;
    try {
        for (size_t i = 0; i < arguments.size(); ++i) {
            const auto& a = arguments[i];
            const auto next = [&]() -> const std::string& {
                if (i + 1 >= arguments.size()) throw std::runtime_error(a + " needs a value");
                return arguments[++i];
            };
            if (a == "--help" || a == "-h") { out << kUsage; return 0; }
            else if (a == "--question") text = next();
            else if (a == "--start") starts.push_back(url_defrag(next()));
            else if (a == "--host") hosts.push_back(next());
            else if (a == "--depth") {
                const auto& value = next();
                if (value.empty() || value.size() > 3 || value.find_first_not_of("0123456789") != std::string::npos) throw std::runtime_error("--depth is a whole number, 0 or more");
                depth = std::stoll(value);
            }
            else if (a == "--decisions") decision_files.push_back(next());
            else if (a == "--source") source = next();
            else if (a == "--references") references_file = next();
            else if (a == "--documents") documents_file = next();
            else if (a == "--local-documents") local_file = next();
            else if (a == "--credentials") credentials_file = next();
            else if (a == "--assistance") assistance_file = next();
            else if (a == "--out") out_dir = next();
            else if (a == "--test-server") test_servers.push_back(next());
            else if (starts_with(a, "--")) throw std::runtime_error("unknown option " + a);
            else if (file.empty()) file = a;
            else throw std::runtime_error("question reads one recipe at a time");
        }
        if (file.empty() || py_strip(text).empty() || (starts.empty() && local_file.empty()) || decision_files.empty() || out_dir.empty()) { out << kUsage; return 2; }
        if (!credentials_file.empty()) bind_credentials(load_credentials(credentials_file));
        recipe = read_recipe(file);
        for (const auto& url : starts) {
            if (!is_http_url(url)) throw std::runtime_error("--start is a web address: " + url);
            hosts.push_back(url_host(url));
        }
        for (const auto& host : hosts)
            if (std::find(recipe.scope.allowed_hosts.begin(), recipe.scope.allowed_hosts.end(), host) == recipe.scope.allowed_hosts.end()) recipe.scope.allowed_hosts.push_back(host);
        recipe.scope.max_depth = depth.value_or(recipe.max_depth.value_or(1));
        if (!documents_file.empty()) {
            std::erase_if(recipe.unused, [](const auto& name) { return name == "visuals" || name == "pdf_transcription" || name == "local_inputs" || name == "document_extraction"; });
            if (!recipe.types_named) recipe.scope.content_types.insert(recipe.scope.content_types.end(), {std::string("application/pdf"), std::string(docs::kDocxType)});
        }
        RunTools::Given given{.documents = documents_file, .now = world.clock, .connect = world.browser};
        if (!local_file.empty()) given.local_documents = only_table(local_file, "document", "ghimera.local-documents/1");
        if (!assistance_file.empty()) given.assistance = only_table(assistance_file, "human_assistance", "");
        tools = std::make_unique<RunTools>(recipe.raw, given, services, cancelled);
        tools->files->check(recipe.rules, recipe.scoring);
        check_sessions_bound(recipe.pages.sessions);
        recipe.scope.check();
        const bool pinned = recipe.scoring && !recipe.scoring->by_intent;
        if (pinned != !references_file.empty()) throw std::runtime_error("--references goes with [scoring] by pinned vectors (references_sha256), and only with it");
        if (pinned) references.emplace(read_references(references_file, *recipe.scoring));
        std::vector<const ServicePolicy*> used{&recipe.models.judge.http};
        if (recipe.scoring) used.insert(used.end(), {&recipe.scoring->encoder.http, &recipe.scoring->intent_encoder().http});
        for (const auto* service : tools->files->services()) used.push_back(service);
        for (const auto* service : used)
            if (service->credential_missing()) throw std::runtime_error("the credential for " + service->endpoint + " is not in the environment (" + join(service->credential_env, " or ") + ")");
        for (const auto& path : decision_files) decisions.load_file(path);
    } catch (const std::exception& e) {
        out << "This run can't start:\n  " << e.what() << "\n";
        return 2;
    }

    auto& files = *tools->files;
    Folder folder(out_dir);
    auto asked = fields({{"schema", "ghimera.question-run/1"}, {"question", text}, {"start", strings(starts)}, {"hosts", strings(recipe.scope.allowed_hosts)},
                         {"max_depth", recipe.scope.max_depth}, {"source", source}, {"recipe", recipe.raw}});
    if (tools->documents) asked.set("documents_sha256", tools->documents->digest());
    const auto local = files.local_addresses();
    if (!local.empty()) asked.set("local_documents", strings(local));
    auto seeds = starts;
    seeds.insert(seeds.end(), local.begin(), local.end());
    std::string run_id = "question-" + utc_stamp(now_seconds());
    const bool again = folder.has("run.json");
    if (again) {
        auto before = json::parse(read_file(folder.at("run.json")));
        run_id = before.str("run_id");
        before.erase("run_id");
        if (!(before == asked)) { out << out_dir << " holds a run for another question or with other settings. Choose another --out.\n"; return 2; }
        if (folder.has("receipt.json")) { out << "This run has ended already. Its result is in " << out_dir << ".\n"; return 2; }
    }
    asked.set("run_id", run_id);
    if (!again) folder.write("run.json", asked);
    const auto header = sha256_hex(sorted_json(asked));
    const auto earlier = folder.rows();
    folder.open_log();
    MemoryLog log([&](const json::Value& row) { folder.append(row); }, earlier);

    std::unique_ptr<CurlTransport> curl;
    if (!world.net) {
        curl = std::make_unique<CurlTransport>();
        for (const auto& address : test_servers) curl->declare_test_server(address);
    }
    const auto sleep = world.sleep ? world.sleep : [](double seconds) { std::this_thread::sleep_for(std::chrono::duration<double>(seconds)); };
    // What the sites were asked and when is this process's own; the run's memory is its folder.
    const auto scratch = folder.at("work");
    std::filesystem::remove_all(scratch);
    State state(scratch, true);
    Pacer pacer(state, 6, world.clock ? world.clock : [] { return now_seconds(); }, sleep);
    RunnerOptions options;
    options.egress = "question";
    options.cancelled = cancelled;
    tools->give(options, recipe.pages);
    recipe.pages.record_source = source;
    RunnerPages pages(world.net ? *world.net : *curl, state, pacer, decisions, options, recipe.pages);
    files.over(pages);

    ModelClient model(recipe.models.judge, services, recipe.models.judge.max_input_chars, cancelled);
    AiRole judge(recipe.models.judge, model);
    // The scorer counts into the run it serves, so it is made after it.
    struct Later : PageScorer {
        std::unique_ptr<PageScorer> scorer = std::make_unique<KeywordScorer>();
        std::vector<PageLink> score(const Question& q, const KeptPage& p, StepLog& l, RunSpend& s) override { return scorer->score(q, p, l, s); }
    } scorer;
    std::optional<CopyIndex> copies;
    if (recipe.rules.dedup) copies.emplace(state, "question", *recipe.rules.dedup);
    Collection* running = nullptr;
    std::mutex saving;
    Collection::Options how;
    how.sleep = sleep;
    how.cancelled = cancelled;
    how.copies = copies ? &*copies : nullptr;
    how.keep_unread = [&](const KeptPage& page) { write_file_atomic(folder.at("unread/" + page.sha256), page.raw); return "unread/" + page.sha256; };
    how.judged = [&](KeptPage& page) { files.look(page, {text, seeds}, recipe.scope, judge, log, running->spend()); };
    how.kept = [&](const KeptPage& page) { folder.keep(page); };
    how.progressed = [&] {
        std::lock_guard lock(saving);
        const auto now = running->state();
        json::Array kept;
        for (const auto& page : running->pages()) kept.push_back(page->sha256);
        folder.write("state.json", fields({{"state", now}, {"pages", kept}}));
    };
    Collection collection(recipe.rules, {text, seeds}, {files, scorer, judge, log}, how);
    running = &collection;
    std::optional<EmbeddingClient> passages, queries;
    std::optional<RunVectors> vectors;
    if (recipe.scoring) {
        passages.emplace(recipe.scoring->encoder, services, cancelled);
        queries.emplace(recipe.scoring->intent_encoder(), services, cancelled);
        if (recipe.scoring->log_vectors) vectors.emplace(*recipe.scoring, run_id, header, log, collection.spend());
        MeaningScorer::Options meaning{std::move(references), recipe.rules.model_retry, sleep, recipe.rules.judgment.has_value(), vectors ? &*vectors : nullptr};
        scorer.scorer = std::make_unique<MeaningScorer>(*recipe.scoring, *passages, *queries, std::move(meaning));
    }
    if (again && folder.has("state.json")) {
        const auto held = json::parse(read_file(folder.at("state.json")));
        std::vector<KeptPage> kept;
        for (const auto& sha256 : held.find("pages")->as_array()) kept.push_back(page_from(folder.at("pages/" + sha256.as_string())));
        collection.restore(*held.find("state"), kept);
        out << "Going on with the run in " << out_dir << ": " << kept.size() << " pages so far.\n";
    } else collection.spend().restore(log.rows(), recipe.raw);
    if (!recipe.unused.empty()) out << "Not used by this command, only by a whole research run (ghimera-native research): " << join(recipe.unused, ", ") << ".\n";

    const auto stop = recipe.pages_per_round ? collection.collect_rounds(recipe.scope, seeds, *recipe.pages_per_round, recipe.saturation_rounds)
                                             : collection.collect(recipe.scope, seeds);
    for (const auto& page : collection.pages()) {
        out << "\n" << (page->reading.grade().empty() ? "read" : page->reading.grade()) << "  " << line_of(page->title, 90) << "\n  " << page->url << "\n";
        const auto& says = page->reading.contribution.empty() ? page->reading.reason : page->reading.contribution;
        if (!says.empty()) out << "  " << line_of(says, 160) << "\n";
    }
    if (stop == "cancelled") {
        out << "\nStopped. The same command goes on from here.\n";
        return 0;
    }
    auto why = step("stop", stop);
    if (stop == "failed") why.set("detail", collection.failure());
    log.append(std::move(why));
    folder.write("receipt.json", collection.receipt(stop));
    std::filesystem::remove_all(scratch);
    static const std::map<std::string, std::string> said{{"frontier_empty", "no links were left to follow"}, {"saturated", "nothing new was turning up"},
                                                         {"goal_satisfied", "the judge found the pages enough"}};
    const auto count = collection.pages().size();
    out << "\n" << count << (count == 1 ? " page" : " pages") << " kept in " << out_dir << ". ";
    if (stop == "failed") out << "The run failed: " << collection.failure() << "\n";
    else out << "The run ended because " << said.at(stop) << ".\n";
    return stop == "failed" ? 1 : 0;
}

}  // namespace ghn::ai
