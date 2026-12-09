// ghimera-native: the one collector's native core.
//
//   ghimera-native check SPEC...                     validate specs, print their digests
//   ghimera-native run   [options] SPEC...           run each spec once, now
//   ghimera-native serve [options] --specs DIR       fire each spec at its cron times
//   ghimera-native probe OP ARGS...                  conformance probes (tools/conformance.py)
//   ghimera-native version
//
// Options: --state DIR (0700) --decisions FILE (repeatable) --egress NAME
//          --out DIR | --s3-bucket B [--s3-region R] [--s3-endpoint URL] [--prefix P]
//          --daily-cap N --raw-store --uspi-ruling TEXT --worker "CMD ARGS" --workers N
//          --allow-sources a,b (serve/run: refuse specs whose record_source is not listed)
#include <functional>
#include <dirent.h>
#include <signal.h>
#include <sys/resource.h>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <iostream>
#include <map>
#include <memory>
#include <set>
#include <thread>

#include "dates.hpp"
#include "fetch.hpp"
#include "html.hpp"
#include "item.hpp"
#include "json.hpp"
#include "pace.hpp"
#include "policy.hpp"
#include "runner.hpp"
#include "schedule.hpp"
#include "sink.hpp"
#include "spec.hpp"
#include "state.hpp"
#include "url.hpp"
#include "util.hpp"
#include "worker.hpp"

using namespace ghn;

namespace {

std::atomic<bool> g_stop{false};
void on_signal(int) { g_stop = true; }

struct Options {
    std::string state, out, s3_bucket, s3_region, s3_endpoint, prefix = "platform-curated/external/", egress, specs_dir;
    std::string uspi_ruling, worker, record, replay;
    std::vector<std::string> decisions, specs, allow_sources;
    int daily_cap = 20000, workers = 4;
    bool raw_store = false, once = false;
};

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

Options parse(int argc, char** argv, int start) {
    Options o;
    for (int i = start; i < argc; ++i) {
        std::string a = argv[i];
        auto next = [&]() -> std::string {
            if (i + 1 >= argc) throw std::runtime_error(a + " needs a value");
            return argv[++i];
        };
        if (a == "--state") o.state = next();
        else if (a == "--out") o.out = next();
        else if (a == "--s3-bucket") o.s3_bucket = next();
        else if (a == "--s3-region") o.s3_region = next();
        else if (a == "--s3-endpoint") o.s3_endpoint = next();
        else if (a == "--prefix") o.prefix = next();
        else if (a == "--egress") o.egress = next();
        else if (a == "--specs") o.specs_dir = next();
        else if (a == "--decisions") o.decisions.push_back(next());
        else if (a == "--daily-cap") o.daily_cap = std::stoi(next());
        else if (a == "--workers") o.workers = std::stoi(next());
        else if (a == "--raw-store") o.raw_store = true;
        else if (a == "--uspi-ruling") o.uspi_ruling = next();
        else if (a == "--worker") o.worker = next();
        else if (a == "--allow-sources") o.allow_sources = split(next(), ',');
        else if (a == "--once") o.once = true;
        else if (a == "--record") o.record = next();
        else if (a == "--replay") o.replay = next();
        else if (starts_with(a, "--")) throw std::runtime_error("unknown option " + a);
        else o.specs.push_back(a);
    }
    return o;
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

struct Core {
    Options opt;
    Decisions decisions;
    std::unique_ptr<State> state;
    std::unique_ptr<CurlTransport> curl;
    std::unique_ptr<Transport> wrapper;
    Transport* transport = nullptr;
    std::unique_ptr<Pacer> pacer;
    std::unique_ptr<ObjectStore> store;
    std::unique_ptr<Worker> worker;
    std::shared_ptr<RobotsCache> robots = std::make_shared<RobotsCache>();

    explicit Core(Options o) : opt(std::move(o)) {
        if (opt.state.empty()) throw std::runtime_error("--state is required");
        if (opt.decisions.empty()) throw std::runtime_error("--decisions is required: no recorded decision, no fetch");
        for (const auto& d : opt.decisions) decisions.load_file(d);
        state = std::make_unique<State>(opt.state, true);
        if (!opt.replay.empty()) {
            wrapper = std::make_unique<ReplayTransport>(opt.replay);  // no network at all
            transport = wrapper.get();
        } else {
            curl = std::make_unique<CurlTransport>();
            transport = curl.get();
            if (!opt.record.empty()) {
                wrapper = std::make_unique<RecordingTransport>(*curl, opt.record);
                transport = wrapper.get();
            }
        }
        if (!opt.replay.empty()) {
            // A replay keeps the pace's arithmetic but not its waits: the clock moves on instead.
            auto offset = std::make_shared<double>(0.0);
            pacer = std::make_unique<Pacer>(*state, 6, [offset] { return now_seconds() + *offset; },
                                            [offset](double s) { *offset += s; });
        } else {
            pacer = std::make_unique<Pacer>(*state);
        }
        if (!opt.s3_bucket.empty()) store = std::make_unique<S3Store>(opt.s3_bucket, opt.s3_region, opt.s3_endpoint);
        else if (!opt.out.empty()) store = std::make_unique<DirectoryStore>(opt.out);
        else throw std::runtime_error("--out DIR or --s3-bucket B is required");
        if (!opt.worker.empty()) worker = std::make_unique<Worker>(py_split(opt.worker));
    }

    json::Value run_spec(const Spec& spec) {
        if (!opt.allow_sources.empty() &&
            std::find(opt.allow_sources.begin(), opt.allow_sources.end(), spec.record_source) == opt.allow_sources.end())
            return error_line("source_not_allowed", spec.watch_id + " writes " + spec.record_source + ", not in --allow-sources");
        RunnerOptions ro;
        ro.egress = opt.egress;
        ro.site_workers = opt.workers;
        ro.worker = worker.get();
        ro.robots = robots;
        SinkConfig sc;
        sc.prefix = opt.prefix;
        sc.daily_cap = opt.daily_cap;
        sc.uspi_ruling = opt.uspi_ruling;
        sc.raw_store = opt.raw_store;
        sc.state_dir = opt.state;
        FeedSink sink(sc, *store, *state, decisions);
        json::Value batches = json::Value::array();
        std::string source = spec.record_source;
        ro.on_items = [&](std::vector<json::Value>&& items, std::vector<RawBody>&& raw) {
            try {
                batches.push(sink.write(source, std::move(items), raw, now_seconds()));
            } catch (const SinkRefused& e) {
                json::Value f = json::Value::object();
                f.set("refused", e.code());
                f.set("detail", e.what());
                batches.push(f);
            }
        };
        Runner runner(*transport, *state, *pacer, decisions, ro);
        double now = now_seconds();
        std::string run_id = utc_stamp(now);
        RunResult result = runner.run(spec, run_id);
        json::Value receipt = result.receipt;
        long long written = 0;
        for (const auto& b : batches.as_array()) written += b.integer("written");
        json::Value feed = json::Value::object();
        feed.set("written", written);
        feed.set("batches", batches);
        receipt.set("feed", feed);
        receipt.set("resources", rss_line());
        return receipt;
    }
};

int cmd_check(const std::vector<std::string>& specs) {
    int bad = 0;
    for (const auto& path : specs) {
        json::Value line = json::Value::object();
        line.set("spec", path);
        try {
            Spec s = load_spec_file(path);
            line.set("ok", true);
            line.set("watch_id", s.watch_id);
            line.set("schema", s.schema);
            line.set("sha256", s.digest);
            line.set("sites", static_cast<long long>(s.sites.size()));
            json::Value native = json::Value::array();
            for (const auto& site : s.sites)
                for (const auto& seed : site.seeds)
                    if (!seed_kind_native(seed.kind)) native.push(site.site_id + ":" + seed.kind);
            if (native.size()) line.set("not_native", native);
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
    int bad = 0;
    for (const auto& path : core.opt.specs) {
        try {
            Spec s = load_spec_file(path);
            emit(core.run_spec(s));
        } catch (const std::exception& e) {
            emit(error_line(path, e.what()));
            ++bad;
        }
    }
    return bad ? 1 : 0;
}

int cmd_serve(Options o) {
    if (o.specs_dir.empty()) throw std::runtime_error("--specs DIR is required");
    Core core(o);
    signal(SIGTERM, on_signal);
    signal(SIGINT, on_signal);
    std::map<std::string, Spec> specs;          // path -> spec
    std::map<std::string, double> next_fire;     // watch_id -> epoch
    std::map<std::string, std::thread> running;  // watch_id -> thread
    std::map<std::string, std::shared_ptr<std::atomic<bool>>> finished;
    std::mutex out_mu;
    double last_scan = 0;
    while (!g_stop) {
        double now = now_seconds();
        if (now - last_scan >= 60 || specs.empty()) {
            last_scan = now;
            std::map<std::string, Spec> fresh;
            if (DIR* d = opendir(core.opt.specs_dir.c_str())) {
                while (dirent* e = readdir(d)) {
                    std::string name = e->d_name;
                    if (!ends_with(name, ".toml")) continue;
                    std::string path = core.opt.specs_dir + "/" + name;
                    try {
                        fresh.emplace(path, load_spec_file(path));
                    } catch (const std::exception& ex) {
                        std::lock_guard<std::mutex> g(out_mu);
                        emit(error_line(path, ex.what()));
                    }
                }
                closedir(d);
            }
            specs = std::move(fresh);
            for (const auto& [path, s] : specs)
                if (!next_fire.count(s.watch_id))  // --once: every spec fires now, once, then serve exits
                    next_fire[s.watch_id] = o.once ? now : Cron::parse(s.schedule).next_after(now, s.schedule_timezone);
        }
        for (auto it = running.begin(); it != running.end();) {
            if (finished[it->first]->load()) {
                it->second.join();
                it = running.erase(it);
            } else {
                ++it;
            }
        }
        for (const auto& [path, s] : specs) {
            if (running.count(s.watch_id) || next_fire[s.watch_id] > now) continue;  // never overlap a watch
            next_fire[s.watch_id] = Cron::parse(s.schedule).next_after(now, s.schedule_timezone);
            auto done = std::make_shared<std::atomic<bool>>(false);
            finished[s.watch_id] = done;
            Spec copy = s;
            running.emplace(s.watch_id, std::thread([&core, copy, done, &out_mu] {
                json::Value r;
                try {
                    r = core.run_spec(copy);
                } catch (const std::exception& e) {
                    r = error_line(copy.watch_id, e.what());
                }
                {
                    std::lock_guard<std::mutex> g(out_mu);
                    emit(r);
                }
                done->store(true);
            }));
        }
        if (o.once && running.empty() && !finished.empty()) break;
        std::this_thread::sleep_for(std::chrono::milliseconds(500));
    }
    for (auto& [id, t] : running) t.join();  // SIGTERM finishes the runs in flight
    return 0;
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
    } else if (op == "css") {
        out.set("xpath", css_to_xpath(arg(3)));
    } else {
        std::cerr << "probe ops: canonical-url, item-id, digest, parse-date, content-digest, extract, anchors, feed, css\n";
        return 2;
    }
    emit(out);
    return 0;
}

}  // namespace

int main(int argc, char** argv) {
    if (argc < 2) {
        std::cerr << "usage: ghimera-native check|run|serve|probe|version ...\n";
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
        if (cmd == "check") return cmd_check(std::vector<std::string>(argv + 2, argv + argc));
        if (cmd == "run") return cmd_run(parse(argc, argv, 2));
        if (cmd == "serve") return cmd_serve(parse(argc, argv, 2));
        if (cmd == "probe") return cmd_probe(argc, argv);
    } catch (const std::exception& e) {
        emit(error_line(cmd, e.what()));
        return 1;
    }
    std::cerr << "unknown command " << cmd << "\n";
    return 2;
}
