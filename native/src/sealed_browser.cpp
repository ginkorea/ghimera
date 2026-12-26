#include "sealed_browser.hpp"

#include <fcntl.h>
#include <signal.h>
#include <spawn.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <filesystem>
#include <map>
#include <vector>

#include "browser_records.hpp"
#include "devtools.hpp"
#include "dynamic.hpp"
#include "private_store.hpp"
#include "record_json.hpp"
#include "record_shapes.hpp"
#include "refusals.hpp"
#include "spec.hpp"
#include "state.hpp"
#include "url.hpp"
#include "util.hpp"
#include "worker.hpp"

namespace ghn {

using ai::fields;
using json::Value;

namespace {

std::string network_of(const std::string& process) {
    std::array<char, 64> link;
    const auto n = ::readlink(("/proc/" + process + "/ns/net").c_str(), link.data(), link.size());
    return n > 0 ? std::string(link.data(), static_cast<size_t>(n)) : "";
}

// The browser's process, its private folder and the pipe to it. Everything goes when this does.
class Sandbox {
public:
    Sandbox(const Value& policy, const std::function<void()>& check) : cleanup_(policy.find("cleanup_timeout_seconds")->as_number()) {
        // The pipes sit far above the numbers that the child gets them under.
        int pipe[2], log[2], info[2];
        std::vector<Descriptor> ours, theirs;
        if (::socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, pipe) || !keep(pipe, ours, theirs) || ::pipe2(log, O_CLOEXEC) || !keep(log, ours, theirs) ||
            ::pipe2(info, O_CLOEXEC) || !keep(info, ours, theirs)) throw GhimeraRefused("fetch_failed", "cannot make the pipes of a browser");
        const auto inside = policy.str("sandbox_work_directory");
        auto folder = policy.str("work_directory") + "/render-XXXXXX";
        if (!::mkdtemp(folder.data())) throw GhimeraRefused("fetch_failed", "cannot make a folder in browser.work_directory");
        scratch_ = folder;
        std::vector<std::string> command{policy.str("isolator"), "--unshare-net", "--unshare-pid", "--die-with-parent", "--new-session", "--info-fd", "5",
            "--ro-bind", "/", "/", "--tmpfs", "/run", "--bind", scratch_, inside, "--proc", "/proc", "--dev", "/dev", "--chdir", inside, "--",
            policy.str("executable"), "--headless", "--remote-debugging-pipe", "--user-data-dir=" + inside + "/profile", "--disable-dev-shm-usage",
            "--no-first-run", "--no-default-browser-check", "--disable-background-networking", "--log-level=3", "about:blank"};
        std::vector<std::string> environment{"HOME=" + inside, "TMPDIR=" + inside, "XDG_CACHE_HOME=" + inside + "/cache", "XDG_CONFIG_HOME=" + inside + "/config", "LANG=C.UTF-8"};
        const auto pointers = [](std::vector<std::string>& all) {
            std::vector<char*> out;
            for (auto& one : all) out.push_back(one.data());
            out.push_back(nullptr);
            return out;
        };
        auto arguments = pointers(command), variables = pointers(environment);
        posix_spawn_file_actions_t actions;
        posix_spawnattr_t attributes;
        posix_spawn_file_actions_init(&actions);
        posix_spawnattr_init(&attributes);
        posix_spawnattr_setflags(&attributes, POSIX_SPAWN_SETSID);
        posix_spawn_file_actions_addopen(&actions, 0, "/dev/null", O_RDONLY, 0);
        posix_spawn_file_actions_addopen(&actions, 1, "/dev/null", O_WRONLY, 0);
        posix_spawn_file_actions_adddup2(&actions, theirs[1].get(), 2);
        posix_spawn_file_actions_adddup2(&actions, theirs[0].get(), 3);
        posix_spawn_file_actions_adddup2(&actions, theirs[0].get(), 4);
        posix_spawn_file_actions_adddup2(&actions, theirs[2].get(), 5);
        posix_spawn_file_actions_addclosefrom_np(&actions, 6);
        const int failed = ::posix_spawn(&pid_, command.front().c_str(), &actions, &attributes, arguments.data(), variables.data());
        posix_spawn_file_actions_destroy(&actions);
        posix_spawnattr_destroy(&attributes);
        if (failed) {
            pid_ = -1;
            std::filesystem::remove_all(scratch_);
            throw GhimeraRefused("fetch_failed", "cannot start browser.isolator");
        }
        const auto out_of = [](Descriptor& one) { return ::fcntl(one.get(), F_DUPFD_CLOEXEC, 10); };
        wire = std::make_unique<PipeWire>(out_of(ours[0]), out_of(ours[1]),
                                          WireBounds{static_cast<size_t>(policy.integer("max_protocol_bytes")), static_cast<size_t>(policy.integer("max_diagnostic_bytes"))});
        theirs.clear();
        try {
            network = network_made(ours[2].get(), check);
        } catch (...) {
            stop();
            throw;
        }
    }
    ~Sandbox() { stop(); }
    Sandbox(const Sandbox&) = delete;
    Sandbox& operator=(const Sandbox&) = delete;

    std::unique_ptr<PipeWire> wire;
    std::string network;

private:
    static bool keep(int (&pair)[2], std::vector<Descriptor>& ours, std::vector<Descriptor>& theirs) {
        for (int i : {0, 1}) (i ? theirs : ours).emplace_back(::fcntl(pair[i], F_DUPFD_CLOEXEC, 10));
        ::close(pair[0]);
        ::close(pair[1]);
        return ours.back() && theirs.back();
    }

    // bubblewrap says which process it made, and in newer versions which network that process has.
    std::string network_made(int info, const std::function<void()>& check) {
        std::string said;
        ::fcntl(info, F_SETFL, O_NONBLOCK);
        for (;;) {
            std::array<char, 1024> block;
            const auto n = ::read(info, block.data(), block.size());
            if (n > 0) said.append(block.data(), static_cast<size_t>(n));
            if (n == 0) break;
            if (n < 0 && errno != EAGAIN && errno != EINTR) break;
            if (n < 0) {
                check();
                ::usleep(5000);
            }
        }
        Value parsed;
        try { parsed = json::parse(said); } catch (const std::exception&) {}
        const auto made = parsed.is_object() && parsed.has("net-namespace") ? "net:[" + std::to_string(parsed.integer("net-namespace")) + "]"
                          : parsed.is_object() && parsed.has("child-pid")   ? network_of(std::to_string(parsed.integer("child-pid"))) : "";
        if (made.empty()) throw GhimeraRefused("fetch_failed", "browser.isolator did not start the browser");
        if (made == network_of("self")) throw GhimeraRefused("adapter_contract", "the browser would share this machine's network");
        return made;
    }

    void stop() noexcept {
        if (const auto pid = std::exchange(pid_, -1); pid > 0) {
            ::kill(-pid, SIGKILL);  // its own session: the isolator, whose end takes the whole process namespace with it
            int status = 0;
            while (::waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
        }
        if (wire) wire->drained(cleanup_);
        std::error_code error;
        if (!scratch_.empty()) std::filesystem::remove_all(std::exchange(scratch_, {}), error);
    }

    double cleanup_;
    pid_t pid_ = -1;
    std::string scratch_;
};

using Headers = std::vector<std::pair<std::string, std::string>>;

Headers kept_headers(const Response& response) {
    Headers out;
    const auto add = [&](const std::string& name, const std::string& value) {
        if (name != "set-cookie" && name != "set-cookie2") out.emplace_back(name, utf8_sanitize(value));
    };
    if (response.header_list.empty()) for (const auto& [name, value] : response.headers) add(name, value);
    else for (const auto& [name, value] : response.header_list) add(name, value);
    return out;
}

// One page in one browser.
class Rendering {
public:
    Rendering(const Value& policy, const Response& page, const SealedBrowser::Scope& scope, const SealedBrowser::Fetch& fetch, int max_redirects,
              PipeWire& wire, double seconds, const std::function<bool()>& cancelled)
        : policy_(policy), page_(page), scope_(scope), fetch_(fetch), max_redirects_(max_redirects), browser_(wire, seconds, cancelled) {
        for (const auto& one : policy.find("resource_types")->as_array()) types_.push_back(one.as_string());
        for (const auto& one : policy.find("resource_content_types")->as_array()) content_types_.push_back(one.as_string());
    }

    std::string html(DynamicCapture* capture) {
        browser_.on_event = [&](const auto& method, const auto& params, const auto& session) { event(method, params, session); };
        const auto pages = browser_.call("Target.getTargets");
        for (const auto& one : pages.find("targetInfos")->as_array())
            if (one.str("type") == "page" && target_.empty()) target_ = one.str("targetId");
        if (target_.empty()) throw DevtoolsError("the browser has no page");
        session_ = browser_.call("Target.attachToTarget", fields({{"targetId", target_}, {"flatten", true}})).str("sessionId");
        frame_ = browser_.call("Page.getFrameTree", Value::object(), session_).find("frameTree")->find("frame")->str("id");
        browser_.call("Target.setDiscoverTargets", fields({{"discover", true}}));
        browser_.call("Browser.setDownloadBehavior", fields({{"behavior", "deny"}}));
        browser_.call("Emulation.setDeviceMetricsOverride", fields({{"width", policy_.integer("viewport_width")}, {"height", policy_.integer("viewport_height")},
                                                                   {"deviceScaleFactor", 1}, {"mobile", false}}), session_);
        browser_.call("Page.enable", Value::object(), session_);
        browser_.call("Network.enable", Value::object(), session_);
        browser_.call("Network.setCacheDisabled", fields({{"cacheDisabled", true}}), session_);
        browser_.call("Network.setBypassServiceWorker", fields({{"bypass", true}}), session_);
        // Every request stops here before it leaves the page, each step of a redirect too.
        browser_.call("Fetch.enable", fields({{"patterns", json::Array{fields({{"urlPattern", "*"}, {"requestStage", "Request"}})}}}), session_);
        const auto opened = browser_.call("Page.navigate", fields({{"url", page_.final_url}}), session_);
        if (!opened.str("errorText").empty()) throw GhimeraRefused("fetch_failed", "the page did not open in the browser");
        browser_.until([&] { return loaded_; });
        if (const auto selector = policy_.str("ready_selector"); !selector.empty())
            while (!in_page(browser_, session_, frame_, "selector => document.querySelector(selector) !== null", {selector}).as_bool()) browser_.pause(0.1);
        browser_.pause(policy_.find("settle_seconds")->as_number());
        while (browser_.pump(0)) browser_.check();
        while (!unnamed_.empty()) answer(unnamed_.begin()->second, unnamed_.begin()->second.str("resourceType"));
        const auto most = policy_.integer("max_rendered_bytes");
        const auto document = read_document(browser_, session_, frame_, most, true);
        if (document.str("url") != page_.final_url) throw GhimeraRefused("out_of_scope", "the page's scripts moved to another address");
        if (!document.find("complete")->as_bool()) throw GhimeraRefused("bound_exceeded", "over browser.max_rendered_bytes=" + std::to_string(most));
        auto first = record::unpack_standard(document.str("text"));
        if (!capture) return first;
        return collect_dynamic(browser_, session_, frame_, page_.final_url, std::move(first), most, *capture);
    }

    json::Array resources;

private:
    void event(const std::string& method, const Value& params, const std::string& session) {
        if (method == "Target.targetCreated") {
            const auto& made = *params.find("targetInfo");
            if (made.str("type") != "page" || made.str("targetId") == target_ || !made.has("openerId")) return;
            const auto url = made.str("url");
            resource(url.empty() ? "about:blank" : url, "GET", "document", {});
            browser_.call("Target.closeTarget", fields({{"targetId", made.str("targetId")}}));
        }
        if (session != session_) return;
        if (method == "Page.domContentEventFired") loaded_ = true;
        else if (method == "Network.webSocketCreated") resource(params.str("url"), "GET", "websocket", {});
        else if (method == "Network.requestWillBeSent") {
            const auto id = params.str("requestId");
            const auto kind = params.str("type");
            if (const auto waiting = unnamed_.find(id); waiting != unnamed_.end()) answer(waiting->second, kind);
            else kinds_[id] = kind;
        } else if (method == "Fetch.requestPaused") paused(params);
    }

    void fulfil(const std::string& id, int status, const std::string& type, const Headers& headers, const std::string& body) {
        static const std::vector<std::string> own{"content-length", "content-encoding", "transfer-encoding", "connection"};
        auto list = json::Array{};
        bool typed = false;
        for (const auto& [name, value] : headers) {
            if (std::find(own.begin(), own.end(), ascii_lower(name)) != own.end()) continue;
            typed |= ascii_lower(name) == "content-type";
            list.push_back(fields({{"name", name}, {"value", value}}));
        }
        if (!typed) list.push_back(fields({{"name", "content-type"}, {"value", type}}));
        browser_.call("Fetch.fulfillRequest", fields({{"requestId", id}, {"responseCode", status}, {"responseHeaders", std::move(list)}, {"body", base64_encode(body)}}), session_);
    }

    void paused(const Value& params) {
        const auto id = params.str("requestId");
        const auto& request = *params.find("request");
        const auto kind = params.str("resourceType");
        if (kind == "Document" && !opened_ && request.str("url") == url_defrag(page_.final_url) && request.str("method") == "GET") {
            opened_ = true;
            return fulfil(id, page_.status, "text/html", kept_headers(page_), page_.body);
        }
        // Fetch calls a fetch() an XHR when it stops it; the Network event of the same request knows better.
        const auto network = params.str("networkId");
        if (network.empty()) return answer(params, kind);
        if (const auto known = kinds_.find(network); known != kinds_.end()) return answer(params, known->second);
        unnamed_.emplace(network, params);
    }

    void answer(const Value held, const std::string& kind) {
        unnamed_.erase(held.str("networkId"));
        const auto id = held.str("requestId");
        const auto& request = *held.find("request");
        std::optional<size_t> before;
        if (const auto from = held.str("redirectedRequestId"); !from.empty()) {
            const auto found = asked_.find(from);
            if (found == asked_.end()) throw DevtoolsError("the browser follows a redirect it was not given");
            before = found->second;
        }
        const auto place = resource(request.str("url"), request.str("method"), ascii_lower(kind), before);
        asked_[id] = place;
        const auto& made = resources[place];
        if (record::given(made, "refusal")) browser_.call("Fetch.failRequest", fields({{"requestId", id}, {"errorReason", "BlockedByClient"}}), session_);
        else fulfil(id, static_cast<int>(made.integer("status")), made.str("content_type"), answered_, record::unpack(made.str("body")));
    }

    // The record of one file the page asked for. What may be had is decided here, never in the browser.
    size_t resource(const std::string& url, const std::string& method, const std::string& kind, std::optional<size_t> before) {
        const auto most = policy_.integer("max_resources");
        if (static_cast<long long>(resources.size()) >= most) throw GhimeraRefused("bound_exceeded", "over browser.max_resources=" + std::to_string(most));
        auto made = fields({{"url", url}, {"method", method}, {"resource_type", kind}});
        if (before) made.set("redirected_from", static_cast<long long>(*before));
        try {
            const auto response = fetched(url, method, kind, before);
            const auto type = response.content_type();
            answered_ = kept_headers(response);
            auto headers = Value::array();
            for (const auto& [name, value] : answered_) headers.push(json::Array{name, value});
            made.set("final_url", response.final_url);
            made.set("status", response.status);
            made.set("content_type", type.empty() ? "application/octet-stream" : type);
            made.set("body", record::pack(response.body));
            made.set("source_sha256", sha256_hex(response.body));
            made.set("headers", std::move(headers));
        } catch (const GhimeraRefused& e) { made.set("refusal", e.code()); }
        resources.push_back(record::read("RenderResource", made));
        return resources.size() - 1;
    }

    Response fetched(const std::string& url, const std::string& method, const std::string& kind, std::optional<size_t> before) {
        const auto in = [](const auto& all, const std::string& one) { return std::find(all.begin(), all.end(), one) != all.end(); };
        if (method != "GET" || !in(types_, kind) || !scope_(url)) throw GhimeraRefused("out_of_scope", "");
        int hops = 0;
        std::vector<std::string> urls{url};
        for (auto at = before; at;) {
            const auto& one = resources[*at];
            if (one.str("resource_type") != kind || !redirect_status(static_cast<int>(one.integer("status")))) throw GhimeraRefused("adapter_contract", "");
            if (++hops > max_redirects_ || in(urls, one.str("url"))) throw GhimeraRefused("fetch_failed", "");
            urls.push_back(one.str("url"));
            at = record::given(one, "redirected_from") ? std::optional(static_cast<size_t>(one.integer("redirected_from"))) : std::nullopt;
        }
        const auto most = policy_.integer("max_input_bytes");
        auto response = fetch_(url, most);
        browser_.check();
        if (!response || response->truncated || response->final_url != url) throw GhimeraRefused("fetch_failed", "");
        if (redirect_status(response->status)) {
            const auto target = browser::redirect_target(url, kept_headers(*response));
            if (target.empty()) throw GhimeraRefused("fetch_failed", "");
            if (!scope_(target)) throw GhimeraRefused("out_of_scope", "");
        } else if (response->status < 200 || response->status >= 300) throw GhimeraRefused("fetch_failed", "");
        else if (!in(content_types_, response->content_type())) throw GhimeraRefused("content_type_unwanted", "");
        if (static_cast<long long>(response->body.size()) > most) throw GhimeraRefused("bound_exceeded", "");
        return std::move(*response);
    }

    const Value& policy_;
    const Response& page_;
    const SealedBrowser::Scope& scope_;
    const SealedBrowser::Fetch& fetch_;
    int max_redirects_;
    Devtools browser_;
    std::vector<std::string> types_, content_types_;
    std::string target_, session_, frame_;
    bool loaded_ = false, opened_ = false;
    Headers answered_;                     // of the file fetched last
    std::map<std::string, std::string> kinds_;  // by the browser's own number for a request
    std::map<std::string, Value> unnamed_;      // stopped before their kind was known
    std::map<std::string, size_t> asked_;
};

}  // namespace

SealedBrowser::SealedBrowser(const Value& policy)
    : policy_(browser::sealed_policy(policy)), slots_(static_cast<std::ptrdiff_t>(std::min<int64_t>(policy_.integer("max_workers"), 256))) {
    if (policy_.str("engine") != "devtools") record::refuse("browser.engine is \"devtools\" here; a patchright browser belongs to the Python worker (--worker with --browser-config)");
    check_programs();
}

void SealedBrowser::check_programs() {
    const auto executable = policy_.str("executable");
    for (const auto& path : {executable, policy_.str("isolator")})
        if (!std::filesystem::is_regular_file(path) || ::access(path.c_str(), X_OK)) throw GhimeraRefused("adapter_contract", path + " is not a program that can be run");
    struct stat now{};
    ::stat(executable.c_str(), &now);
    const auto identity = std::to_string(now.st_dev) + "." + std::to_string(now.st_ino) + "." + std::to_string(now.st_size) + "." +
                          std::to_string(now.st_mtim.tv_sec) + "." + std::to_string(now.st_mtim.tv_nsec) + "." + std::to_string(now.st_ctim.tv_sec) + "." +
                          std::to_string(now.st_ctim.tv_nsec);
    std::lock_guard lock(mu_);
    if (identity == checked_) return;
    File file(std::fopen(executable.c_str(), "rb"), std::fclose);
    if (!file || sha256_file(file.get(), static_cast<uint64_t>(now.st_size)) != policy_.str("executable_sha256"))
        throw GhimeraRefused("adapter_contract", "browser.executable is not the program that browser.executable_sha256 names");
    checked_ = identity;
}

Value SealedBrowser::render(const Response& page, const Scope& scope, const Fetch& fetch, int max_redirects, double seconds, const std::function<bool()>& cancelled, DynamicCapture* capture) {
    if (page.body.empty() || page.content_type() != "text/html" || !scope(page.final_url)) throw GhimeraRefused("adapter_contract", "only a page of the site is rendered");
    const auto most = policy_.integer("max_input_bytes");
    if (static_cast<long long>(page.body.size()) > most) throw GhimeraRefused("bound_exceeded", bound_detail("browser.max_input_bytes", static_cast<double>(page.body.size()), static_cast<double>(most)));
    const auto limit = std::min(seconds, policy_.find("timeout_seconds")->as_number());
    const auto deadline = Devtools::Clock::now() + std::chrono::duration<double>(limit);
    const auto left = [&] { return std::chrono::duration<double>(deadline - Devtools::Clock::now()).count(); };
    const auto check = [&] {
        if (cancelled && cancelled()) throw DevtoolsCancelled();
        if (left() <= 0) throw DevtoolsTimeout();
    };
    try {
        while (!slots_.try_acquire_for(std::chrono::milliseconds(100))) check();
        struct Place {
            std::counting_semaphore<>& slots;
            ~Place() { slots.release(); }
        } place{slots_};
        check_programs();
        State::prepare_directory(policy_.str("work_directory"), true, "browser.work_directory");
        Sandbox sandbox(policy_, check);
        Rendering rendering(policy_, page, scope, fetch, max_redirects, *sandbox.wire, left(), cancelled);
        const auto html = rendering.html(capture);
        const auto made = record::read("RenderResult", fields({
            {"schema", "chimera.browser-render/1"}, {"source_url", page.final_url}, {"source_sha256", sha256_hex(page.body)}, {"html", record::pack(html)},
            {"html_sha256", sha256_hex(html)}, {"config_digest", record::digest(policy_)}, {"browser_sha256", policy_.str("executable_sha256")},
            {"driver_revision", browser::kDriver}, {"network_isolation", "linux_network_namespace"}, {"parent_network_namespace", network_of("self")},
            {"worker_network_namespace", sandbox.network}, {"resources", std::move(rendering.resources)}}));
        browser::check_render(made, &policy_, max_redirects);
        return made;
    } catch (const DevtoolsCancelled&) {
        throw;
    } catch (const DevtoolsTimeout&) {
        throw GhimeraRefused("bound_exceeded", "the page was not ready within " + json::python_float(limit) + " seconds");
    } catch (const DevtoolsError& e) {
        const std::string why = e.what();
        throw GhimeraRefused(starts_with(why, "bound: ") ? "bound_exceeded" : "fetch_failed", why);
    } catch (const record::RecordError& e) {
        throw GhimeraRefused("adapter_contract", e.what());
    }
}

std::unique_ptr<SealedBrowser> open_sealed_browser(const std::string& path) {
    const auto file = toml_to_json(read_file(path));
    if (file.size() != 1 || !file.has("browser")) record::refuse("a --browser file holds one [browser] table");
    return std::make_unique<SealedBrowser>(*file.find("browser"));
}

}  // namespace ghn
