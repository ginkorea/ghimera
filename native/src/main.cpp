// ghimera-native: the one collector's native core.
//
//   ghimera-native check [--any-source] SPEC...      validate specs, print their digests and next times
//   ghimera-native try FILE [options]                read a few pages and say what would be collected
//   ghimera-native golive FILE [options]             put a site live in a running serve or api, after a trial
//   ghimera-native question FILE [options]           collect pages that help answer a question (question.hpp)
//   ghimera-native research --job FILE [options]     run one research question to a sealed answer (research --help)
//   ghimera-native preflight [api options]           check deployment recipes without opening state
//   ghimera-native run   [options] SPEC...           run the specs once, now, all at the same time
//   ghimera-native serve [options] --specs DIR       fire each spec at its cron times
//   ghimera-native request [options] FILE            answer one ghimera.watch-request/1 file, now
//   ghimera-native store ACTION STORE_FILE ...       keep, search and check the pages of earlier runs (store alone lists the actions)
//   ghimera-native run-log|originals|model-calls ...   what a run recorded (each prints its usage)
//   ghimera-native delivery VERB --config FILE       the durable delivery queue: create, run, enqueue, status, result, unpack
//   ghimera-native assistance --dir DIR [...]        what waits for a person in their own browser, and their answer
//   ghimera-native document VERB --documents FILE    read, check or draw one PDF or Word file, or print FILE's digest
//   ghimera-native refusals                          every fixed reason for a refusal and what it means
//   ghimera-native probe OP ARGS...                  conformance probes (tools/conformance.py)
//   ghimera-native version
//
// Options: --state DIR (0700) --decisions FILE (repeatable) --reload-decisions --egress NAME
//          --names FILE (with every command: what this deployment calls the formats, folders and some words)
//          --out DIR | --s3-bucket B [--s3-region R] [--s3-endpoint URL] [--prefix P]
//          --source-prefixes FILE (optional standing prefixes for local --out)
//          --daily-cap N --raw-store --board-origin-evidence off|private-spool --person-ruling TEXT --worker "CMD ARGS" --workers N
//          --parallel-standing (api: admit one scheduled HTTP watch alongside a private mission or native stream)
//          --standing-slots 3 (api: allow a third standing run with parallel sources and a local spool)
//          --parallel-board-standing (api: allow compatible BBS standing watches to overlap)
//          --checkpoint-standing-on-stop (api: save active standing work for restart on SIGTERM or SIGINT)
//          --mission-media-admissions (api: read approvals from each private mission's state)
//          --tor-proxy socks5h://127.0.0.1:9050 (this machine's Tor, for sites with route = "tor")
//          --search FILE (search engines asked directly, for search seeds, [sites.grounding] and [sites.references])
//          --store FILE (the store of kept pages that a ghimera.corpus-search/1 engine in the --search file searches)
//          --records FILE (a tamper-evident log of each run, and with [source_work] its pages as they came)
//          --max-requests N (6: over all hosts at the same time) --requests-per-second R (no limit: started, over all hosts)
//          --test-server ADDRESS:PORT (your own server on a private address; then nothing else is contacted; repeatable)
//          --allow-sources a,b (serve/run: refuse specs whose record_source is not listed)
//          --any-source (deliver under any valid record_source name, not only the known ones)
//          --watch-out DIR (also write ghimera.watch-item/1 lines and a receipt file per run)
//          --run-id ID (run: name the run)
//          --requests DIR (serve: answer each ghimera.watch-request/1 *.json file once, then move it to DIR/done)
//          --watch-request-sources a,b (what a request may write; request and serve fall back on --allow-sources)
//          --service FILE (api: ghimera.native-service/1: a token-protected HTTP port, limits on missions, crash holds)
//          --delivery-queue FILE (instead of --out or --s3-bucket: put finished files in the durable queue FILE names)
//          --credentials FILE (chimera.command-credentials/1: which environment variable holds each service's secret)
//          --detect-languages (tell the language of a text here where no recipe names it; the worker is asked only about the rest)
//          --gateway-status FILE (loopback provider diagnostics only, preserves the block)
//          --native-only (verify local helpers and reject external worker plugins)
//          --worker-pool FILE (ghimera.worker-pool/1: several locked-down helper processes instead of one)
//          --source-versions FILE ([source_refresh]: keep every version of the addresses it names; source-versions lists them)
//          --sealed-pages FILE (ghimera.sealed-pages/1: parse pages in a locked-down child with no network)
//          --browser FILE ([browser] with engine = "devtools": run pages' scripts in a sealed Chromium of this collector's
//              own instead of the worker's, for render_html)
//          --attended-browser FILE ([human_browser] with adapter = "devtools": read attended_browser sites in the tab a
//              person keeps open, without the worker; [human_assistance] in it says how to ask them past a login)
//          --documents FILE (ghimera.native-documents/1: read PDF, Word and picture files without Python, for sites
//                          whose document_config_sha256 is this file's digest, and PDFs where no worker reads them)
#include "compat/boards.hpp"
#include "publication_command.hpp"
#include "deployment.hpp"
#include "record_shapes.hpp"
#include "publication_feed.hpp"
#include "publication_migration.hpp"
#include "publication_research.hpp"
#include "delegated_evidence.hpp"
#include "artifact_policy.hpp"
#include "artifact_cache.hpp"
#include <functional>
#include <dirent.h>
#include <malloc.h>
#include <signal.h>
#include <sys/resource.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <fcntl.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <filesystem>
#include <future>
#include <iostream>
#include <map>
#include <memory>
#include <set>
#include <thread>

#include "api.hpp"
#include "assistance.hpp"
#include "attended.hpp"
#include "gateway.hpp"
#include "bluesky.hpp"
#include "bluesky_state.hpp"
#include "control.hpp"
#include "credentials.hpp"
#include "dates.hpp"
#include "decision_book.hpp"
#include "delivery.hpp"
#include "document_helper.hpp"
#include "local_rerank.hpp"
#include "documents.hpp"
#include "fetch.hpp"
#include "copies.hpp"
#include "html.hpp"
#include "reading.hpp"
#include "item.hpp"
#include "json.hpp"
#include "language.hpp"
#include "pace.hpp"
#include "pages.hpp"
#include "policy.hpp"
#include "publisher_state.hpp"
#include "records_command.hpp"
#include "run_log.hpp"
#include "question.hpp"
#include "naver_import.hpp"
#include "first_alert.hpp"
#include "first_alert_state.hpp"
#include "golive.hpp"
#include "profiles.hpp"
#include "collector_lease.hpp"
#include "maintenance.hpp"
#include "triggers.hpp"
#include "graph_command.hpp"
#include "movement.hpp"
#include "refusals.hpp"
#include "research_command.hpp"
#include "research_service.hpp"
#include "runner.hpp"
#include "run_reports.hpp"
#include "rx.hpp"
#include "schedule.hpp"
#include "sealed_browser.hpp"
#include "search.hpp"
#include "service_settings.hpp"
#include "sink.hpp"
#include "source_versions.hpp"
#include "spec.hpp"
#include "standing.hpp"
#include "state.hpp"
#include "store_command.hpp"
#include "telegram.hpp"
#include "try.hpp"
#include "url.hpp"
#include "util.hpp"
#include "watch_files.hpp"
#include "worker.hpp"
#include "youtube_import.hpp"
#include "names.hpp"

using namespace ghn;

namespace {

std::atomic<bool> g_stop{false};
void on_signal(int) { g_stop = true; }

struct Options {
    std::string state, out, s3_bucket, s3_region, s3_endpoint, prefix = names().prefix, egress, specs_dir;
    std::string person_ruling, worker, record, replay, socket, media_admissions, tor_proxy, search, store, records;
    std::string preflight_state, run_id, requests_dir, watch_out, publication_file, prior_out;
    std::string service, delivery_queue, credentials, worker_pool, sealed_pages, source_versions, browser, attended_browser, documents, gateway;
    std::vector<std::string> decisions, specs, allow_sources, watch_request_sources;
    std::map<std::string, std::string> source_prefixes;
    int max_requests = 6;
    double requests_per_second = 0;
    std::vector<std::string> test_servers;
    int daily_cap = 20000, workers = 4, youtube_comment_daily_cap = 50000;
    bool native_only = false, raw_store = false, once = false, requests_under_decision = false, reload_decisions = false, detect_languages = false;
    bool parallel_standing = false, parallel_standing_sources = false;
    bool parallel_board_standing = false;
    bool checkpoint_standing_on_stop = false;
    int standing_slots = 2;
    bool mission_media_admissions = false;
    bool board_origin_spool = false;

    bool standing_board_origin() const { return raw_store || board_origin_spool; }
    bool local_spool() const { return !out.empty() && s3_bucket.empty(); }
    bool parallel_outlet_standing() const { return parallel_standing_sources && local_spool(); }
    const std::string& standing_prefix(const std::string& source) const {
        const auto found = source_prefixes.find(source);
        return found == source_prefixes.end() ? prefix : found->second;
    }
};

KeptPages kept_pages(const Options& o) { return o.store.empty() ? nullptr : corpus::open_library(o.store); }

std::map<std::string, std::string> read_source_prefixes(const std::string& path) {
    const auto config = json::parse(read_file(path));
    if (!config.is_object()) throw std::invalid_argument("--source-prefixes expects a JSON object");
    static const Regex name(R"(\A[a-z][a-z0-9_]{0,40}\z)");
    static const Regex path_prefix(R"(\A(?:(?!\.{1,2}/)[A-Za-z0-9._~-]+/)*\z)");
    std::map<std::string, std::string> prefixes;
    for (const auto& [source, value] : config.members()) {
        if (!name.search(source) || !value.is_string())
            throw std::invalid_argument("invalid source prefix entry");
        const auto& prefix = value.as_string();
        if (!path_prefix.search(prefix) || starts_with(prefix, ".shipped/") || starts_with(prefix, "evidence/"))
            throw std::invalid_argument("invalid standing spool prefix for " + source);
        if (!prefixes.emplace(source, prefix).second)
            throw std::invalid_argument("duplicate standing spool source " + source);
    }
    return prefixes;
}

void emit(const json::Value& v) {
    json::DumpOptions o;
    o.sort_keys = true;
    std::cout << json::dump(v, o) << std::endl;
}

json::Value error_line(const std::string& what, const std::string& detail) {
    json::Value e = json::Value::object();
    e.set("event", "error");
    e.set("what", what);
    e.set("detail", detail);
    return e;
}

Options parse(int argc, char** argv, int start, bool preflight = false) {
    Options o;
    std::string source_prefix_path;
    for (int i = start; i < argc; ++i) {
        std::string a = argv[i];
        auto next = [&]() -> std::string {
            if (i + 1 >= argc) throw std::runtime_error(a + " needs a value");
            return argv[++i];
        };
        if (a == "--state") o.state = next();
        else if (a == "--prior-out" && preflight) o.prior_out = next();
        else if (a == "--inspect-state" && preflight) o.preflight_state = next();
        else if (a == "--out") o.out = next();
        else if (a == "--s3-bucket") o.s3_bucket = next();
        else if (a == "--s3-region") o.s3_region = next();
        else if (a == "--s3-endpoint") o.s3_endpoint = next();
        else if (a == "--prefix") o.prefix = next();
        else if (a == "--source-prefixes") source_prefix_path = next();
        else if (a == "--egress") o.egress = next();
        else if (a == "--socket") o.socket = next();
        else if (a == "--specs") o.specs_dir = next();
        else if (a == "--requests") o.requests_dir = next();
        else if (a == "--watch-out") o.watch_out = next();
        else if (a == "--any-source") deliver_any_source();
        else if (a == "--run-id") {
            o.run_id = next();
            static const Regex id(R"(\A[A-Za-z0-9][A-Za-z0-9._-]{0,127}\z)");
            if (!id.search(o.run_id)) throw std::invalid_argument("--run-id is one path segment of letters, digits, '.', '_' and '-'");
        }
        else if (a == "--decisions") o.decisions.push_back(next());
        else if (a == "--reload-decisions") o.reload_decisions = true;
        else if (a == "--detect-languages") o.detect_languages = true;
        else if (a == "--daily-cap") o.daily_cap = std::stoi(next());
        else if (a == "--youtube-comment-daily-cap") {
            o.youtube_comment_daily_cap = std::stoi(next());
            if (o.youtube_comment_daily_cap < 0) throw std::invalid_argument("YouTube comment daily cap must be nonnegative");
        }
        else if (a == "--workers") o.workers = std::stoi(next());
        else if (a == "--max-requests") {
            o.max_requests = std::stoi(next());
            if (o.max_requests < 1 || o.max_requests > 256) throw std::invalid_argument("--max-requests is 1 to 256");
        }
        else if (a == "--requests-per-second") {
            o.requests_per_second = std::stod(next());
            if (!(o.requests_per_second > 0 && o.requests_per_second <= 1000)) throw std::invalid_argument("--requests-per-second is above 0, up to 1000");
        }
        else if (a == "--test-server") o.test_servers.push_back(next());
        else if (a == "--parallel-standing") o.parallel_standing = true;
        else if (a == "--parallel-standing-sources") o.parallel_standing_sources = true;
        else if (a == "--parallel-board-standing" || a == compat::boards::parallel_option) o.parallel_board_standing = true;
        else if (a == "--checkpoint-standing-on-stop") o.checkpoint_standing_on_stop = true;
        else if (a == "--standing-slots") {
            const auto count = next();
            if (count != "2" && count != "3")
                throw std::invalid_argument("--standing-slots must be 2 or 3");
            o.standing_slots = count == "3" ? 3 : 2;
        }
        else if (a == "--publication") o.publication_file = next();
        else if (a == "--raw-store") o.raw_store = true;
        else if (a == "--board-origin-evidence" || a == compat::boards::origin_option) {
            const auto mode = next();
            if (mode != "off" && mode != "private-spool")
                throw std::invalid_argument("--board-origin-evidence must be off or private-spool");
            o.board_origin_spool = mode == "private-spool";
        }
        else if (a == "--person-ruling") o.person_ruling = next();
        else if (a == "--native-only") o.native_only = true;
        else if (a == "--worker") o.worker = next();
        else if (a == "--tor-proxy") {
            o.tor_proxy = next();
            static const Regex loopback(R"(\Asocks5h://(?:127\.0\.0\.1|\[::1\]):[0-9]{1,5}\z)");
            if (!loopback.search(o.tor_proxy))
                throw std::invalid_argument("--tor-proxy is this machine's own Tor, like socks5h://127.0.0.1:9050");
        }
        else if (a == "--search") o.search = next();
        else if (a == "--store") o.store = next();
        else if (a == "--records") o.records = next();
        else if (a == "--service") o.service = next();
        else if (a == "--delivery-queue") o.delivery_queue = next();
        else if (a == "--credentials") o.credentials = next();
        else if (a == "--worker-pool") o.worker_pool = next();
        else if (a == "--sealed-pages") o.sealed_pages = next();
        else if (a == "--source-versions") o.source_versions = next();
        else if (a == "--browser") o.browser = next();
        else if (a == "--attended-browser") o.attended_browser = next();
        else if (a == "--gateway-status") o.gateway = next();
        else if (a == "--documents") o.documents = next();
        else if (a == "--media-admissions") o.media_admissions = next();
        else if (a == "--mission-media-admissions") o.mission_media_admissions = true;
        else if (a == "--allow-sources") o.allow_sources = split(next(), ',');
        else if (a == "--watch-request-sources") {
            o.watch_request_sources = split(next(), ',');
            std::erase(o.watch_request_sources, std::string{});
        }
        else if (a == "--requests-under-decision") o.requests_under_decision = true;
        else if (a == "--once") o.once = true;
        else if (a == "--record") o.record = next();
        else if (a == "--replay") o.replay = next();
        else if (starts_with(a, "--")) throw std::runtime_error("unknown option " + a);
        else o.specs.push_back(a);
    }
    if (!o.store.empty() && o.search.empty()) throw std::invalid_argument("--store goes with --search, whose file says how the store is searched");
    if (o.standing_slots == 3 && !o.parallel_outlet_standing())
        throw std::invalid_argument("--standing-slots 3 requires --parallel-standing-sources and local --out");
    if (o.parallel_board_standing && !o.parallel_outlet_standing())
        throw std::invalid_argument("--parallel-board-standing requires --parallel-standing-sources and local --out");
    if (o.checkpoint_standing_on_stop && (!o.parallel_standing_sources || !o.local_spool()))
        throw std::invalid_argument("--checkpoint-standing-on-stop requires --parallel-standing-sources and local --out");
    if (o.board_origin_spool && (o.out.empty() || !o.s3_bucket.empty()))
        throw std::invalid_argument("--board-origin-evidence private-spool requires local --out");
    if (!o.prior_out.empty() && (o.preflight_state.empty() || (o.out.empty() && o.watch_out.empty())))
        throw std::invalid_argument("--prior-out requires --inspect-state and the local --out or --watch-out");
    if (!o.publication_file.empty() && !o.local_spool())
        throw std::invalid_argument("--publication requires local --out");
    if (!o.delivery_queue.empty() && (!o.out.empty() || !o.s3_bucket.empty()))
        throw std::invalid_argument("--delivery-queue takes the place of --out and --s3-bucket");
    if (o.native_only && (!o.worker.empty() || !o.worker_pool.empty()))
        throw std::invalid_argument("--native-only excludes --worker and --worker-pool");
    if (!o.worker_pool.empty() && o.worker.empty()) throw std::invalid_argument("--worker-pool is for the processes of --worker");
    if (!o.credentials.empty()) {
        bind_credentials(load_credentials(o.credentials));
        bound_credentials().check();
    }
    if (!source_prefix_path.empty()) {
        if (!o.local_spool()) throw std::invalid_argument("--source-prefixes requires local --out");
        o.source_prefixes = read_source_prefixes(source_prefix_path);
    }
    return o;
}

bool standing_batches_in_spool(const std::string& out, const std::string& key) {
    // Use the same relative-key restriction as the directory store.
    if (starts_with(key, "/") || key.find("..") != std::string::npos) return true;
    const auto source = std::filesystem::path(out) / key;
    std::error_code error;
    std::filesystem::recursive_directory_iterator files(source, error), end;
    if (error) return error != std::errc::no_such_file_or_directory;
    while (files != end) {
        // The shipper looks only at source/year/month/day/batch within the live spool.
        if (files.depth() == 3) {
            files.disable_recursion_pending();
            const auto name = files->path().filename().string();
            if (starts_with(name, "ghimera-native.") && ends_with(name, ".items.jsonl.gz")) return true;
        }
        files.increment(error);
        if (error) return true;
    }
    return false;
}

bool pending_prefix_change(State& state, const Options& options, const std::string& source) {
    if (!options.local_spool()) return false;
    const auto previous = state.control_get("standing_spool_prefix", source).value_or(options.prefix);
    return previous != options.standing_prefix(source) &&
           (state.has_pending_standing_delivery(source) || publication::Ledger(state).open_feed(source) ||
            standing_batches_in_spool(options.out, previous + source));
}

json::Value rss_line() {
    struct rusage ru{};
    getrusage(RUSAGE_SELF, &ru);
    json::Value r = json::Value::object();
    r.set("max_rss_kib", static_cast<long long>(ru.ru_maxrss));
    r.set("cpu_user_s", static_cast<double>(ru.ru_utime.tv_sec) + ru.ru_utime.tv_usec / 1e6);
    r.set("cpu_system_s", static_cast<double>(ru.ru_stime.tv_sec) + ru.ru_stime.tv_usec / 1e6);
    return r;
}

int cmd_youtube_handoff(int argc, char** argv, bool exporting) {
    std::string directory, writer, output;
    bool dry_run = false;
    std::vector<std::string> inputs;
    for (int i = 2; i < argc; ++i) {
        const std::string arg = argv[i];
        if (arg == "--dry-run" && !exporting) dry_run = true;
        else if (arg == "--state" || arg == "--writer") {
            if (++i >= argc) throw std::invalid_argument(arg + " needs a value");
            (arg == "--state" ? directory : writer) = argv[i];
        } else if (arg == "--out" && exporting) {
            if (++i >= argc) throw std::invalid_argument("--out needs a directory");
            output = argv[i];
        } else if (starts_with(arg, "--")) throw std::invalid_argument("unknown YouTube import option");
        else inputs.push_back(arg);
    }
    if (inputs.size() < 3 || inputs.size() > 4 || writer.empty() || (directory.empty() && !dry_run) ||
        (exporting && output.empty()))
        throw std::invalid_argument(exporting ?
            "usage: export-youtube-state --writer NAME --state DIR --out NEW_DIR RECIPE VIDEO_STATE QUOTA_STATE [COMMENT_STATE]" :
            "usage: import-youtube-state --writer NAME (--state DIR | --dry-run) RECIPE VIDEO_STATE QUOTA_STATE [COMMENT_STATE]");
    const auto spec = load_spec_file(inputs[0]);
    const auto videos = read_file(inputs[1]);
    const auto quota = read_file(inputs[2]);
    const auto comments = inputs.size() == 4 ? read_file(inputs[3]) : "";
    if (inputs.size() == 4 && comments.empty()) throw std::invalid_argument("empty YouTube comment state file");
    const auto now = now_seconds();
    if (dry_run) {
        emit(import_youtube_state(spec, writer, videos, comments, quota, nullptr, now));
        return 0;
    }
    CollectorLease lease;
    lease.acquire(directory, !exporting);
    State state(directory, false, exporting);
    if (!exporting) {
        emit(import_youtube_state(spec, writer, videos, comments, quota, &state, now));
        return 0;
    }
    auto packet = export_youtube_state(spec, writer, videos, comments, quota, state, now);
    if (::mkdir(output.c_str(), 0700) != 0) throw std::runtime_error("cannot create new YouTube rollback directory");
    auto files = json::Value::object();
    auto write = [&](const std::string& suffix, const json::Value& value) {
        const auto name = "youtube." + writer + suffix + ".json";
        const auto bytes = json::dump(value) + "\n";
        if (!create_exclusive(output + "/" + name, bytes)) throw std::runtime_error("YouTube rollback file already exists");
        files.set(name, sha256_hex(bytes));
    };
    write(".state", packet.videos);
    write("-comments.state", packet.comments);
    write(".quota", packet.quota);
    auto receipt = json::Value::object();
    receipt.set("schema", "ghimera.youtube-state-export/1");
    receipt.set("files", std::move(files));
    if (!create_exclusive(output + "/receipt.json", json::dump(receipt) + "\n"))
        throw std::runtime_error("YouTube rollback receipt already exists");
    emit(receipt);
    return 0;
}

int cmd_bluesky_handoff(int argc, char** argv, bool exporting) {
    std::string directory, output, shard;
    bool dry_run = false;
    std::vector<std::string> inputs;
    for (int i = 2; i < argc; ++i) {
        const std::string arg = argv[i];
        if (arg == "--dry-run" && !exporting) dry_run = true;
        else if (arg == "--state" || arg == "--shard" || (arg == "--out" && exporting)) {
            if (++i >= argc) throw std::invalid_argument(arg + " needs a value");
            if (arg == "--state") directory = argv[i];
            else if (arg == "--shard") shard = argv[i];
            else output = argv[i];
        } else if (starts_with(arg, "--")) throw std::invalid_argument("unknown Bluesky handoff option");
        else inputs.push_back(arg);
    }
    if (inputs.size() != 2 || (!dry_run && directory.empty()) || (exporting && output.empty()))
        throw std::invalid_argument(exporting ?
            "usage: export-bluesky-state --state DIR --out NEW_FILE [--shard SITE] RECIPE ORIGINAL_SNAPSHOT" :
            "usage: import-bluesky-state (--state DIR | --dry-run) [--shard SITE] RECIPE SNAPSHOT");
    const auto spec = load_spec_file(inputs[0]);
    const auto snapshot = read_file(inputs[1]);
    const auto now = now_seconds();
    if (dry_run) {
        emit(import_bluesky_state(spec, snapshot, nullptr, now, shard));
        return 0;
    }
    CollectorLease lease;
    lease.acquire(directory, !exporting);
    State state(directory, false, exporting);
    if (!exporting) {
        emit(import_bluesky_state(spec, snapshot, &state, now, shard));
        return 0;
    }
    const auto bytes = json::dump(export_bluesky_state(spec, snapshot, state, now, shard)) + "\n";
    if (!create_exclusive(output, bytes, 0600)) throw std::runtime_error("Bluesky rollback file already exists");
    auto receipt = json::Value::object();
    receipt.set("schema", "ghimera.bluesky-state-export/1");
    receipt.set("watch_id", spec.watch_id);
    if (!shard.empty()) receipt.set("site_id", shard);
    receipt.set("sha256", sha256_hex(bytes));
    emit(receipt);
    return 0;
}

int cmd_telegram_handoff(int argc, char** argv, bool exporting) {
    std::string directory, output;
    bool dry_run = false;
    std::vector<std::string> inputs;
    for (int i = 2; i < argc; ++i) {
        const std::string arg = argv[i];
        if (arg == "--dry-run" && !exporting) dry_run = true;
        else if (arg == "--state" || (arg == "--out" && exporting)) {
            if (++i >= argc) throw std::invalid_argument(arg + " needs a value");
            (arg == "--state" ? directory : output) = argv[i];
        } else if (starts_with(arg, "--")) throw std::invalid_argument("unknown Telegram handoff option");
        else inputs.push_back(arg);
    }
    if (inputs.size() != 2 || (!dry_run && directory.empty()) || (exporting && output.empty()))
        throw std::invalid_argument(exporting ?
            "usage: export-telegram-state --state DIR --out NEW_FILE RECIPE ORIGINAL_SNAPSHOT" :
            "usage: import-telegram-state (--state DIR | --dry-run) RECIPE SNAPSHOT");
    const auto spec = load_spec_file(inputs[0]);
    const auto snapshot = read_file(inputs[1]);
    const auto now = now_seconds();
    if (dry_run) {
        emit(import_telegram_state(spec, snapshot, nullptr, now));
        return 0;
    }
    CollectorLease lease;
    lease.acquire(directory, !exporting);
    State state(directory, false, exporting);
    if (!exporting) {
        emit(import_telegram_state(spec, snapshot, &state, now));
        return 0;
    }
    const auto bytes = json::dump(export_telegram_state(spec, snapshot, state, now)) + "\n";
    if (!create_exclusive(output, bytes, 0600)) throw std::runtime_error("Telegram rollback file already exists");
    auto receipt = json::Value::object();
    receipt.set("schema", "ghimera.telegram-state-export/1");
    receipt.set("watch_id", spec.watch_id);
    receipt.set("sha256", sha256_hex(bytes));
    emit(receipt);
    return 0;
}

int cmd_publisher_handoff(int argc, char** argv, bool exporting) {
    std::string directory, output;
    bool dry_run = false;
    std::vector<std::string> inputs;
    for (int i = 2; i < argc; ++i) {
        const std::string arg = argv[i];
        if (arg == "--dry-run" && !exporting) dry_run = true;
        else if (arg == "--state" || (arg == "--out" && exporting)) {
            if (++i >= argc) throw std::invalid_argument(arg + " needs a value");
            (arg == "--state" ? directory : output) = argv[i];
        } else if (starts_with(arg, "--")) throw std::invalid_argument("unknown publisher handoff option");
        else inputs.push_back(arg);
    }
    if (inputs.size() < 2 || (!dry_run && directory.empty()) || (exporting && output.empty()))
        throw std::invalid_argument(exporting ? "usage: export-publisher-state --state DIR --out NEW_FILE ORIGINAL_SNAPSHOT RECIPE..." :
                                    "usage: import-publisher-state (--state DIR | --dry-run) SNAPSHOT RECIPE...");
    auto snapshot = read_file(inputs.front());
    std::vector<Spec> recipes;
    for (size_t i = 1; i < inputs.size(); ++i) recipes.push_back(load_spec_file(inputs[i]));
    const auto now = now_seconds();
    if (dry_run) {
        emit(import_publisher_state(recipes, snapshot, nullptr, now));
        return 0;
    }
    CollectorLease lease;
    lease.acquire(directory, !exporting);
    State state(directory, false, exporting);
    if (!exporting) {
        emit(import_publisher_state(recipes, snapshot, &state, now));
        return 0;
    }
    const auto bytes = json::dump(export_publisher_state(recipes, snapshot, state, now)) + "\n";
    if (!create_exclusive(output, bytes, 0600)) throw std::runtime_error("publisher rollback file already exists");
    auto receipt = json::Value::object();
    receipt.set("schema", "ghimera.publisher-state-export/1");
    receipt.set("source", recipes.front().record_source);
    receipt.set("sha256", sha256_hex(bytes));
    emit(receipt);
    return 0;
}

int cmd_naver_handoff(int argc, char** argv, bool exporting) {
    std::string directory, output;
    bool dry_run = false;
    std::vector<std::string> inputs;
    for (int i = 2; i < argc; ++i) {
        const std::string arg = argv[i];
        if (arg == "--dry-run" && !exporting) dry_run = true;
        else if (arg == "--state" || (exporting && arg == "--out")) {
            if (++i >= argc) throw std::invalid_argument(arg + " needs a value");
            (arg == "--state" ? directory : output) = argv[i];
        } else if (starts_with(arg, "--")) throw std::invalid_argument("unknown Naver handoff option");
        else inputs.push_back(arg);
    }
    if (inputs.size() != 3 || (!dry_run && directory.empty()) || (exporting && output.empty()))
        throw std::invalid_argument(exporting ? "usage: export-naver-state --state DIR --out NEW_DIR RECIPE SQLITE_SNAPSHOT WRITER_SNAPSHOT" :
                                    "usage: import-naver-state (--state DIR | --dry-run) RECIPE SQLITE_SNAPSHOT WRITER_SNAPSHOT");
    const auto recipe = load_spec_file(inputs[0]);
    const auto writer = read_file(inputs[2]);
    if (dry_run) {
        emit(import_naver_state(recipe, inputs[1], writer, nullptr, now_seconds()));
    } else {
        CollectorLease lease;
        lease.acquire(directory, !exporting);
        State state(directory, false, exporting);
        if (exporting) emit(export_naver_state(recipe, inputs[1], writer, state, directory, output, now_seconds()));
        else emit(import_naver_state(recipe, inputs[1], writer, &state, now_seconds()));
    }
    return 0;
}

int cmd_first_alert_handoff(int argc, char** argv, bool exporting) {
    std::string directory, output;
    bool dry_run = false;
    std::vector<std::string> inputs;
    for (int i = 2; i < argc; ++i) {
        const std::string arg = argv[i];
        if (arg == "--dry-run" && !exporting) dry_run = true;
        else if (arg == "--state" || (exporting && arg == "--out")) {
            if (++i >= argc) throw std::invalid_argument(arg + " needs a value");
            (arg == "--state" ? directory : output) = argv[i];
        } else if (starts_with(arg, "--")) throw std::invalid_argument("unknown First Alert handoff option");
        else inputs.push_back(arg);
    }
    if (inputs.size() != 2 || (!dry_run && directory.empty()) || (exporting && output.empty()))
        throw std::invalid_argument(exporting ? "usage: export-first-alert-state --state DIR --out NEW_FILE RECIPE SNAPSHOT" :
                                    "usage: import-first-alert-state (--state DIR | --dry-run) RECIPE SNAPSHOT");
    const auto spec = load_spec_file(inputs[0]);
    const auto snapshot = read_file(inputs[1]);
    if (dry_run) {
        emit(import_first_alert_state(spec, snapshot, nullptr, now_seconds()));
        return 0;
    }
    CollectorLease lease;
    lease.acquire(directory, !exporting);
    State state(directory, false, exporting);
    if (!exporting) {
        emit(import_first_alert_state(spec, snapshot, &state, now_seconds()));
        return 0;
    }
    const auto bytes = json::dump(export_first_alert_state(spec, snapshot, state, now_seconds())) + "\n";
    if (!create_exclusive(output, bytes, 0600)) throw std::runtime_error("First Alert rollback file already exists");
    auto receipt = json::Value::object();
    receipt.set("schema", "ghimera.first-alert-state-export/1");
    receipt.set("watch_id", spec.watch_id);
    receipt.set("sha256", sha256_hex(bytes));
    emit(receipt);
    return 0;
}

struct Core {
    Options opt;
    std::optional<publication::Policy> publishing;
    CollectorLease lease;
    std::optional<DecisionBook> book;
    std::optional<WatchFiles> watch_files;
    std::unique_ptr<State> state;
    std::unique_ptr<CurlTransport> curl;
    std::unique_ptr<Transport> wrapper;
    Transport* transport = nullptr;
    std::unique_ptr<Pacer> pacer;
    std::unique_ptr<ObjectStore> store;
    std::atomic<std::shared_ptr<Worker>> worker;
    std::jthread worker_recovery;
    CurlServiceWire services;
    std::unique_ptr<Searcher> search;
    std::shared_ptr<const PageReader> pages;
    std::unique_ptr<SourceVersions> versions;
    std::optional<RecordsPolicy> records;
    std::unique_ptr<SealedBrowser> browser;
    std::unique_ptr<AttendedBrowser> attended;
    std::unique_ptr<GatewayStatus> gateway;
    std::unique_ptr<docs::Documents> documents;
    std::mutex delivery_map_lock;
    std::map<std::string, std::mutex> delivery_locks, watch_locks;
    std::shared_ptr<RobotsCache> robots = std::make_shared<RobotsCache>();
    std::shared_ptr<artifacts::InputCache> artifact_inputs = std::make_shared<artifacts::InputCache>();
    MovementMemory movement;

    explicit Core(Options o, bool recover_worker = false) : opt(std::move(o)) {
        if (opt.state.empty()) throw std::runtime_error("--state is required");
        if (opt.decisions.empty()) throw std::runtime_error("--decisions is required: no recorded decision, no fetch");
        if (!opt.publication_file.empty())
            publishing = publication::open(opt.publication_file, opt.state, opt.out);
        book.emplace(opt.decisions, opt.reload_decisions);
        if (!opt.watch_out.empty()) watch_files.emplace(opt.watch_out);
        if (opt.board_origin_spool) State::prepare_directory(opt.out, true, "BBS output spool");
        lease.acquire(opt.state, true);
        state = std::make_unique<State>(opt.state, false);
        if (publishing) publication::Ledger(*state).check(*publishing);
        if (!opt.replay.empty()) {
            wrapper = std::make_unique<ReplayTransport>(opt.replay);  // no network at all
            transport = wrapper.get();
        } else {
            curl = std::make_unique<CurlTransport>();
            for (const auto& address : opt.test_servers) curl->declare_test_server(address);
            transport = curl.get();
            if (!opt.record.empty()) {
                wrapper = std::make_unique<RecordingTransport>(*curl, opt.record);
                transport = wrapper.get();
            }
        }
        if (!opt.replay.empty()) {
            // A replay keeps the pace's arithmetic but not its waits: the clock moves on instead.
            auto offset = std::make_shared<std::atomic<double>>(0.0);
            pacer = std::make_unique<Pacer>(*state, opt.max_requests, [offset] { return now_seconds() + offset->load(); },
                                            [offset](double s) { offset->fetch_add(s); });
        } else {
            pacer = std::make_unique<Pacer>(*state, opt.max_requests);
        }
        pacer->limit_rate(opt.requests_per_second);
        if (!opt.s3_bucket.empty()) store = std::make_unique<S3Store>(opt.s3_bucket, opt.s3_region, opt.s3_endpoint);
        else if (!opt.out.empty()) store = std::make_unique<DirectoryStore>(opt.out);
        else if (!opt.delivery_queue.empty()) {
            const auto delivery = load_delivery_file(opt.delivery_queue);
            store = std::make_unique<QueueStore>(delivery.outbox, delivery.remote.has_value());
        } else throw std::runtime_error("--out DIR, --s3-bucket B or --delivery-queue FILE is required");
        if (!opt.search.empty() && opt.replay.empty())  // a replay asks nobody
            search = std::make_unique<Searcher>(load_search_file(opt.search, opt.tor_proxy, kept_pages(opt)), services);
        if (!opt.records.empty()) records = load_records_file(opt.records);
        if (!opt.source_versions.empty()) versions = std::make_unique<SourceVersions>(opt.source_versions);
        if (!opt.sealed_pages.empty()) {
            auto settings = read_sealed_pages(toml_to_json(read_file(opt.sealed_pages)));
            if (opt.native_only) deployment::isolator(settings.bubblewrap);
            pages = std::make_shared<PageReader>(settings);
        }
        if (!opt.browser.empty()) browser = open_sealed_browser(opt.browser);
        if (opt.native_only && browser) deployment::browser(browser->policy());
        if (!opt.attended_browser.empty() && opt.replay.empty()) attended = open_attended_browser(opt.attended_browser);
        if (records && browser) records->tables.set("browser", browser->policy());  // a log is checked against them later
        if (records && attended) {
            records->tables.set("human_browser", attended->policy());
            if (attended->policy().has("pagination") && records->journal.max_record_bytes < 2 * attended->policy().integer("max_dom_bytes"))
                throw std::runtime_error("journal.max_record_bytes must be at least twice human_browser.max_dom_bytes: the log keeps the page a click was made on");
        }
        if (!opt.gateway.empty() && opt.replay.empty())
            gateway = std::make_unique<GatewayStatus>(gateway_settings(opt.gateway),services);
        if (!opt.documents.empty()) documents = docs::load_documents(opt.documents);
        if (opt.native_only && documents) deployment::isolator(documents->settings().bubblewrap);
        if (!opt.worker.empty()) start_worker(py_split(opt.worker), recover_worker);
    }

    void start_worker(std::vector<std::string> argv, bool recover) {
        static constexpr double operation_timeout = 120.0;
        static constexpr double initial_handshake_timeout = 3.0;
        const auto pool = opt.worker_pool.empty() ? WorkerPool{} : read_worker_pool(toml_to_json(read_file(opt.worker_pool)));
        try {
            worker.store(std::make_shared<Worker>(argv, operation_timeout, recover ? initial_handshake_timeout : 0.0, std::function<bool()>{}, pool));
        } catch (const std::exception&) {
            if (!recover) throw;
            std::cerr << "Specialist worker startup failed. Native collection is available during recovery.\n";
            worker_recovery = std::jthread([this, pool, argv = std::move(argv)](std::stop_token stop) {
                std::mutex mutex;
                std::condition_variable_any wake;
                std::unique_lock lock(mutex);
                double handshake_timeout = initial_handshake_timeout;
                while (!stop.stop_requested()) {
                    wake.wait_for(lock, stop, std::chrono::seconds(5), [] { return false; });
                    if (stop.stop_requested()) break;
                    try {
                        worker.store(std::make_shared<Worker>(argv, operation_timeout, handshake_timeout,
                                                              [&] { return stop.stop_requested(); }, pool));
                        return;
                    } catch (const std::exception&) {
                        // Slow workers can still start without blocking the API or resetting queued work.
                        handshake_timeout = std::min(handshake_timeout * 2, operation_timeout);
                    }
                }
            });
        }
    }

    std::mutex& delivery_mutex(const std::string& source) {
        std::lock_guard<std::mutex> lock(delivery_map_lock);
        return delivery_locks[source];
    }

    std::mutex& watch_mutex(const std::string& watch_id) {
        std::lock_guard<std::mutex> lock(delivery_map_lock);
        return watch_locks[watch_id];
    }

    bool allows(const Spec& spec) const {
        return undeliverable_source(spec.record_source).empty() && (opt.allow_sources.empty() ||
            std::find(opt.allow_sources.begin(), opt.allow_sources.end(), spec.record_source) != opt.allow_sources.end());
    }

    json::Value capture_response(const Spec& spec, const std::string& run_id, const std::string& collection,
                                 const Decisions& run_decisions, RunnerOptions ro, const CaptureOptions& capture) {
        constexpr auto scope = "capture_responses";
        DirectoryStore custody(opt.state + "/missions/" + collection);
        if (auto held = state->control_get(scope, run_id)) {
            auto receipt = json::parse(*held);
            if (const auto* original = receipt.find("original_response")) {
                if (custody.read_sha256(original->str("key"), original->integer("bytes")) != original->str("sha256"))
                    throw std::runtime_error("stored original response failed verification");
            }
            return receipt;
        }
        Runner runner(*transport, *state, *pacer, run_decisions, std::move(ro));
        auto captured = runner.capture(spec, run_id, capture.validators);
        if (const auto& response = captured.response) {
            static const std::set<std::string_view> retained{
                "content-type", "cache-control", "location", "etag", "last-modified", "retry-after",
                "content-security-policy", "content-security-policy-report-only", "access-control-allow-origin",
                "access-control-allow-methods", "access-control-allow-headers", "access-control-expose-headers",
                "access-control-max-age", "cross-origin-resource-policy", "cross-origin-opener-policy",
                "cross-origin-embedder-policy", "x-content-type-options", "referrer-policy", "vary",
            };
            auto headers = json::Value::array();
            bool incumbent = response->headers.contains("set-cookie") || response->headers.contains("set-cookie2");
            size_t header_bytes = 0;
            const auto append = [&](const auto& header) {
                if (!retained.contains(header.first)) return;
                header_bytes += header.first.size() + header.second.size();
                if (header_bytes > 256 * 1024 || std::any_of(header.second.begin(), header.second.end(),
                    [](unsigned char byte) { return byte < ' ' || byte >= 127; })) {
                    incumbent = true;
                    return;
                }
                auto pair = json::Value::array();
                pair.push(header.first);
                pair.push(header.second);
                headers.push(std::move(pair));
            };
            if (response->header_list.empty()) {
                for (const auto& header : response->headers) append(header);
            } else {
                for (const auto& header : response->header_list) append(header);
            }
            auto original = json::Value::object();
            const auto digest = sha256_hex(response->body);
            const auto key = "responses/" + digest + ".bin";
            custody.put_new(key, response->body, "application/octet-stream");
            if (custody.read_sha256(key, response->body.size()) != digest)
                throw std::runtime_error("original response readback mismatch");
            original.set("key", key);
            original.set("sha256", digest);
            original.set("bytes", static_cast<long long>(response->body.size()));
            original.set("url", response->final_url);
            original.set("status", response->status);
            original.set("content_type", utf8_sanitize(response->content_type()));
            original.set("headers", std::move(headers));
            original.set("needs_incumbent_http", incumbent);
            captured.receipt.set("original_response", std::move(original));
        }
        state->control_set(scope, run_id, json::dump(captured.receipt));
        return captured.receipt;
    }

    // `resumable`: the API keeps the run and goes on with it under the same id after a restart.
    json::Value run_spec(const Spec& spec, std::string run_id = {}, std::function<bool()> cancelled = {},
                         const std::string& private_collection = {}, std::function<double()> request_time = {},
                         int watch_request_max_items = 0, const CaptureOptions& capture = {},
                         std::function<bool()> interrupt_fetch = {}, bool resumable = true,
                         const json::Value& observation_source = {}) {
        if (const auto why = undeliverable_source(spec.record_source); !why.empty())
            return error_line("source_not_deliverable", why);
        if (!allows(spec))
            return error_line("source_not_allowed", spec.watch_id + " writes " + spec.record_source + ", not in --allow-sources");
        if (publishing) {
            try { publishing->check_storage(); }
            catch (const std::exception&) { return error_line("publication_storage", "check the pinned volumes"); }
        }
        if (private_collection.empty() && !opt.raw_store && artifacts::needs_originals(spec))
            return error_line("artifact_requires_raw_store", "approve full original delivery with --raw-store");
        if (private_collection.empty() && spec.wants_board_origin() && !opt.standing_board_origin())
            return error_line(compat::boards::origin_required, "the standing recipe requires protected BBS output");
        std::unique_lock<std::mutex> alone;
        if (!resumable) alone = std::unique_lock(watch_mutex(spec.watch_id));
        if (run_id.empty()) run_id = utc_stamp(now_seconds());
        const auto flight = book->begin(spec.watch_id, run_id);
        struct Landing {
            DecisionBook& book;
            const std::string &watch_id, &run_id;
            ~Landing() { book.end(watch_id, run_id); }
        } landing{*book, spec.watch_id, run_id};
        const auto& run_decisions = *flight->decisions;
        RunnerOptions ro;
        ro.egress = opt.egress;
        ro.page_namespace = private_collection;
        const auto* delegation_request = observation_source.find("delegation");
        if (delegation_request && delegation_request->str("route") == "api")
            ro.debit_api = [&] { return delegation::debit(*state, *delegation_request); };
        ro.tor_proxy = opt.tor_proxy;
        if (opt.detect_languages) ro.detect_language.emplace();
        ro.pages = pages;
        ro.versions = versions.get();
        ro.site_workers = opt.workers;
        const auto specialist = worker.load();
        ro.worker = specialist.get();
        ro.documents = documents.get();
        ro.search = search.get();
        ro.browser = browser.get();
        ro.attended = attended.get();
        ro.gateway = gateway.get();
        ro.records = records ? &*records : nullptr;
        ro.telegram_worker = opt.replay.empty();
        ro.ais_worker = opt.replay.empty();
        ro.watch_request_max_items = watch_request_max_items;
        ro.allow_robots_override = watch_request_max_items == 0 || opt.requests_under_decision;
        ro.resumable_run = resumable;
        ro.robots = robots;
        ro.artifact_inputs = artifact_inputs;
        ro.movement = &movement;
        ro.cancelled = std::move(cancelled);
        ro.interrupt_fetch = std::move(interrupt_fetch);
        ro.request_time = std::move(request_time);
        if (capture.response_only) {
            if (private_collection.empty()) throw std::runtime_error("original response requires a private mission");
            ro.response_only = true;
            return capture_response(spec, run_id, private_collection, run_decisions, std::move(ro), capture);
        }
        SinkConfig sc;
        sc.prefix = opt.standing_prefix(spec.record_source);
        sc.daily_cap = opt.daily_cap;
        sc.person_ruling = opt.person_ruling;
        sc.raw_store = opt.raw_store || spec.publisher_articles;
        sc.board_origin_spool = private_collection.empty() && spec.output().supports_restricted_origin() && opt.board_origin_spool;
        sc.state_dir = opt.state;
        const bool periodic_spool = opt.local_spool() && opt.parallel_standing_sources && resumable &&
                                    private_collection.empty() && watch_request_max_items == 0;
        // All controller runs commit the receipt with the outbox acknowledgement.
        if (resumable) sc.standing_run_id = run_id;
        if (periodic_spool) {
            sc.shared_standing_queue = !delegation_request && ((opt.parallel_outlet_standing() && spec.output().queue == StandingQueue::per_watch) ||
                                       (opt.parallel_board_standing && spec.output().queue == StandingQueue::disjoint_seeds));
        }
        if (!resumable) sc.shared_standing_queue = true;  // `run` and `serve` read watches of one source together
        if (opt.reload_decisions)
            sc.decisions_of = [this](const std::string& watch, const std::string& run) { return book->decisions_of(watch, run); };
        std::unique_ptr<DirectoryStore> private_store;
        if (!private_collection.empty()) {
            private_store = std::make_unique<DirectoryStore>(opt.state + "/missions/" + private_collection);
            sc.prefix = "evidence/";
            sc.daily_cap = 10000;
            sc.quota_scope = "mission:" + private_collection;
            sc.raw_store = true;
            sc.mission_evidence = true;
        } else if (spec.record_source == "youtube") {
            sc.youtube_comment_daily_cap = opt.youtube_comment_daily_cap;
        }
        if (!private_store && opt.local_spool()) {
            bool pending_change = false;
            state->transaction([&] {
                pending_change = pending_prefix_change(*state, opt, spec.record_source);
                if (!pending_change && state->control_get("standing_spool_prefix", spec.record_source) != sc.prefix)
                    state->control_set("standing_spool_prefix", spec.record_source, sc.prefix);
            });
            if (pending_change)
                return error_line("standing_prefix_change_pending", "drain this source under the prior standing prefix first");
        }
        const auto* alert = spec.sites.size() == 1 && spec.sites.front().first_alert ? &*spec.sites.front().first_alert : nullptr;
        if (alert) {
            sc.raw_store = false;
            sc.daily_cap = private_store ? std::min(sc.daily_cap, alert->daily_cap) : alert->daily_cap;
            if (!private_store) {
                bool claimed = false;
                state->transaction([&] {
                    const auto owner = state->control_get("first_alert_owner", alert->provider);
                    claimed = !owner || *owner == spec.watch_id;
                    if (!owner) state->control_set("first_alert_owner", alert->provider, spec.watch_id);
                });
                if (!claimed)
                    return error_line("first_alert_provider_owned", "provider belongs to another standing watch in this state");
                sc.outbox_shard = sc.quota_scope = first_alert_counter(alert->provider);
            }
        }
        std::string publication_target;
        if (publishing) {
            try { publication_target = publication::bind(sc, *publishing, *state, spec, watch_request_max_items > 0); }
            catch (const publication::Refusal& e) { return error_line(e.what(), "check publication grants and backlog"); }
        }
        ro.retain_origin_evidence = sc.raw_store || sc.board_origin_spool;
        auto& destination = private_store ? static_cast<ObjectStore&>(*private_store) : *store;
        ro.telegram_public_audio = !private_store && destination.live() && !opt.s3_bucket.empty() && ro.telegram_worker && opt.s3_endpoint.empty();
        if (ro.telegram_public_audio) ro.telegram_audio_bucket = opt.s3_bucket;
        FeedSink sink(sc, destination, *state, run_decisions);
        std::map<std::string, std::unique_ptr<FeedSink>> shard_sinks;
        if (private_store && spec.jetstream_shards) {
            // Scoped lead rounds can replace the live sites, so retain every pinned output queue.
            for (const auto& site : spec.canonical_value.find("sites")->as_array()) {
                const auto id = site.str("site_id");
                auto shard = sc;
                shard.outbox_shard = "jetstream:" + id;
                if (resumable) shard.receipt_site_id = id;
                shard_sinks.emplace(id, std::make_unique<FeedSink>(std::move(shard), destination, *state, run_decisions));
            }
        } else if (!private_store && spec.record_source == "bluesky") {
            for (const auto& site : spec.sites) {
                if (site.seeds.size() != 1 || !site.seeds.front().jetstream || !site.seeds.front().jetstream->daily_cap)
                    continue;
                auto shard = sc;
                shard.bluesky_watch = bluesky_state_watch(spec, site);
                shard.daily_cap = *site.seeds.front().jetstream->daily_cap;
                if (resumable && spec.jetstream_shards) shard.receipt_site_id = site.site_id;
                shard_sinks.emplace(site.site_id, std::make_unique<FeedSink>(std::move(shard), destination, *state, run_decisions));
            }
        }
        if (spec.record_source == "bluesky" || !sc.publication_pin.empty()) {
            try { sink.check_source(spec.record_source); }
            catch (const SinkRefused& e) { return error_line(e.code(), e.what()); }
        }
        const bool wants_media = std::any_of(spec.sites.begin(), spec.sites.end(),
                                             [](const Site& site) { return site.media.capture; });
        std::optional<MediaAdmissions> admissions;
        const bool scoped_media = opt.mission_media_admissions && private_store != nullptr;
        if (wants_media && (scoped_media || !opt.media_admissions.empty())) {
            try {
                sink.check_source(spec.record_source);
                if (scoped_media) {
                    const auto directory = opt.state + "/missions/" + private_collection;
                    admissions.emplace(directory + "/media-admissions.json", private_collection);
                } else {
                    admissions.emplace(opt.media_admissions);
                }
                ro.media_admissions = &*admissions;
                ro.media_store = &destination;
                ro.media_spool_directory = opt.state;
            } catch (const std::exception&) {
                // A missing or damaged admissions file leaves ordinary source acquisition available.
            }
        }
        std::string source = spec.record_source;
        std::optional<WatchFileRun> file_run;
        // Each private mission owns its directory, outbox and daily counter.
        // Only producers sharing a standing queue must serialize by source.
        std::mutex private_delivery;
        auto& delivery_gate = private_store ? private_delivery : delivery_mutex(source);
        if (sc.youtube_comment_daily_cap) {
            ro.youtube_comment_room = [&] {
                std::lock_guard<std::mutex> lock(delivery_gate);
                return sink.youtube_comment_room(now_seconds());
            };
        }
        if (source == "telegram") {
            ro.telegram_room = [&] {
                std::lock_guard<std::mutex> lock(delivery_gate);
                return sink.delivery_room(source, now_seconds());
            };
        }
        if ((spec.publisher_articles && spec.publisher_limits) || source == "naver" || alert) {
            ro.article_delivery_room = [&] {
                std::lock_guard<std::mutex> lock(delivery_gate);
                return sink.delivery_room(source, now_seconds());
            };
        }
        if (!private_store && !shard_sinks.empty()) {
            ro.jetstream_room = [&](const Site& site) {
                std::lock_guard<std::mutex> lock(delivery_gate);
                return shard_sinks.at(site.site_id)->delivery_room(source, now_seconds());
            };
        }
        ro.stage_items = [&](const json::Value& first, const json::Array& rest, const RawBody& raw) {
            auto& writer = shard_sinks.empty() ? sink : *shard_sinks.at(first.find("watch")->str("site_id"));
            if (delegation_request) {
                const auto observed = static_cast<long long>(now_seconds());
                auto stage = [&](const json::Value& item) {
                    if (delegation::stage(*state, *delegation_request, item, raw, observed))
                        writer.stage(source, item, {}, raw);
                };
                stage(first);
                for (const auto& item : rest) stage(item);
                return;
            }
            writer.stage(source, first, rest, raw);
            if (!observation_source.is_null()) {
                profiles::observe(*state, observation_source, first, now_seconds());
                for (const auto& item : rest) profiles::observe(*state, observation_source, item, now_seconds());
            }
            if (!file_run) return;
            file_run->stage(first);
            for (const auto& item : rest) file_run->stage(item);
        };
        std::string publication_hold;
        const json::Value* acquisition = nullptr;
        auto drain_writer = [&](FeedSink& writer, const std::string& shard, bool all) {
            auto batch = [&](json::Value receipt) {
                if (spec.jetstream_shards && !shard.empty()) receipt.set("site_id", shard);
                book->credit(spec.watch_id, run_id, receipt);
            };
            try {
                do {
                    auto delivered = writer.drain_one(source, now_seconds(), acquisition);
                    if (delivered.is_null()) break;
                    acquisition = nullptr;
                    if (resumable) continue;
                    const auto& [watch, run] = writer.batch_owner();
                    if (!book->credit(watch, run, delivered)) batch(std::move(delivered));
                } while (all);
            } catch (const SinkRefused& e) {
                json::Value failure = json::Value::object();
                if (publishing) publication_hold = e.code();
                failure.set("refused", e.code());
                batch(std::move(failure));
            } catch (const std::exception&) {
                json::Value failure = json::Value::object();
                failure.set("refused", "delivery_pending");
                batch(std::move(failure));
            }
        };
        auto drain = [&](bool all) {
            std::lock_guard<std::mutex> lock(delivery_gate);
            if (shard_sinks.empty()) drain_writer(sink, "", all);
            else for (const auto& [site, writer] : shard_sinks) drain_writer(*writer, site, all);
        };
        // The runner flushes intermediate arrays to bound memory. The outbox owns the payload.
        ro.on_items = [](auto&&, auto&&) {};
        json::Value receipt;
        if (resumable) {
            if (auto held = state->control_get(ops::acquisition_kind, run_id)) {
                try {
                    receipt = ops::read_acquisition(*held, run_id);
                    if (!spec.owner().matches(receipt) || receipt.str("spec_sha256") != spec.digest)
                        throw std::runtime_error("acquisition checkpoint scope changed");
                } catch (const std::exception&) {
                    return error_line("acquisition_checkpoint_invalid", "audit the state before recovering this run");
                }
            }
        }
        json::Value taken_over, recovered;
        if (receipt.is_null() && !private_store) {
            // Pre-existing Python outbox rows predate publication review.
            auto prior = sc;
            prior.publication_pin.clear();
            FeedSink compatibility(std::move(prior), destination, *state, run_decisions);
            taken_over = take_over_archive(*state, spec, run_decisions, watch_files.has_value(),
                                           [&](const json::Value& item) { compatibility.stage(source, item, {}, RawBody{}); });
        }
        drain(true);
        if (receipt.is_null()) {
            if (!publication_hold.empty())
                return error_line(publication_hold, "resolve the prior publication before collecting");
            if (publishing) {
                const auto mode = private_store ? "mission" : watch_request_max_items > 0 ? "request" : "standing";
                if (auto blocked = publishing->pressure(mode); !blocked.empty())
                    return error_line(blocked, "inspect publication volumes and drain verified evidence before collecting");
            }
            if (!publication_target.empty() && publication::Ledger(*state).full(publishing->limits, publication_target))
                return error_line("publication_backpressure", "drain the publisher before collecting");
            if (watch_files && !private_store) {
                const auto waiting = state->archive_delivery(spec.watch_id);
                if (waiting && !(resumable && waiting->run_id == run_id)) {
                    try { recovered = watch_files->deliver(*state, spec.watch_id); }
                    catch (const std::exception& e) { return error_line("watch_files_pending", e.what()); }
                    if (waiting->run_id == run_id) return recovered;  // the run asked for had already happened
                }
                file_run.emplace(*watch_files, *state, spec, run_id, opt.egress);
            }
            std::jthread spool_delivery;
            // Publish committed outbox rows while a later request in the same run is still in flight.
            if (periodic_spool) {
                spool_delivery = std::jthread([&](std::stop_token stop) {
                    std::condition_variable_any wake;
                    std::mutex mutex;
                    std::unique_lock lock(mutex);
                    while (!stop.stop_requested()) {
                        wake.wait_for(lock, stop, std::chrono::seconds(30), [] { return false; });
                        if (!stop.stop_requested()) drain(false);
                    }
                });
            }
            Runner runner(*transport, *state, *pacer, run_decisions, ro);
            receipt = runner.run(spec, run_id).receipt;
            if (spool_delivery.joinable()) {
                spool_delivery.request_stop();
                spool_delivery.join();
            }
            if (wants_media && !admissions) receipt.set("media_admissions_unavailable", true);
            if (!flight->kept.empty()) receipt.set("decisions_kept", flight->kept);
            if (!taken_over.is_null()) receipt.set("taken_over", std::move(taken_over));
            if (!recovered.is_null()) receipt.set("recovered", std::move(recovered));
            if (resumable && !file_run && !(ro.cancelled && ro.cancelled())) acquisition = &receipt;
            drain(true);
        }
        if (file_run) {
            try {
                const auto written = file_run->finish(receipt, resumable && g_stop);
                if (!written.is_null()) receipt.set("items_file", written.str("items_file"));
            } catch (const std::exception& e) { receipt.set("watch_files_pending", e.what()); }
        }
        json::Value batches(book->end(spec.watch_id, run_id));
        long long written = 0;
        for (const auto& b : batches.as_array()) written += b.integer("written");
        json::Value feed = json::Value::object();
        feed.set("written", written);
        const bool pending = shard_sinks.empty() ? sink.pending(source) :
            std::any_of(shard_sinks.begin(), shard_sinks.end(), [&](const auto& shard) { return shard.second->pending(source); });
        feed.set("delivery_pending", pending);
        feed.set("batches", batches);
        receipt.set("feed", feed);
        // Large private deliveries can leave an entire batch in an idle
        // worker arena after the runner has already released its own rows.
        if (written >= 2000) malloc_trim(0);
        receipt.set("resources", rss_line());
        return receipt;
    }
};

int cmd_check(const std::vector<std::string>& arguments) {
    std::vector<std::string> specs;
    for (const auto& argument : arguments) {
        if (argument == "--any-source") deliver_any_source();
        else if (starts_with(argument, "--")) throw std::runtime_error("unknown option " + argument);
        else specs.push_back(argument);
    }
    int bad = 0;
    for (const auto& path : specs) {
        json::Value line = json::Value::object();
        line.set("spec", path);
        try {
            Spec s = load_spec_file(path);
            line.set("ok", true);
            line.set("watch_id", s.watch_id);
            line.set("record_source", s.record_source);
            line.set("schema", s.schema);
            line.set("sha256", s.digest);
            line.set("sites", static_cast<long long>(s.sites.size()));
            json::Value ids = json::Value::array(), own = json::Value::object();
            const auto now = now_seconds();
            for (const auto& site : s.sites) {
                ids.push(site.site_id);
                if (!site.schedule.empty())
                    own.set(site.site_id, utc_iso(Cron::parse(site.schedule).next_after(now, s.schedule_timezone)));
            }
            line.set("site_ids", std::move(ids));
            line.set("next_run", utc_iso(next_run_after(s, now)));
            if (own.size()) line.set("site_next_runs", std::move(own));
            if (s.jetstream_shards) line.set("jetstream_shared_preflight", true);
            json::Value native = json::Value::array();
            for (const auto& site : s.sites)
                for (const auto& seed : site.seeds)
                    if (!seed_kind_native(seed.kind)) native.push(site.site_id + ":" + seed.kind);
            if (native.size()) line.set("not_native", native);
            if (const auto why = undeliverable_source(s.record_source); !why.empty()) throw std::runtime_error(why);
        } catch (const std::exception& e) {
            line.set("ok", false);
            line.set("error", e.what());
            ++bad;
        }
        emit(line);
    }
    return bad ? 1 : 0;
}

int cmd_run(Options o) {
    Core core(o);
    std::vector<std::future<json::Value>> runs;
    for (const auto& path : core.opt.specs)
        runs.push_back(std::async(std::launch::async, [&core, path] {
            return core.run_spec(load_spec_file(path), core.opt.run_id, {}, {}, {}, 0, {}, {}, /*resumable=*/false);
        }));
    int bad = 0;
    for (size_t i = 0; i < runs.size(); ++i) {
        try {
            emit(runs[i].get());
        } catch (const std::exception& e) {
            emit(error_line(core.opt.specs[i], e.what()));
            ++bad;
        }
    }
    return bad ? 1 : 0;
}

const std::vector<std::string>& request_sources(const Options& o) {
    return o.watch_request_sources.empty() ? o.allow_sources : o.watch_request_sources;
}

// Two requests of one second would share the item count kept under the run id.
std::string request_run_id() {
    static std::mutex lock;
    static double last = 0;
    std::lock_guard<std::mutex> guard(lock);
    last = std::max(std::floor(now_seconds()), last + 1);
    return utc_stamp(last);
}

// Runs one ghimera.watch-request/1 file; throws when it can't be admitted.
json::Value answer_request(Core& core, const std::string& path) {
    constexpr size_t max_bytes = 200'000;
    const auto text = read_file(path);
    if (text.size() > max_bytes) throw std::runtime_error("the request is over " + std::to_string(max_bytes) + " bytes");
    const auto request = watch_request_from_value(json::parse(text));
    const auto& allowed = request_sources(core.opt);
    if (std::find(allowed.begin(), allowed.end(), request.spec.record_source) == allowed.end())
        throw std::runtime_error("record_source '" + request.spec.record_source + "' is not one of [" + join(allowed, ", ") + "]");
    const double deadline = now_seconds() + request.deadline_seconds;
    const auto expired = [deadline] { return now_seconds() >= deadline; };
    const auto receipt = core.run_spec(request.spec, request_run_id(), expired, {}, [deadline] { return std::max(0.0, deadline - now_seconds()); },
                                       request.max_items, {}, expired, /*resumable=*/false);
    auto answer = json::Value::object();
    answer.set("request_id", request.id);
    answer.set("requested_by", request.requested_by);
    for (const auto& [name, value] : receipt.members()) answer.set(name, value);
    if (expired()) {
        answer.set("failed", "deadline");
        answer.set("detail", "not finished in " + std::to_string(static_cast<long long>(request.deadline_seconds)) + "s");
    }
    return answer;
}

json::Value refused_request(const std::string& path, const std::string& why) {
    auto line = json::Value::object();
    line.set("request", std::filesystem::path(path).filename().string());
    line.set("refused", py_prefix(why, 400));
    return line;
}

int cmd_request(Options o) {
    if (o.specs.size() != 1) throw std::runtime_error("request takes one ghimera.watch-request/1 file");
    Core core(o);
    try {
        emit(answer_request(core, o.specs.front()));
    } catch (const std::exception& e) {
        emit(refused_request(o.specs.front(), e.what()));
        return 1;
    }
    return 0;
}

// The request files in the folder that are not still being written, by name.
std::vector<std::filesystem::path> waiting_requests(const std::string& directory) {
    std::vector<std::filesystem::path> files;
    const auto settled = std::filesystem::file_time_type::clock::now() - std::chrono::seconds(1);
    std::error_code error;
    for (std::filesystem::directory_iterator entry(directory, error), end; !error && entry != end; entry.increment(error)) {
        std::error_code gone;
        if (entry->path().extension() == ".json" && entry->is_regular_file(gone) && entry->last_write_time(gone) <= settled && !gone)
            files.push_back(entry->path());
    }
    std::sort(files.begin(), files.end());
    return files;
}

int cmd_serve(Options o) {
    if (o.specs_dir.empty()) throw std::runtime_error("--specs DIR is required");
    if (!o.requests_dir.empty()) {
        if (!std::filesystem::is_directory(o.requests_dir)) throw std::runtime_error("--requests " + o.requests_dir + " is not a folder");
        make_dirs(o.requests_dir + "/done", 0700);
    }
    constexpr int max_requests = 4;
    Core core(o);
    signal(SIGTERM, on_signal);
    signal(SIGINT, on_signal);
    struct Job {
        std::thread thread;
        std::shared_ptr<std::atomic<bool>> done;
    };
    std::map<std::string, Job> watches, requests;
    std::mutex out_mu;
    const auto say = [&](const json::Value& line) {
        std::lock_guard<std::mutex> guard(out_mu);
        emit(line);
    };
    const auto start = [](std::map<std::string, Job>& jobs, const std::string& id, std::function<void()> work) {
        auto done = std::make_shared<std::atomic<bool>>(false);
        jobs.emplace(id, Job{std::thread([work = std::move(work), done] { work(); done->store(true); }), done});
    };
    const auto reap = [](std::map<std::string, Job>& jobs) {
        std::erase_if(jobs, [](auto& entry) {
            if (!entry.second.done->load()) return false;
            entry.second.thread.join();
            return true;
        });
    };
    struct {  // answered requests that could not be moved: never read again
        std::mutex lock;
        std::set<std::string> names;
        void add(const std::string& name) { std::lock_guard<std::mutex> guard(lock); names.insert(name); }
        bool contains(const std::string& name) { std::lock_guard<std::mutex> guard(lock); return names.contains(name); }
    } stuck;
    WatchBook book;
    double last_scan = 0;
    while (!g_stop) {
        const double now = now_seconds();
        const bool first = last_scan == 0;
        if (first || now - last_scan >= 60) {
            last_scan = now;
            for (const auto& line : book.update(load_watch_folder(core.opt.specs_dir, [&](const auto& path, const auto& why) {
                     say(error_line(path, why));
                 }), now)) say(line);
        }
        reap(watches);
        reap(requests);
        std::vector<WatchBook::Fire> fires;
        if (!o.once) fires = book.due(now, [&](const std::string& id) { return watches.contains(id); });
        else if (first) for (const auto& [id, spec] : book.watches()) fires.push_back({spec, now});  // every spec now, once
        for (auto& fire : fires) {
            const auto id = fire.spec.watch_id;
            start(watches, id, [&core, &say, spec = std::move(fire.spec), at = fire.at] {
                try { say(core.run_spec(spec, utc_stamp(at), {}, {}, {}, 0, {}, {}, /*resumable=*/false)); }
                catch (const std::exception& e) { say(error_line(spec.watch_id, e.what())); }
            });
        }
        if (!o.requests_dir.empty()) {
            for (const auto& path : waiting_requests(o.requests_dir)) {
                const auto name = path.filename().string();
                if (requests.size() >= max_requests) break;
                if (requests.contains(name)) continue;
                if (stuck.contains(name)) continue;
                start(requests, name, [&core, &say, &stuck, path, name] {
                    try { say(answer_request(core, path.string())); }
                    catch (const std::exception& e) { say(refused_request(path.string(), e.what())); }
                    std::error_code error;
                    std::filesystem::rename(path, path.parent_path() / "done" / name, error);
                    if (!error) return;
                    say(error_line(path.string(), "answered, but it can't be moved to done: " + error.message()));
                    stuck.add(name);
                });
            }
        }
        if (o.once && watches.empty() && requests.empty()) break;
        std::this_thread::sleep_for(std::chrono::milliseconds(500));
    }
    for (auto* jobs : {&watches, &requests})  // SIGTERM finishes the runs in flight
        for (auto& [id, job] : *jobs) job.thread.join();
    return 0;
}

json::Value collection_capabilities(const Options& o, bool text_streams, const Worker* worker, const docs::Documents* documents) {
    json::Value capabilities = json::Value::object();
    const bool searches = (!o.search.empty() && o.replay.empty()) || (worker && worker->supports("ground_search"));
    capabilities.set("api", "ghimera.collection/1");
    capabilities.set("configurations", json::Array{"ghimera.watch/1", "ghimera.watch/2"});
    capabilities.set("modes", json::Array{"mission", "standing"});
    json::Array seeds{"item", "feed", "list", "sitemap", "records", "index", "api", "youtube_atom",
                      "naver_search", "naver_rss", "naver_section", "first_alert", "ranked_html"};
    if (text_streams) seeds.emplace_back("jetstream");
    const bool telegram = o.replay.empty() && worker && worker->supports("telegram_poll");
    if (telegram) seeds.emplace_back("telegram");
    capabilities.set("seeds", std::move(seeds));
    capabilities.set("jetstream", text_streams);
    capabilities.set("jetstream_shards", text_streams);
    capabilities.set("jetstream_shared_preflight", text_streams);
    capabilities.set("telegram", telegram);
    capabilities.set("navigation", json::Array{"links", "pagination", "backfill", "revisits", "conversations", "sitemaps"});
    capabilities.set("discord_public_pages", true);
    capabilities.set("discord_public_messages", true);
    capabilities.set("discord_public_replies", true);
    capabilities.set("discord_public_pagination", true);
    capabilities.set("discord_structured_replay", !o.replay.empty());
    capabilities.set("outputs", json::Array{item_schema()});
    capabilities.set("deferred_mission_start", true);
    capabilities.set("ranked_html", true);
    capabilities.set("mission_recipe_rounds", true);
    capabilities.set("mission_site_promotion", true);
    capabilities.set("workload_metrics", true);
    capabilities.set("parallel_standing", o.parallel_standing);
    capabilities.set("parallel_standing_sources", o.parallel_standing_sources);
    capabilities.set("checkpoint_standing_on_stop", o.checkpoint_standing_on_stop);
    capabilities.set("standing_slots", o.standing_slots);
    capabilities.set("parallel_outlet_standing", o.parallel_outlet_standing());
    capabilities.set(compat::boards::parallel, o.parallel_board_standing);
    capabilities.set("parallel_private_mission", o.parallel_standing && o.parallel_standing_sources);
    capabilities.set("youtube_comment_visits", true);
    capabilities.set("youtube_priority_comment_visits", true);
    capabilities.set("youtube_comment_daily_cap", o.youtube_comment_daily_cap);
    capabilities.set("youtube_video_enrichment", true);
    capabilities.set("single_hop_capture", true);
    capabilities.set("private_original_response", true);
    capabilities.set("mission_site_resolution", true);
    capabilities.set("configuration_preflight", true);
    capabilities.set("profiles", "ghimera.profiles/1");
    capabilities.set(compat::boards::standing_origin, o.standing_board_origin());
    capabilities.set("conditional_original_response", true);
    capabilities.set("recover_unobserved_captures", true);
    capabilities.set("capture_revalidation_history", true);
    capabilities.set("watch_requests", !o.watch_request_sources.empty());
    capabilities.set("grounding", searches);
    const bool renders = !o.browser.empty() || (worker && worker->supports("render"));
    capabilities.set("render_html", renders);
    capabilities.set("dynamic", !o.browser.empty());
    capabilities.set("search_seeds", searches);
    capabilities.set("attended_browser", (!o.attended_browser.empty() && o.replay.empty()) || (worker && worker->supports("attended_page")));
    capabilities.set("tor", !o.tor_proxy.empty());
    for (const char* name : {"thread_recipes", "sessions", "explore", "read_linked", "keep", "crawl_delay", "json_feed",
                             "ordinary_sitemaps", "render_when_needed", "selector_health", "open_web_search", "references"}) capabilities.set(name, true);
    const bool worker_reads = worker && worker->supports("read_document");
    capabilities.set("read_document", worker_reads || documents);
    if (!worker_reads || worker->document_policy_digests()) {  // an older worker does not say which policies it has
        auto policies = worker_reads ? *worker->document_policy_digests() : json::Array{};
        if (documents) policies.push_back(documents->digest());
        if (worker_reads || documents) capabilities.set("document_policy_digests", std::move(policies));
    }
    capabilities.set("read_pictures", documents && documents->reads_pictures());
    capabilities.set("watch_media", !o.media_admissions.empty());
    capabilities.set("mission_media_admissions", o.mission_media_admissions);
    capabilities.set("publisher_articles", true);
    capabilities.set("publisher_extraction_profiles", true);
    capabilities.set("publisher_comment_profiles", true);
    capabilities.set("publisher_html_comments", true);
    capabilities.set("publisher_comment_pagination", true);
    capabilities.set("publisher_json_comments", true);
    capabilities.set("publisher_comment_revisits", true);
    capabilities.set("publisher_render_html", renders);
    capabilities.set("list_query_pagination", true);
    capabilities.set("publisher_run_limits", true);
    capabilities.set("naver", true);
    capabilities.set("naver_comments", true);
    capabilities.set("first_alert_http", true);
    capabilities.set("first_alert_pageviews", true);
    capabilities.set("first_alert_wikimedia_edits", true);
    capabilities.set("first_alert_aircraft", true);
    capabilities.set("first_alert_maritime", o.replay.empty() && worker && worker->supports("aisstream_window"));
    capabilities.set("publisher_refresh", o.reload_decisions);
    capabilities.set("publisher_refresh_preview", o.reload_decisions);
    capabilities.set("publisher_extraction_refresh", o.reload_decisions);
    capabilities.set("publisher_pdf", (documents && documents->reads_pdf()) || (worker && worker->supports("publisher_pdf")));
    auto native = json::Value::array();
    if (o.detect_languages) native.push("detect_language");
    if (documents) native.push("read_document");
    if (documents && documents->reads_pdf()) native.push("pdf_text");
    if (!o.search.empty() && o.replay.empty()) native.push("ground_search");
    if (!o.browser.empty() && o.replay.empty()) native.push("render");
    if (!o.attended_browser.empty() && o.replay.empty()) native.push("attended_page");
    capabilities.set("native_operations", std::move(native));
    json::Value ops = json::Value::array();
    if (worker) for (const auto& op : worker->ops()) ops.push(op);
    capabilities.set("worker_operations", ops);
    capabilities.set("worker_state", o.worker.empty() ? "unconfigured" : worker ? "ready" : "recovering");
    return capabilities;
}

struct RecipeRouteChecks {
    json::Value seed_refusals = json::Value::array();
    json::Value credential_refusals = json::Value::array();

    bool ready() const { return seed_refusals.size() == 0 && credential_refusals.size() == 0; }
};

RecipeRouteChecks check_recipe_routes(const Spec& spec, const Decisions& decisions) {
    RecipeRouteChecks result;
    for (const auto& site : spec.sites) {
        for (size_t i = 0; i < site.seeds.size(); ++i) {
            const auto& seed = site.seeds[i];
            auto refuse = [&](json::Value& refusals, const char* target, const std::string& reason) {
                auto row = json::Value::object();
                row.set("site_id", site.site_id);
                row.set("seed", i + 1);
                row.set("target", target);
                row.set("reason", reason);
                refusals.push(std::move(row));
            };
            auto check = [&](const std::string& url, const std::string& decision, const char* target, bool api) {
                const auto gate = decisions.gate(spec.record_source, url_host(url), decision);
                if (!gate.ok || (api && !gate.api_terms))
                    refuse(result.seed_refusals, target, gate.ok ? "api_terms_required" : gate.code);
            };
            auto credential = [&](const std::string& binding, const char* target) {
                if (!read_api_secret(binding)) refuse(result.credential_refusals, target, "api_credential_unavailable");
            };
            const bool cloudflare = site.first_alert && site.first_alert->provider == "cloudflare";
            check(seed.url, site.terms_decision, "seed", seed.api || seed.jetstream || seed.telegram || cloudflare);
            if (site.publisher_comments && site.publisher_comments->json) {
                const auto& comments = *site.publisher_comments->json;
                if ((i == 0 && !comments.host.empty()) || (comments.host.empty() && !comments.terms_decision.empty()))
                    check(comments.host.empty() ? seed.url : "https://" + comments.host,
                          comments.terms_decision.empty() ? site.terms_decision : comments.terms_decision,
                          "publisher_comments", false);
            }
            if (seed.api) credential(seed.api->credential_env, "seed");
            if (cloudflare) credential(site.first_alert->credential_env, "seed");
            if (seed.jetstream)
                check(seed.jetstream->profile_url, seed.jetstream->profile_terms_decision, "profile", true);
            if (!seed.youtube_atom) continue;
            const auto& atom = *seed.youtube_atom;
            if (const auto& comments = atom.comments) {
                check(comments->threads_url, comments->terms_decision, "comment_threads", true);
                if (comments->reply_pages_per_visit > 0)
                    check(comments->replies_url, comments->terms_decision, "comment_replies", true);
                credential(comments->api.credential_env, "comments");
            }
            if (const auto& enrichment = atom.enrichment) {
                check(enrichment->videos_url, enrichment->terms_decision, "videos", true);
                check(enrichment->channels_url, enrichment->terms_decision, "channels", true);
                credential(enrichment->api.credential_env, "enrichment");
            }
        }
    }
    return result;
}

json::Value saved_lead_refusals(const Spec& spec, const json::Value& run, const Decisions& decisions) {
    auto refused = json::Value::array();
    const auto* leads = run.find("leads");
    if (!leads) return refused;
    const auto* capture = run.find("capture");
    if (!leads->is_array() || !leads->size() || leads->size() > 100 || (capture && leads->size() != 1)) {
        auto row = json::Value::object();
        row.set("reason", "invalid_saved_leads");
        refused.push(std::move(row));
        return refused;
    }
    const auto* response_only = capture ? capture->find("response_only") : nullptr;
    for (size_t i = 0; i < leads->size(); ++i) {
        const auto& lead = leads->as_array()[i];
        const auto url = lead.str("url");
        const auto admission = mission_lead_scope(spec, lead.str("site_id"), url, capture != nullptr);
        auto row = json::Value::object();
        row.set("lead", i + 1);
        if (admission.refusal) {
            row.set("reason", admission.refusal);
        } else {
            const auto& site = *admission.site;
            const bool public_scope = (response_only && response_only->as_bool()) ||
                (!capture && (spec.publisher_articles || site.render_html));
            const auto host = public_scope ? public_http_host(url) : url_host(url);
            row.set("site_id", site.site_id);
            if (host.empty() || !is_http_url(url)) {
                row.set("reason", "invalid_url");
            } else {
                const auto gate = decisions.gate(spec.record_source, host, site.terms_decision);
                if (gate.ok) continue;
                row.set("reason", gate.code);
            }
        }
        refused.push(std::move(row));
    }
    return refused;
}

const char* preflight_refusal(const Options& o, const Spec& spec, const json::Value& capabilities,
                              bool mission, bool watch_request = false, bool delivery_only = false) {
    if (!undeliverable_source(spec.record_source).empty()) return "source_not_deliverable";
    if (std::find(o.allow_sources.begin(), o.allow_sources.end(), spec.record_source) == o.allow_sources.end())
        return "source_not_allowed";
    if (watch_request &&
        std::find(o.watch_request_sources.begin(), o.watch_request_sources.end(), spec.record_source) ==
            o.watch_request_sources.end())
        return "watch_request_source_not_allowed";
    if ((!mission || watch_request) && !o.raw_store && artifacts::needs_originals(spec))
        return "artifact_requires_raw_store";
    if ((!mission || watch_request) && spec.wants_board_origin() && !o.standing_board_origin())
        return compat::boards::origin_required;
    return delivery_only ? nullptr : recipe_capability_refusal(spec, capabilities, mission);
}

json::Value inspect_saved_collections(State& state, const Options& o, const json::Value& capabilities,
                                      const Decisions& decisions, bool& ready) {
    auto checks = json::Value::array();
    const double now = now_seconds();
    state.visit_saved_collections([&](const auto& id, const auto& saved, const auto& current,
                                      const auto& pending, const auto& active) {
        auto row = json::Value::object();
        row.set("collection_id", id);
        try {
            const auto collection = json::parse(saved);
            const auto mode = collection.str("mode");
            if (mode != "standing" && mode != "mission") throw std::invalid_argument("invalid collection mode");
            const auto status = collection.str("state");
            row.set("mode", mode);
            row.set("state", status);
            const bool mission = mode == "mission";
            const bool watch_request = collection.integer("max_items") > 0;
            const bool standing_output = !mission || watch_request;
            if (watch_request) row.set("watch_request", true);
            if (collection.has("active_run") && active.empty()) throw std::invalid_argument("missing saved run");
            const auto run = active.empty() ? json::Value() : json::parse(active);
            const bool scheduled = status == "active" || status == "paused" || status == "held" || status == "awaiting_round";
            const auto* delivery = run.find("delivery_only");
            const auto* deadline = collection.find("deadline");
            const bool expired = mission && deadline && deadline->as_number() <= now && !collection.has("put_off_at");
            if (expired && active.empty()) return;  // The scheduler only needs to close this mission.
            const bool delivery_only = expired || (!scheduled && delivery && delivery->as_bool());

            auto inspect = [&](const std::string& bytes, const std::string& revision, bool next) {
                auto check = row;
                if (!revision.empty()) check.set("revision", revision);
                check.set("pending", next);
                try {
                    const auto stored = json::parse(bytes);
                    const auto* recipe = watch_request ? &stored : stored.find("spec");
                    if (!recipe) throw std::invalid_argument("missing pinned recipe");
                    const auto spec = spec_from_value(*recipe);
                    const auto digest = next ? stored.str("spec_sha256") : collection.str("spec_sha256");
                    const bool digest_matches = digest.empty() || spec.digest == digest;
                    const auto* reason = digest_matches
                        ? preflight_refusal(o, spec, capabilities, mission, watch_request, delivery_only && !next)
                        : "saved_recipe_digest_mismatch";
                    if (!reason && standing_output && pending_prefix_change(state, o, spec.record_source))
                        reason = "standing_prefix_change_pending";
                    auto routes = delivery_only && !next ? RecipeRouteChecks{} : check_recipe_routes(spec, decisions);
                    auto leads = mission && !delivery_only && !next
                        ? saved_lead_refusals(spec, run, decisions) : json::Value::array();
                    const bool ok = reason == nullptr && routes.ready() && leads.size() == 0;
                    check.set("watch_id", spec.watch_id);
                    check.set("record_source", spec.record_source);
                    check.set("spec_sha256", spec.digest);
                    check.set("protected_destination_required", standing_output && spec.output().supports_restricted_origin() &&
                              (o.raw_store || spec.wants_board_origin()));
                    check.set("reason", reason ? json::Value(reason) : json::Value());
                    check.set("seed_refusals", std::move(routes.seed_refusals));
                    check.set("credential_refusals", std::move(routes.credential_refusals));
                    check.set("lead_refusals", std::move(leads));
                    if (!next && collection.has("active_run")) check.set("active_run_id", collection.str("active_run"));
                    check.set("ok", ok);
                    ready = ready && ok;
                } catch (const std::exception&) {
                    check.set("reason", "invalid_saved_recipe");
                    check.set("ok", false);
                    ready = false;
                }
                checks.push(std::move(check));
            };
            inspect(current, collection.str("revision"), false);
            if (const auto next = collection.str("pending_revision"); !next.empty())
                inspect(pending, next, true);
        } catch (const std::exception&) {
            row.set("reason", "invalid_saved_collection");
            row.set("ok", false);
            ready = false;
            checks.push(std::move(row));
        }
    });
    return checks;
}

int cmd_preflight(const Options& o) {
    if (o.allow_sources.empty() || o.decisions.empty())
        throw std::runtime_error("--allow-sources and --decisions are required");
    if (!o.specs.empty() && !o.specs_dir.empty())
        throw std::runtime_error("use --specs DIR or individual recipe files");
    if (o.board_origin_spool && std::filesystem::exists(std::filesystem::symlink_status(o.out)))
        State::prepare_directory(o.out, false, "BBS output spool");
    auto paths = o.specs;
    if (!o.specs_dir.empty()) {
        for (const auto& entry : std::filesystem::directory_iterator(o.specs_dir))
            if (entry.path().extension() == ".toml" && entry.is_regular_file())
                paths.push_back(entry.path().string());
        std::sort(paths.begin(), paths.end());
    }
    const auto catalog = profiles::installed(o.specs_dir);
    if (paths.empty() && catalog.plans.empty() && (!o.specs_dir.empty() || o.preflight_state.empty()))
        throw std::runtime_error("no recipes to check");

    Decisions decisions;
    for (const auto& file : o.decisions) decisions.load_file(file);
    std::unique_ptr<Worker> worker;
    const auto service = o.service.empty() ? ServiceSettings{} : read_service_settings(toml_to_json(read_file(o.service)));
    if (o.delivery_queue.empty() && service.resources && service.resources->delivery_limit())
        throw std::runtime_error("service.resources.max_delivery_backlog needs --delivery-queue");
    if (!o.delivery_queue.empty()) load_delivery_file(o.delivery_queue);
    if (!o.worker_pool.empty()) read_worker_pool(toml_to_json(read_file(o.worker_pool)));
    if (!o.worker.empty()) {
        try { worker = std::make_unique<Worker>(py_split(o.worker)); }
        catch (const std::exception&) { /* Report unavailability alongside each recipe. */ }
    }
    std::unique_ptr<docs::Documents> documents;
    if (!o.documents.empty()) documents = docs::load_documents(o.documents);
    json::Value search_status = "unconfigured";
    bool search_ready = true;
    if (!o.records.empty()) load_records_file(o.records);
    if (!o.browser.empty()) {
        auto browser = open_sealed_browser(o.browser);
        if (o.native_only) deployment::browser(browser->policy());
    }
    if (o.native_only && documents) deployment::isolator(documents->settings().bubblewrap);
    if (o.native_only && !o.sealed_pages.empty())
        deployment::isolator(read_sealed_pages(toml_to_json(read_file(o.sealed_pages))).bubblewrap);
    if (!o.attended_browser.empty()) open_attended_browser(o.attended_browser);
    if (!o.search.empty()) {
        CurlServiceWire services;
        const auto missing = Searcher(load_search_file(o.search, o.tor_proxy, kept_pages(o)), services).missing_credentials();
        search_ready = missing.empty();
        search_status = search_ready ? "ready" : "no credential in $" + join(missing, ", $");
    }
    const bool text_streams = o.replay.empty() ? CurlTransport().text_streams() : ReplayTransport(o.replay).text_streams();
    const auto capabilities = collection_capabilities(o, text_streams, worker.get(), documents.get());
    const auto worker_status = o.worker.empty() ? "unconfigured" : worker ? "ready" : "unavailable";
    bool ready = (o.worker.empty() || worker != nullptr) && search_ready;
    std::optional<publication::Policy> publishing;
    if (!o.publication_file.empty())
        publishing = publication::open(o.publication_file, o.preflight_state.empty() ? o.state : o.preflight_state, o.out);
    std::unique_ptr<State> state;
    bool legacy_watch = false;
    if (!o.preflight_state.empty()) {
        try {
            state = std::make_unique<State>(o.preflight_state, false, true);
            legacy_watch = publication::Ledger(*state).legacy_watch();
        }
        catch (const std::exception&) { ready = false; }
    }
    auto checks = json::Value::array();
    for (const auto& path : paths) {
        auto row = json::Value::object();
        row.set("recipe", std::filesystem::path(path).stem().string());
        try {
            const auto spec = load_spec_file(path);
            if (publishing) publication::preflight(*publishing, "standing", spec, o.raw_store || spec.publisher_articles);
            const auto* standing = preflight_refusal(o, spec, capabilities, false);
            const bool prefix_pending = !standing && state && !legacy_watch &&
                                        pending_prefix_change(*state, o, spec.record_source);
            if (prefix_pending) standing = "standing_prefix_change_pending";
            const auto* mission = preflight_refusal(o, spec, capabilities, true);
            auto routes = check_recipe_routes(spec, decisions);
            const bool ok = !prefix_pending && (!standing || !mission) && routes.ready();
            row.set("watch_id", spec.watch_id);
            row.set("record_source", spec.record_source);
            row.set("spec_sha256", spec.digest);
            row.set("sites", spec.sites.size());
            row.set("protected_destination_required", spec.output().supports_restricted_origin() &&
                    (o.raw_store || spec.wants_board_origin()));
            row.set("standing_refusal", standing ? json::Value(standing) : json::Value());
            row.set("mission_refusal", mission ? json::Value(mission) : json::Value());
            row.set("seed_refusals", std::move(routes.seed_refusals));
            row.set("credential_refusals", std::move(routes.credential_refusals));
            row.set("ok", ok);
            ready = ready && ok;
        } catch (const publication::Refusal& e) {
            row.set("ok", false);
            row.set("reason", e.what());
            ready = false;
        } catch (const std::exception&) {
            row.set("ok", false);
            row.set("reason", "invalid_recipe");
            ready = false;
        }
        checks.push(std::move(row));
    }
    auto result = json::Value::object();
    result.set("schema", "ghimera.collection-preflight/1");
    if (!o.gateway.empty()) {
        CurlServiceWire wire;
        result.set("gateway",GatewayStatus(gateway_settings(o.gateway),wire).describe());
    }
    std::optional<research::Recipe> base;
    if (o.native_only && !service.research.is_null()) {
        auto config = record::read("CollectionServiceConfig", service.research);
        base = research::RunService::read_base(*config.find("command"));
        deployment::research_tools(*base, o.documents);
        if (record::given(config, "corpus"))
            deployment::store(corpus::read_corpus_config(*config.find("corpus")));
        else if (research::uses_store(*base))
            throw std::invalid_argument("research.corpus is required for the selected research recipe");
    }
    if (!catalog.plans.empty()) {
        auto preview = catalog.preview();
        for (const auto& [id, plan] : catalog.plans) {
            auto& row = *preview.find("profiles")->find(id);
            const auto* reason = preflight_refusal(o, plan.spec, capabilities, plan.mode != "standing");
            if (plan.mode == "research" && !reason) {
                const auto* command = service.research.find("command");
                if (!command) reason = "research_service_required";
                else {
                    const auto most = command->integer("max_input_bytes");
                    if (!base) base = research::RunService::read_base(*command);
                    research::RunService::derive(plan, *base, service.research_source, most);
                }
            }
            const auto routes = check_recipe_routes(plan.spec, decisions);
            if (reason) row.set("reason", reason);
            row.set("seed_refusals", routes.seed_refusals);
            row.set("credential_refusals", routes.credential_refusals);
            row.set("ok", !reason && routes.ready());
            ready = ready && !reason && routes.ready();
        }
        result.set("catalog", preview);
    }
    if (!o.preflight_state.empty()) {
        try {
            if (!state) throw std::runtime_error("saved state unavailable");
            result.set("saved_collections", legacy_watch ? json::Value::array() :
                           inspect_saved_collections(*state, o, capabilities, decisions, ready));
            result.set("watch_only_state", legacy_watch);
            publication::Ledger ledger(*state);
            result.set("migration", publication::preview(ledger, o.out, o.prior_out,
                                                         publishing ? &*publishing : nullptr, o.watch_out));
        }
        catch (const std::exception&) {
            result.set("state_refusal", "saved_state_unavailable");
            ready = false;
        }
    }
    auto inbox = json::Value::array();
    const std::set<std::string> request_sources(o.watch_request_sources.begin(), o.watch_request_sources.end());
    for (const auto& source : request_sources) {
        const bool allowed = std::find(o.allow_sources.begin(), o.allow_sources.end(), source) != o.allow_sources.end();
        auto row = json::Value::object();
        row.set("record_source", source);
        row.set("protected_destination_required", record_contract(source).supports_restricted_origin() && o.raw_store);
        row.set("ok", allowed);
        if (!allowed) row.set("reason", "source_not_allowed");
        inbox.push(std::move(row));
        ready = ready && allowed;
    }
    result.set("watch_requests", std::move(inbox));
    result.set("ok", ready);
    result.set("worker", worker_status);
    result.set("native_operations", *capabilities.find("native_operations"));
    result.set("runtime", deployment::operations(*capabilities.find("native_operations"), o.native_only,
               !o.worker.empty(), !o.sealed_pages.empty(), publishing.has_value(), !o.delivery_queue.empty(),
               !o.s3_bucket.empty(), service.research));
    result.set("search", std::move(search_status));
    result.set("recipes", std::move(checks));
    if (publishing) {
        State db(publishing->state,false,true);
        result.set("publication", publication::Ledger(db).status(publishing->limits));
    }
    result.set("standing_spool_prefix", o.local_spool() ? json::Value(o.prefix) : json::Value());
    auto overrides = json::Value::object();
    for (const auto& [source, prefix] : o.source_prefixes) overrides.set(source, prefix);
    result.set("standing_spool_source_prefixes", std::move(overrides));
    emit(result);
    return ready ? 0 : 1;
}

// The options in force, for the settings report and to tell whether they changed over a restart. Files are
// named with a digest; of a helper's command only the program is shown, since its arguments are its own.
json::Value options_in_force(const Options& o) {
    auto v = json::Value::object();
    const auto text = [&](const char* name, const std::string& value) { if (!value.empty()) v.set(name, value); };
    const auto file = [&](const char* name, const std::string& path) {
        if (path.empty()) return;
        auto one = json::Value::object();
        one.set("path", path);
        one.set("sha256", sha256_hex(read_file(path)));
        v.set(name, std::move(one));
    };
    v.set("version", kVersion);
    if (!names().file.empty()) {
        auto one = json::Value::object();
        one.set("path", names().file);
        one.set("sha256", names().sha256);
        v.set("names", std::move(one));
    }
    text("state", o.state);
    text("out", o.out);
    text("s3_bucket", o.s3_bucket);
    text("s3_region", o.s3_region);
    text("s3_endpoint_host", o.s3_endpoint.empty() ? "" : url_host(o.s3_endpoint));
    text("prefix", o.prefix);
    text("egress", o.egress);
    text("specs", o.specs_dir);
    text("person_ruling", o.person_ruling);
    text("tor_proxy", o.tor_proxy);
    text("media_admissions", o.media_admissions);
    text("worker", o.worker.empty() ? "" : py_split(o.worker).front());
    file("delivery_queue", o.delivery_queue);
    if (!o.publication_file.empty()) file("publication", o.publication_file);
    file("credentials", o.credentials);
    if (o.native_only) v.set("native_only", true);
    file("worker_pool", o.worker_pool);
    file("sealed_pages", o.sealed_pages);
    file("source_versions", o.source_versions);
    file("documents", o.documents);
    file("gateway_status", o.gateway);
    file("search", o.search);
    file("browser", o.browser);
    file("attended_browser", o.attended_browser);
    auto decisions = json::Value::array();
    for (const auto& path : o.decisions) decisions.push(path);  // these may change while the service runs
    v.set("decisions", std::move(decisions));
    auto prefixes = json::Value::object();
    for (const auto& [source, prefix] : o.source_prefixes) prefixes.set(source, prefix);
    v.set("source_prefixes", std::move(prefixes));
    v.set("test_servers", json::Array(o.test_servers.begin(), o.test_servers.end()));
    v.set("allow_sources", json::Array(o.allow_sources.begin(), o.allow_sources.end()));
    v.set("watch_request_sources", json::Array(o.watch_request_sources.begin(), o.watch_request_sources.end()));
    v.set("daily_cap", o.daily_cap);
    v.set("youtube_comment_daily_cap", o.youtube_comment_daily_cap);
    v.set("workers", o.workers);
    v.set("max_requests", o.max_requests);
    v.set("requests_per_second", o.requests_per_second);
    v.set("standing_slots", o.standing_slots);
    v.set("raw_store", o.raw_store);
    v.set("reload_decisions", o.reload_decisions);
    if (o.detect_languages) v.set("detect_languages", true);
    v.set("requests_under_decision", o.requests_under_decision);
    v.set("parallel_standing", o.parallel_standing);
    v.set("parallel_standing_sources", o.parallel_standing_sources);
    v.set(compat::boards::parallel, o.parallel_board_standing);
    v.set("checkpoint_standing_on_stop", o.checkpoint_standing_on_stop);
    v.set("mission_media_admissions", o.mission_media_admissions);
    v.set(compat::boards::private_spool, o.board_origin_spool);
    return v;
}

int cmd_api(const Options& o) {
    if (o.specs_dir.empty() || o.socket.empty()) throw std::runtime_error("--specs and --socket are required");
    if (o.allow_sources.empty()) throw std::runtime_error("--allow-sources is required for API mode");
    auto settings = o.service.empty() ? ServiceSettings{} : read_service_settings(toml_to_json(read_file(o.service)));
    settings.options = options_in_force(o);
    settings.state_directory = o.state;
    if (!settings.research.is_null()) {  // Bind the research credentials before starting a worker.
        std::shared_ptr<publication::Research> publisher;
        if (!o.publication_file.empty()) {
            auto policy = publication::open(o.publication_file, o.state, o.out);
            if (!policy.research.empty())
                publisher = std::make_shared<publication::Research>(std::move(policy), settings.research.str("directory"));
        }
        settings.runs = std::make_shared<research::RunService>(settings.research,
            research::JobOptions{o.decisions, o.test_servers, settings.research_source, "", "", false, o.documents, o.native_only},
            research::Executor{}, nullptr, settings.resources, std::move(publisher));
    }
    signal(SIGTERM, on_signal);
    signal(SIGINT, on_signal);
    Core core(o, true);
    if (core.publishing) settings.publication = &*core.publishing;
    if (auto* queue = dynamic_cast<QueueStore*>(core.store.get())) {
        if (settings.resources) queue->backlog_limit([limits = settings.resources] { return limits->delivery_limit(); });
        settings.delivery_status = [queue] { return queue->status(); };
    } else if (settings.resources && settings.resources->delivery_limit()) {
        throw std::runtime_error("service.resources.max_delivery_backlog needs --delivery-queue");
    }
    auto announced = core.worker.load();
    const bool text_streams = core.transport->text_streams();
    auto capabilities = collection_capabilities(o, text_streams, announced.get(), core.documents.get());
    capabilities.set("runtime", deployment::operations(*capabilities.find("native_operations"), o.native_only,
                     !o.worker.empty(), !o.sealed_pages.empty(), core.publishing.has_value(), !o.delivery_queue.empty(),
                     !o.s3_bucket.empty(), settings.research));
    serve_control(*core.state, o.socket, o.specs_dir, capabilities,
                  [&](const Spec& s) { return core.allows(s); },
                  [&](const Spec& s) {
                      return std::find(o.watch_request_sources.begin(), o.watch_request_sources.end(), s.record_source)
                             != o.watch_request_sources.end();
                  },
                  [&](const Spec& s, const std::string& id, const std::string& private_collection,
                      const std::function<bool()>& cancel, const std::function<bool()>& interrupt_fetch,
                      const std::function<double()>& request_time, int watch_request_max_items, const CaptureOptions& capture,
                      const json::Value& observation_source) {
                      return core.run_spec(s, id, cancel, private_collection, request_time, watch_request_max_items, capture,
                                           interrupt_fetch, true, observation_source);
                  },
                  [] { return g_stop.load(); },
                  [&] {
                      if (auto worker = core.worker.load(); worker != announced) {
                          capabilities = collection_capabilities(o, text_streams, worker.get(), core.documents.get());
                          announced = std::move(worker);
                      }
                  }, settings);
    return 0;
}

// How each site's own selectors have been doing; 1 when some were set aside.
int cmd_selectors(int argc, char** argv) {
    std::string directory, reset, recipe;
    for (int i = 2; i < argc; ++i) {
        const std::string arg = argv[i];
        if (arg == "--state" || arg == "--reset") {
            if (++i >= argc) throw std::invalid_argument(arg + " needs a value");
            (arg == "--state" ? directory : reset) = argv[i];
        } else if (starts_with(arg, "--")) throw std::invalid_argument("unknown option " + arg);
        else recipe = arg;
    }
    if (directory.empty() || recipe.empty()) throw std::invalid_argument("usage: selectors --state DIR [--reset SITE_ID] RECIPE");
    const auto spec = load_spec_file(recipe);
    State state(directory, false, reset.empty());
    bool found = false, drifted = false;
    for (const auto& site : spec.sites) {
        if (site.site_id == reset) { reset_selector_health(state, spec.watch_id, site); found = true; }
        if (!site.extraction.selector_miss_limit) continue;
        const auto health = selector_health(state, spec.watch_id, site);
        auto line = json::Value::object();
        line.set("site_id", site.site_id);
        line.set("finding", health.set_aside ? "selectors_set_aside" : "ok");
        line.set("pages", health.pages);
        line.set("misses_in_a_row", health.misses);
        line.set("miss_limit", site.extraction.selector_miss_limit);
        auto fields = json::Value::array();
        for (const auto& field : health.fields) fields.push(field);
        line.set("not_found", std::move(fields));
        line.set("last_url", health.last_url);
        emit(line);
        drifted |= health.set_aside;
    }
    if (!reset.empty() && !found) throw std::invalid_argument("the recipe has no site " + reset);
    return drifted ? 1 : 0;
}

// The pages a watch found at more than one address, the main copy first.
int cmd_copies(int argc, char** argv) {
    if (argc != 5 || std::string(argv[2]) != "--state") throw std::invalid_argument("usage: copies --state DIR RECIPE");
    const auto spec = load_spec_file(argv[4]);
    if (!spec.duplicates || spec.duplicates->copies.empty()) throw std::invalid_argument("the recipe does not look for copies ([duplicates] copies)");
    State state(argv[3], false, true);
    const auto scope = CopyIndex::scope(spec.watch_id);
    std::string after;
    for (;;) {
        const auto page = state.control_list(scope, after, 500);
        for (const auto& [key, value] : page) {
            after = key;
            auto copies = CopyIndex::copies_of(state, spec.watch_id, key);
            if (!copies.size()) continue;
            const auto held = json::parse(value);
            auto line = json::Value::object();
            line.set("item_id", held.str("item_id"));
            line.set("url", held.str("url"));
            line.set("copies", std::move(copies));
            emit(line);
        }
        if (page.size() < 500) return 0;
    }
}

int cmd_probe(int argc, char** argv) {
    std::string op = argc > 2 ? argv[2] : "";
    auto arg = [&](int k) -> std::string { return argc > k ? argv[k] : ""; };
    json::Value out = json::Value::object();
    if (op == "canonical-url") {
        out.set("canonical", canonical_url(arg(3)));
    } else if (op == "item-id") {  // SPEC URL [SITE_ID]
        Spec s = load_spec_file(arg(3));
        const Site* site = &s.sites.front();
        for (const auto& x : s.sites)
            if (x.site_id == arg(5)) site = &x;
        std::string key = item_key(*site, arg(4));
        out.set("key", key);
        out.set("item_id", item_identity(s, key));
    } else if (op == "digest") {
        out.set("sha256", load_spec_file(arg(3)).digest);
    } else if (op == "parse-date") {
        auto d = parse_date(arg(3), arg(4).empty() ? "UTC" : arg(4));
        if (d) {
            out.set("iso", d->iso);
            out.set("raw", d->raw);
            out.set("precision", d->precision);
        }
    } else if (op == "content-digest") {
        out.set("sha256", content_digest(arg(3), arg(4), arg(5)));
    } else if (op == "extract") {  // SPEC SITE_ID FILE URL CONTENT_TYPE
        Spec s = load_spec_file(arg(3));
        const Site* site = &s.sites.front();
        for (const auto& x : s.sites)
            if (x.site_id == arg(4)) site = &x;
        Extracted e = extract_item(read_file(arg(5)), arg(7), arg(6), "", "", site->extraction);
        out.set("title", e.title);
        out.set("author", e.author);
        out.set("body", e.body);
        out.set("published_at", e.published ? e.published->iso : "");
        out.set("method", e.method);
        json::Value links = json::Value::array();
        for (const auto& l : e.links) links.push(l);
        out.set("links", links);
    } else if (op == "anchors") {  // FILE URL CONTENT_TYPE
        HtmlDoc doc(decode_body(read_file(arg(3)), arg(5)));
        json::Value arr = json::Value::array();
        for (const auto& [u, t] : anchors(doc, arg(4))) {
            json::Value p = json::Value::array();
            p.push(u);
            p.push(t);
            arr.push(p);
        }
        out.set("anchors", arr);
    } else if (op == "feed") {
        json::Value arr = json::Value::array();
        for (const auto& [u, t, d] : feed_entries(read_file(arg(3)))) {
            json::Value p = json::Value::array();
            p.push(u);
            p.push(t);
            p.push(d);
            arr.push(p);
        }
        out.set("entries", arr);
    } else if (op == "languages") {  // FILE: a JSON array of texts
        const auto texts = json::parse(read_file(arg(3)));
        for (const auto& text : texts.as_array()) {
            const auto guess = guess_language(text.as_string(), {});
            json::Value line = json::Value::object();
            line.set("language", guess.language);
            line.set("confidence", guess.confidence);
            emit(line);
        }
        return 0;
    } else if (op == "nfkc") {
        out.set("text", utf8_nfkc(arg(3)));
    } else if (op == "css") {
        out.set("xpath", css_to_xpath(arg(3)));
    } else {
        std::cerr << "probe ops: canonical-url, item-id, digest, parse-date, content-digest, extract, anchors, feed, languages, nfkc, css\n";
        return 2;
    }
    emit(out);
    return 0;
}

}  // namespace

int main(int argc, char** argv) {
    // --names FILE goes with every command, and is read before any of them starts.
    try {
        for (int i = 1; i < argc; ++i) {
            if (std::string(argv[i]) != "--names") continue;
            if (i + 1 >= argc) throw std::runtime_error("--names needs a file");
            const auto text = read_file(argv[i + 1]);
            auto given = read_names(text, argv[i + 1]);
            given.file = argv[i + 1];
            given.sha256 = sha256_hex(text);
            use_names(std::move(given));
            for (int j = i; j + 2 <= argc; ++j) argv[j] = argv[j + 2];
            argc -= 2;
            break;
        }
    } catch (const std::exception& e) {
        std::cerr << e.what() << "\n";
        return 2;
    }
    if (argc < 2) {
        std::cerr << "usage: ghimera-native maintenance|profiles|check|try|golive|question|research|preflight|run|serve|request|api|publish|delivery|gateway-status|document|selectors|copies|refusals|store|run-log|originals|source-versions|model-calls|probe|graph|import-youtube-state|export-youtube-state"
                     "|import-bluesky-state|export-bluesky-state|import-telegram-state|export-telegram-state|version ...\n";
        return 2;
    }
    std::string cmd = argv[1];
    try {
        if (cmd == "version") {
            json::Value v = json::Value::object();
            v.set("collector", kCollector);
            v.set("version", kVersion);
            v.set("impersonation_built", CurlTransport::impersonation_built());
            emit(v);
            return 0;
        }
        if (cmd == "rank-helper") return corpus::rank_helper({argv + 2, argv + argc});
        if (cmd == "page-reader") return page_reader_child(std::vector<std::string>(argv + 2, argv + argc));
        if (cmd == "document-helper") return docs::document_helper(std::vector<std::string>(argv + 2, argv + argc));
        if (cmd == "maintenance") {
            try { emit(ops::maintenance({argv + 2, argv + argc})); }
            catch (const std::filesystem::filesystem_error&) {
                throw std::runtime_error("maintenance filesystem operation failed, check permissions and free space");
            }
            return 0;
        }
        if (cmd == "profiles") { emit(profiles::command(std::vector<std::string>(argv + 2, argv + argc))); return 0; }
        if (cmd == "check") return cmd_check(std::vector<std::string>(argv + 2, argv + argc));
        if (cmd == "preflight") return cmd_preflight(parse(argc, argv, 2, true));
        if (cmd == "try") return try_command(std::vector<std::string>(argv + 2, argv + argc), std::cout);
        if (cmd == "golive") return golive_command(std::vector<std::string>(argv + 2, argv + argc), std::cout);
        if (cmd == "question") {
            signal(SIGINT, on_signal);
            signal(SIGTERM, on_signal);
            return ai::question_command(std::vector<std::string>(argv + 2, argv + argc), std::cout, [] { return g_stop.load(); });
        }
        if (cmd == "research") {
            signal(SIGINT, on_signal);
            signal(SIGTERM, on_signal);
            return research::research_command(std::vector<std::string>(argv + 2, argv + argc), std::cout, std::cerr, [] { return g_stop.load(); });
        }
        if (cmd == "run" || cmd == "serve" || cmd == "request" || cmd == "api") {
            auto options = parse(argc, argv, 2);
            // Apply the same checks as preflight before opening any service state.
            deployment::storage();
            if (cmd != "run" && !options.run_id.empty()) throw std::runtime_error("--run-id names the run of the run command");
            if (cmd != "serve" && !options.requests_dir.empty()) throw std::runtime_error("--requests is for serve");
            if (cmd != "api" && !options.service.empty()) throw std::runtime_error("--service is for api");
            if (cmd == "run") return cmd_run(std::move(options));
            if (cmd == "serve") return cmd_serve(std::move(options));
            if (cmd == "request") return cmd_request(std::move(options));
            return cmd_api(options);
        }
        if (cmd == "import-youtube-state" || cmd == "export-youtube-state") return cmd_youtube_handoff(argc, argv, cmd == "export-youtube-state");
        if (cmd == "import-bluesky-state" || cmd == "export-bluesky-state") return cmd_bluesky_handoff(argc, argv, cmd == "export-bluesky-state");
        if (cmd == "import-telegram-state" || cmd == "export-telegram-state")
            return cmd_telegram_handoff(argc, argv, cmd == "export-telegram-state");
        if (cmd == "import-publisher-state" || cmd == "export-publisher-state")
            return cmd_publisher_handoff(argc, argv, cmd == "export-publisher-state");
        if (cmd == "import-naver-state" || cmd == "export-naver-state")
            return cmd_naver_handoff(argc, argv, cmd == "export-naver-state");
        if (cmd == "import-first-alert-state" || cmd == "export-first-alert-state")
            return cmd_first_alert_handoff(argc, argv, cmd == "export-first-alert-state");
        if (cmd == "publish") {
            signal(SIGTERM, on_signal);
            signal(SIGINT, on_signal);
            return publication::command({argv + 2, argv + argc}, g_stop, std::cout);
        }
        if (cmd == "delivery") {
            signal(SIGTERM, on_signal);
            signal(SIGINT, on_signal);
            return delivery_command(std::vector<std::string>(argv + 2, argv + argc), g_stop, std::cout);
        }
        if (cmd == "gateway-status") {
            if (argc != 4) throw std::invalid_argument("usage: ghimera-native gateway-status FILE ORIGIN");
            CurlServiceWire wire;
            GatewayStatus gateway(gateway_settings(argv[2]),wire);
            if (!gateway.covers(argv[3]) || public_http_origin(argv[3]) != argv[3])
                throw std::invalid_argument("gateway-status requires a configured exact origin");
            std::atomic<int> attempts{0};
            const auto result = gateway.probe(attempts);
            emit(result);
            return result.str("status") == "ready" ? 0 : 1;
        }
        if (cmd == "document") return docs::document_command(std::vector<std::string>(argv + 2, argv + argc), std::cout);
        if (cmd == "refusals") {
            for (const auto& refusal : refusals()) {
                auto line = json::Value::object();
                line.set("reason", std::string(refusal.code));
                line.set("meaning", std::string(refusal.sentence));
                emit(line);
            }
            return 0;
        }
        if (cmd == "selectors") return cmd_selectors(argc, argv);
        if (cmd == "copies") return cmd_copies(argc, argv);
        if (cmd == "store") {
            ::signal(SIGINT, on_signal);
            ::signal(SIGTERM, on_signal);
            return corpus::store_command(std::vector<std::string>(argv + 2, argv + argc), std::cout, [] { return g_stop.load(); });
        }
        if (cmd == "run-log" || cmd == "originals" || cmd == "model-calls")
            return records_command(cmd, std::vector<std::string>(argv + 2, argv + argc), std::cout, std::cerr);
        if (cmd == "source-versions") return source_versions_command(std::vector<std::string>(argv + 2, argv + argc), std::cout);
        if (cmd == "assistance") return assistance_command(std::vector<std::string>(argv + 2, argv + argc), std::cout, std::cerr);
        if (cmd == "probe") return cmd_probe(argc, argv);
        if (cmd == "graph") return graph_command(std::vector<std::string>(argv + 2, argv + argc), std::cout);
    } catch (const std::exception& e) {
        emit(error_line(cmd, e.what()));
        return 1;
    }
    std::cerr << "unknown command " << cmd << "\n";
    return 2;
}
