#include "compat/records.hpp"
#include "compat/mtproto.hpp"
#include "compat/posts.hpp"
#include "compat/events.hpp"
#include "compat/messages.hpp"
#include "compat/boards.hpp"
#include "coverage.hpp"
#include "delegated_jobs.hpp"
#include "artifact_policy.hpp"
#include "run_reports.hpp"
#include "control.hpp"
#include "delivery_plan.hpp"
#include "operations.hpp"
#include "publication_queue.hpp"
#include "publication_catalog.hpp"

#include "research_service.hpp"
#include "triggers.hpp"
#include "record_json.hpp"
#include "record_contract.hpp"

#include <poll.h>
#include <sys/eventfd.h>
#include <sys/socket.h>
#include <sys/statvfs.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <charconv>
#include <chrono>
#include <cmath>
#include <cstring>
#include <deque>
#include <filesystem>
#include <future>
#include <map>
#include <set>
#include <condition_variable>
#include <iostream>
#include <mutex>
#include <optional>
#include <utility>
#include <thread>

#include "publisher.hpp"
#include "runner.hpp"
#include "rx.hpp"
#include "sink.hpp"
#include "standing.hpp"
#include "util.hpp"
#include "url.hpp"

namespace ghn {
namespace {

using json::Value;
using namespace std::chrono_literals;

class BadRequest : public std::runtime_error {
public:
    BadRequest(int status, const char* code) : std::runtime_error(code), status(status) {}
    int status;
};

class Fd {
public:
    explicit Fd(int fd) : fd(fd) {}
    ~Fd() { if (fd >= 0) ::close(fd); }
    Fd(const Fd&) = delete;
    Fd& operator=(const Fd&) = delete;
    int fd;
};

class Listener {
public:
    explicit Listener(const std::string& path) : fd(::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0)), path(path) {
        sockaddr_un address{};
        address.sun_family = AF_UNIX;
        if (fd.fd < 0 || path.empty() || path.size() >= sizeof(address.sun_path))
            throw std::runtime_error("invalid control socket");
        std::memcpy(address.sun_path, path.c_str(), path.size() + 1);
        struct stat held{};
        if (::lstat(path.c_str(), &held) == 0) {
            if (!S_ISSOCK(held.st_mode) || held.st_uid != ::geteuid() ||
                ::connect(fd.fd, reinterpret_cast<sockaddr*>(&address), sizeof(address)) == 0 ||
                errno != ECONNREFUSED || ::unlink(path.c_str()) != 0)
                throw std::runtime_error("control socket path is already in use");
        }
        if (::bind(fd.fd, reinterpret_cast<sockaddr*>(&address), sizeof(address)) != 0)
            throw std::runtime_error("cannot bind control socket");
        if (::chmod(path.c_str(), 0600) != 0 || ::listen(fd.fd, 16) != 0) {
            ::unlink(path.c_str());
            throw std::runtime_error("cannot listen on control socket");
        }
    }
    ~Listener() { ::unlink(path.c_str()); }
    Fd fd;
    std::string path;
};

void wait_io(int fd, short events, std::chrono::steady_clock::time_point deadline) {
    for (;;) {
        auto left = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - std::chrono::steady_clock::now());
        if (left <= 0ms) throw BadRequest(408, "request_timeout");
        pollfd source{fd, events, 0};
        int result = ::poll(&source, 1, static_cast<int>(left.count()));
        if (result > 0 && source.revents & events) return;
        if (result < 0 && errno == EINTR) continue;
        throw BadRequest(result == 0 ? 408 : 400, result == 0 ? "request_timeout" : "connection_closed");
    }
}

struct Request {
    std::string method, path, after;
    Value body;
};

bool segment(const std::string& value) {
    static const Regex valid("\\A[A-Za-z0-9][A-Za-z0-9_.-]{0,95}\\z");
    return valid.search(value).has_value();
}

Request request_of(const std::string& method, const std::string& target, const std::string& body) {
    Request request{method, target, "", Value::object()};
    auto query = request.path.find('?');
    if (query != std::string::npos) {
        auto option = request.path.substr(query + 1);
        if (!starts_with(option, "after=") || !segment(option.substr(6))) throw BadRequest(400, "invalid_cursor");
        request.after = option.substr(6);
        request.path.resize(query);
    }
    if (!body.empty()) {
        try { request.body = json::parse(body); }
        catch (const std::exception&) { throw BadRequest(400, "invalid_json"); }
        if (!request.body.is_object()) throw BadRequest(400, "invalid_json");
    }
    return request;
}

Request receive(int fd) {
    auto deadline = std::chrono::steady_clock::now() + 2s;
    std::string wire;
    auto read_more = [&] {
        wait_io(fd, POLLIN, deadline);
        char buffer[4096];
        auto n = ::recv(fd, buffer, sizeof(buffer), 0);
        if (n <= 0) throw BadRequest(400, "connection_closed");
        wire.append(buffer, static_cast<size_t>(n));
    };
    size_t split_at;
    while ((split_at = wire.find("\r\n\r\n")) == std::string::npos && wire.size() < 8192) read_more();
    if (split_at == std::string::npos || split_at >= 8192) throw BadRequest(400, "invalid_headers");
    auto lines = py_splitlines(wire.substr(0, split_at));
    if (lines.empty()) throw BadRequest(400, "invalid_request_line");
    auto first = py_split(lines.front());
    if (first.size() != 3 || first[2] != "HTTP/1.1" || (first[0] != "POST" && first[0] != "GET"))
        throw BadRequest(400, "invalid_request_line");
    const size_t max_body = first[1] == "/v1/watch-requests" ? 200000 : 65536;
    size_t length = 0;
    bool have_length = false;
    for (size_t i = 1; i < lines.size(); ++i) {
        auto colon = lines[i].find(':');
        if (colon == std::string::npos) throw BadRequest(400, "invalid_headers");
        std::string name = ascii_lower(lines[i].substr(0, colon));
        if (name == "transfer-encoding") throw BadRequest(400, "invalid_headers");
        if (name != "content-length") continue;
        auto raw = py_strip(lines[i].substr(colon + 1));
        auto [end, error] = std::from_chars(raw.data(), raw.data() + raw.size(), length);
        if (have_length || error != std::errc{} || end != raw.data() + raw.size() || length > max_body)
            throw BadRequest(400, "invalid_length");
        have_length = true;
    }
    if ((first[0] == "GET" && length) || (first[0] == "POST" && !length))
        throw BadRequest(400, "invalid_length");
    const size_t offset = split_at + 4;
    while (wire.size() - offset < length) read_more();
    return request_of(first[0], first[1], wire.substr(offset, length));
}

void respond(int fd, int status, const Value& result) {
    std::string body = json::dump(result);
    std::string wire = "HTTP/1.1 " + std::to_string(status) + " Ghimera\r\nContent-Type: application/json\r\n"
                       "Connection: close\r\nContent-Length: " + std::to_string(body.size()) + "\r\n\r\n" + body;
    auto deadline = std::chrono::steady_clock::now() + 2s;
    for (size_t sent = 0; sent < wire.size();) {
        wait_io(fd, POLLOUT, deadline);
        auto n = ::send(fd, wire.data() + sent, wire.size() - sent, MSG_NOSIGNAL | MSG_DONTWAIT);
        if (n < 0 && (errno == EAGAIN || errno == EINTR)) continue;
        if (n <= 0) return;
        sent += static_cast<size_t>(n);
    }
}

std::string field(const Value& v, const char* name) {
    auto s = v.str(name);
    if (!segment(s)) throw BadRequest(400, "invalid_identifier");
    return s;
}

void fields(const Value& value, std::initializer_list<std::string> allowed) {
    for (const auto& [key, ignored] : value.members())
        if (std::find(allowed.begin(), allowed.end(), key) == allowed.end()) throw BadRequest(400, "unknown_field");
}

Value error(const char* code) {
    Value response = Value::object();
    response.set("error", code);
    return response;
}

bool flag(const Value& value, const char* name) {
    const auto* field_value = value.find(name);
    if (!field_value) return false;
    if (!field_value->is_bool()) throw BadRequest(400, "invalid_boolean");
    return field_value->as_bool();
}

bool publisher_extraction_changed(const Value& previous, const Value& next) {
    if (*previous.find("extraction") != *next.find("extraction")) return true;
    const auto* before = previous.find("publisher_comments");
    const auto* after = next.find("publisher_comments");
    return before && after ? *before != *after : before != after;
}

double time_field(const Value& value, const char* field) {
    auto* v = value.find(field);
    return v && v->is_number() ? v->as_number() : 0;
}

struct StandingScope {
    Pace pace;
    std::set<std::string> seeds;
};

struct Work {
    std::string id, collection, watch_id, source;
    bool allows_parallel_http, standing, ordinary_http, per_watch_queue;
    std::optional<StandingScope> disjoint;
    std::shared_ptr<std::atomic<bool>> cancel;
    std::shared_ptr<std::atomic<bool>> stopped_for_restart;
    std::future<Value> result;
    Permit permit;
    std::jthread worker;
    bool put_off = false;  // a mission told to stop where it is, to go on later under the same run
};

struct Launch {
    Work& slot;
    Value record, changed_collection;
    std::packaged_task<Value()> task;
};

// A mission's clocks stand still while it is paused or held.
void put_off(Value& collection, const std::string& status) {
    collection.set("put_off_at", now_seconds());
    collection.set("put_off_state", status == "running" ? "queued" : status);
}

void forget_putting_off(Value& collection) {
    for (const auto* note : {"recovery_hold", "put_off_at", "put_off_state"}) collection.erase(note);
}

void take_up(Value& collection, Value& record) {
    const auto away = std::max(0.0, now_seconds() - time_field(collection, "put_off_at"));
    if (!collection.has("delegation") && collection.has("deadline")) collection.set("deadline", time_field(collection, "deadline") + away);
    if (record.is_object() && record.has("capture")) record.set("queued_at", time_field(record, "queued_at") + away);
    collection.set("state", collection.str("put_off_state"));
    forget_putting_off(collection);
}

bool private_acquisition(const Value& collection, const Value& record) {
    return collection.str("mode") == "mission" && collection.integer("max_items") == 0 && !flag(record, "delivery_only");
}

bool native_stream_watch(const Spec& spec) {
    if (spec.edition_sites() != EditionSites::none || spec.sites.empty()) return false;
    return std::all_of(spec.sites.begin(), spec.sites.end(), [](const Site& site) {
        if (site.render_html || !site.document_config_sha256.empty() || site.grounding || site.owner_post ||
            site.conversation || site.media.capture || !site.cookies.empty()) return false;
        if (site.first_alert) return site.first_alert->edit_stream.has_value();
        return !site.seeds.empty() && std::all_of(site.seeds.begin(), site.seeds.end(), [](const Seed& seed) {
            return seed.atproto_stream.has_value();
        });
    });
}

bool single_site_http(const Spec& spec) {
    if (spec.sites.size() != 1 || spec.sites.front().keeps_discovery_url() || spec.output().extension == RecordExtension::channel_feed) return false;
    const auto& site = spec.sites.front();
    if (site.render_html || !site.document_config_sha256.empty() || site.grounding || site.conversation || site.owner_post || site.first_alert ||
        site.media.capture || !site.cookies.empty() || !site.session_headers.empty() || site.attended_browser || site.via_tor ||
        site.references) return false;
    return std::all_of(site.seeds.begin(), site.seeds.end(), [](const Seed& seed) {
        return seed.kind == "item" || seed.kind == "list" || seed.kind == "feed";
    });
}

bool standing_http_batch(const Spec& spec) {
    return !spec.sites.empty() && spec.edition_sites() == EditionSites::none &&
        std::all_of(spec.sites.begin(), spec.sites.end(), [](const Site& site) {
            if (site.render_html || !site.document_config_sha256.empty() || site.grounding || site.owner_post ||
                site.first_alert || site.media.capture || site.attended_browser || site.via_tor || site.references) return false;
            return !site.seeds.empty() && std::all_of(site.seeds.begin(), site.seeds.end(), [](const Seed& seed) {
                return seed.kind == "item" || seed.kind == "list" || seed.kind == "feed" ||
                    seed.kind == "records" || seed.kind == "index";
            });
        });
}

StandingScope standing_scope(const Spec& spec) {
    StandingScope scope{spec.pace, {}};
    for (const auto& site : spec.sites)
        for (const auto& seed : site.seeds)
            scope.seeds.insert(canonical_url(seed.url));
    return scope;
}

bool shares_standing_queue(const Work& active, const Spec& spec, const std::optional<StandingScope>& candidate) {
    if (active.watch_id == spec.watch_id) return false;
    if (active.per_watch_queue) return true;
    if (!active.disjoint || !candidate || active.disjoint->pace != candidate->pace) return false;
    return std::none_of(candidate->seeds.begin(), candidate->seeds.end(), [&](const auto& seed) {
        return active.disjoint->seeds.contains(seed);
    });
}

}  // namespace

MissionLeadScope mission_lead_scope(const Spec& spec, const std::string& site_id, const std::string& url, bool capture) {
    if (url.size() > 4096) return {nullptr, "invalid_lead"};
    const auto parsed = url_split(url);
    const auto host = parsed.hostname();
    const auto site = std::find_if(spec.sites.begin(), spec.sites.end(), [&](const Site& candidate) {
        return candidate.site_id == site_id && candidate.allows(host);
    });
    if (site != spec.sites.end() && capture && (!site->cookies.empty() || !site->session_headers.empty() || site->attended_browser))
        return {nullptr, "capture_requires_public_site"};
    const bool standard_port = parsed.port() < 0 ||
        (parsed.scheme == "https" && parsed.port() == 443) || (parsed.scheme == "http" && parsed.port() == 80);
    if (site == spec.sites.end() || !standard_port || parsed.netloc.find('@') != std::string::npos ||
        (parsed.scheme != "https" && parsed.scheme != "http"))
        return {nullptr, "lead_out_of_scope"};
    if (site->public_archive()) {
        if (!site->allows_public_url(url)) return {nullptr, "lead_out_of_scope"};
    } else if (!site->stop.empty()) {
        const auto target = site->scope_url(url);
        if (std::any_of(site->stop.begin(), site->stop.end(), [&](const auto& pattern) {
                return Regex(pattern).search(target).has_value();
            })) return {nullptr, "lead_out_of_scope"};
    }
    if (!site->seeds.empty() && site->seeds.front().ranked_chart && url != site->seeds.front().url)
        return {nullptr, "lead_out_of_scope"};
    return {&*site, nullptr};
}

// Schedule, pacing and presentation can change. Source and cursor identity stay exact.
bool standing_revision_allowed(const Spec& previous_spec, const Spec& spec) {
    if (previous_spec.stream_shards != spec.stream_shards ||
        !previous_spec.same_page_identities(spec))
        return false;
    auto prior_sites = *previous_spec.canonical_value.find("sites");
    auto revised_sites = *spec.canonical_value.find("sites");
    if (prior_sites.size() == revised_sites.size()) {
        for (size_t index = 0; index < spec.sites.size(); ++index) {
            auto& before = prior_sites.as_array()[index];
            auto& after = revised_sites.as_array()[index];
            const auto& route = spec.sites[index].owner_post;
            if (!route || !route->comments || before.str("site_id") != after.str("site_id")) continue;
            const auto& admitted = previous_spec.sites[index].hosts;
            const auto& comments = *route->comments;
            auto& hosts = after.find("hosts")->as_array();
            std::erase_if(hosts, [&](const auto& host) {
                const auto name = host.as_string();
                return std::find(admitted.begin(), admitted.end(), name) == admitted.end() &&
                    (name == url_host(comments.list_url) || name == url_host(comments.replies_url) ||
                     name == url_host(comments.permalink));
            });
        }
    }
    // The evidence, growth and attachment options leave source navigation and checkpoint identity intact.
    for (auto* sites : {&prior_sites, &revised_sites})
        for (auto& site : sites->as_array()) {
            site.erase("media");
            site.erase("document_config_sha256");
            if (auto* conversation = site.find("conversation"))
                for (const auto* option : {"retain_origin_evidence", "follow_growth_seconds",
                                           "growth_reads_per_run"})
                    conversation->erase(option);
            if (auto* posts = site.find("owner_post")) posts->erase("comments");
            if (auto* owner_post = site.find(compat::posts::field)) owner_post->erase("comments");
        }
    return prior_sites == revised_sites;
}

const char* recipe_capability_refusal(const Spec& spec, const Value& capabilities, bool mission) {
    if (!mission && spec.wants_board_origin() && !flag(capabilities, compat::boards::standing_origin))
        return compat::boards::origin_required;
    const bool media = flag(capabilities, "watch_media") || (mission && flag(capabilities, "mission_media_admissions"));
    const bool live_directory = spec.output().replay_only_api() && !flag(capabilities, compat::messages::structured);
    for (const auto& site : spec.sites) {
        if (site.grounding && !flag(capabilities, "grounding")) return "recipe_requires_grounding_worker";
        if (site.dynamic && !flag(capabilities, "dynamic")) return "recipe_requires_native_browser";
        if (site.render_html && !flag(capabilities, "render_html")) return "recipe_requires_browser_worker";
        if (site.via_tor && !flag(capabilities, "tor")) return "recipe_requires_tor";
        if (site.attended_browser && !flag(capabilities, "attended_browser")) return "recipe_requires_attended_browser";
        if (!site.document_config_sha256.empty()) {
            if (!flag(capabilities, "read_document")) return "recipe_requires_document_worker";
            if (const auto* loaded = capabilities.find("document_policy_digests")) {
                const auto& policies = loaded->as_array();
                if (std::find(policies.begin(), policies.end(), Value(site.document_config_sha256)) == policies.end())
                    return "document_policy_unavailable";
            }
        }
        if (site.references && site.references->cited_by && !flag(capabilities, "search_seeds")) return "recipe_requires_search_worker";
        if (site.media.capture && !media) return "recipe_requires_media_admissions";
        if (site.media.pictures && site.media.pictures->reading && !flag(capabilities, "read_pictures")) return "recipe_requires_picture_reader";
        if (site.first_alert && site.first_alert->maritime && !flag(capabilities, "first_alert_maritime"))
            return compat::events::need_worker;
        for (const auto& seed : site.seeds) {
            if (!seed_kind_native(seed.kind)) return "recipe_requires_legacy_seed";
            if (seed.kind == "search" && !flag(capabilities, "search_seeds")) return "recipe_requires_search_worker";
            if (live_directory && seed.api) return compat::messages::replay_only;
            if (seed.atproto_stream && !flag(capabilities, "jetstream")) return "recipe_requires_websocket_transport";
            if (seed.mtproto && !flag(capabilities, compat::records::channel)) return compat::mtproto::worker_required;
        }
        if (live_directory && !std::all_of(site.hosts.begin(), site.hosts.end(), directory_host))
            return compat::messages::requires_allowlist;
    }
    return nullptr;
}

namespace {

void require_recipe_capabilities(const Spec& spec, const Value& capabilities, bool mission = false) {
    if (const auto* reason = recipe_capability_refusal(spec, capabilities, mission))
        throw BadRequest(409, reason);
}

class Control {
public:
    Control(State& state, const std::string& specs, const Value& capabilities,
            const std::function<bool(const Spec&)>& allowed, const std::function<bool(const Spec&)>& watch_request_allowed,
            const Acquire& acquire, const ServiceSettings& settings)
        : mission_bytes(settings.listener && !settings.state_directory.empty() ? settings.state_directory + "/missions" : ""),
          state(state), specs(specs), capabilities(capabilities), checkpoint_standing_on_stop(flag(capabilities, "checkpoint_standing_on_stop")),
          allowed(allowed),
          watch_request_allowed(watch_request_allowed), acquire(acquire), settings(settings), policy(settings.policy_sha256()),
          extra_missions(settings.max_active_jobs > 1 ? static_cast<size_t>(settings.max_active_jobs) : 0) {
        if (completed.fd < 0) throw std::runtime_error("cannot open the completion queue");
        draining = state.control_get("operations", "draining").has_value();
        if (settings.runs) settings.runs->drain(draining);
        load_catalog();
        settle_interrupted();
        const auto saved = state.control_get("operations", "limits");
        if (settings.resources)
            settings.resources->start(settings.state_directory, saved ? json::parse(*saved) : Value{});
        else if (saved) throw std::runtime_error("saved limits require service.resources");
    }

    ops::MissionBytes mission_bytes;
    Fd completed{::eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK)};
    std::pair<int, Value> dispatch(const Request& req);
    void tick(bool stopping);
    int poll_timeout_ms() const {
        const int idle = working() ? 100 : 1000;
        if (!next_source_ready) return idle;
        const double left = *next_source_ready - now_seconds();
        return static_cast<int>(std::clamp(std::ceil(left * 1000), 0.0, static_cast<double>(idle)));
    }
    bool working() const {
        return work || standing_work || extra_standing_work || private_work ||
               std::any_of(extra_missions.begin(), extra_missions.end(), [](const auto& slot) { return slot.has_value(); });
    }
    void put_off_missions();  // the grace of a stop is over

private:
    Value fetch(const std::string& kind, const std::string& id) {
        auto held = state.control_get(kind, id);
        if (!held) throw BadRequest(404, "unknown_resource");
        auto value = json::parse(*held);
        if (kind.starts_with("runs:")) ops::restore(value);
        return value;
    }
    void put(const std::string& kind, const std::string& id, const Value& value) {
        state.control_set(kind, id, json::dump(value));
    }
    Value read_collection(const std::string& id) {
        if (const auto saved = state.control_get("collections", id)) return json::parse(*saved);
        return fetch(delegation::archive, id);
    }
    Value list(const std::string& kind, const std::string& after);
    Value configuration(const Value& body);
    Value register_plan(const std::string& id, const profiles::Plan& plan);
    Value save_configuration(Value value, const Spec& spec);
    void load_catalog();
    void save_rule(Value rule);
    void apply_profile(Value& collection);
    Value prepare_catalog(const profiles::Catalog& next, Value& policies) const;
    Value catalog_request(const Request& req, const std::string& action);
    std::string trigger_policy() const;
    void process_events();
    std::pair<int, Value> profile_request(const Request& req, const std::vector<std::string>& p);
    profiles::Catalog catalog;
    Value rules = Value::object(), research_policies = Value::object();
    bool pending_events = false, draining = false, pending_delegations = false;
    void refresh_returns();
    Value bindings() const {
        if (!catalog.delegations.size()) return Value::object();
        try { return delegation::bind(catalog, trigger_policy(), research_policies); }
        catch (const std::exception&) { return Value::object(); }
    }
    Value delegate(const std::string& caller, Value selection, const std::string& key);
    std::string queue_refusal(bool watch = false) {
        if (state.journal().held) return "checkpoint_pressure";
        if (settings.resources) {
            auto reason = settings.resources->pressure_reason();
            if (!reason.empty()) return reason;
        }
        if (!settings.max_queued) return {};
        const auto counts = state.workload_counts();
        if (counts.queued >= settings.max_queued) return "queue_full";
        if (!watch && counts.queued - counts.queued_watches >= settings.max_queued - settings.reserved_watch_queue)
            return "queue_full";
        return {};
    }
    Demand demand(const Value& collection);
    std::string publication_target(const Value& collection);
    publication::Backlog publication_backlog();
    std::string blocked(const Value& collection, const publication::Backlog* snapshot = nullptr);
    Value operations(const Request& req, const std::vector<std::string>& path);
    void require_recipe_admission(const Spec& spec, bool mission) const;
    Value resolve_mission_site(const Value& config, const Value& body);
    Value metrics();
    Value health();
    Value manifest();
    void admit_mission();  // refuses one more than max_jobs
    void settle_interrupted();
    const char* recovery_hold(const Value& collection, const Value& record);
    std::vector<std::optional<Work>*> slots() {
        std::vector<std::optional<Work>*> all{&work, &standing_work, &extra_standing_work, &private_work};
        for (auto& slot : extra_missions) all.push_back(&slot);
        return all;
    }
    Work* working_on(const std::string& collection) {
        for (auto* slot : slots())
            if (*slot && (*slot)->collection == collection) return &**slot;
        return nullptr;
    }
    Value start(const Value& body);
    Value activate(const Value& body, const Value& config, const Spec& spec, const std::string& id, const Value& promotion = {});
    Value promote_site(const Value& mission, const Value& body, bool propose = false);
    Value start_watch_request(const Value& body);
    Value action(Value collection, const Value& body);
    Value publisher_refresh(Value collection, const Value& body, bool preview = false);
    void apply_publisher_refresh(Value& collection);
    Value queue(Value& collection, double now, const Value& leads = {}, const std::string& round_id = "",
                bool delivery_only = false, const Value& capture = {}, std::optional<double> scheduled = {});
    Value submit_round(Value collection, const Value& body);
    Value acknowledge_capture(const std::string& collection, const std::string& run_id, const Value& body);
    Value replay(const std::string& route, const Value& body, const std::function<Value()>& operation);
    void finish(std::optional<Work>& slot);
    void prepare(Value collection, Value record, std::optional<Work>& slot, std::vector<Launch>& launches);
    void dispatch(std::vector<Launch>& launches);
    bool awaiting_worker(const Value& collection);

    State& state;
    const std::string& specs;
    const Value& capabilities;
    const bool checkpoint_standing_on_stop;
    std::optional<double> next_source_ready;
    std::atomic<bool> stop_standing{false};
    const std::function<bool(const Spec&)>& allowed;
    const std::function<bool(const Spec&)>& watch_request_allowed;
    const Acquire& acquire;
    const ServiceSettings& settings;
    const std::string policy;
    std::vector<std::optional<Work>> extra_missions;
    std::optional<Work> work, standing_work, extra_standing_work, private_work;
    std::map<std::string, bool> worker_requirements;
    std::map<std::pair<std::string, std::string>, Demand> revision_demands;
    const double started_at = now_seconds();
};

Value Control::list(const std::string& kind, const std::string& after) {
    Value rows = Value::array(), result = Value::object();
    std::string last;
    auto found = state.control_list(kind, after, 51);
    for (size_t i = 0; i < found.size() && i < 50; ++i) {
        auto value = json::parse(found[i].second);
        value.erase("spec");
        if (const auto* receipt = value.find("receipt"))
            if (const auto* calls = receipt->find("worker_calls")) value.set("worker_calls", *calls);
        value.erase("receipt");
        value.erase("receipt_gzip");
        value.erase("receipt_sha256");
        rows.push(std::move(value));
        last = found[i].first;
    }
    result.set("items", rows);
    if (found.size() > 50) result.set("next", last);
    return result;
}

Value Control::metrics() {
    const auto counts = state.workload_counts();
    auto result = Value::object();
    auto process = Value::object();
    auto runs = Value::object();
    auto outbox = Value::object();
    process.set("pid", static_cast<long long>(::getpid()));
    process.set("started_at", started_at);
    runs.set("queued", counts.queued);
    if (settings.reserved_watch_queue) runs.set("queued_watches", counts.queued_watches);
    runs.set("running", counts.running);
    outbox.set("entries", counts.delivery_entries);
    outbox.set("items", counts.delivery_items);
    outbox.set("reservations", counts.delivery_reservations);
    result.set("schema", "ghimera.collection-metrics/1");
    result.set("sampled_at", now_seconds());
    result.set("process", std::move(process));
    result.set("runs", std::move(runs));
    result.set("outbox", std::move(outbox));
    return result;
}

Value Control::health() {
    auto result = Value::object(), states = Value::object(), holds = Value::object();
    for (const auto* name : {"queued", "running", "awaiting_round", "pausing", "paused", "held", "completing", "cancelling", "completed", "failed", "cancelled"})
        states.set(name, 0);
    for (const auto* name : {"policy_changed", "recipe_changed", "attempts_exhausted", "manual_required"}) holds.set(name, 0);
    long long jobs = 0, active = 0, attempts = 0;
    for (const auto& count : state.mission_counts()) {
        jobs += count.missions;
        attempts += count.attempts;
        states.set(count.state, states.integer(count.state) + count.missions);
        if (!count.hold.empty()) holds.set(count.hold, holds.integer(count.hold) + count.missions);
    }
    for (auto* slot : slots()) active += *slot && !(*slot)->standing;
    struct statvfs disk{};
    const bool measured = !settings.state_directory.empty() && ::statvfs(settings.state_directory.c_str(), &disk) == 0;
    std::error_code absent;
    const auto saved = std::filesystem::file_size(settings.state_directory + "/watch-state.sqlite3", absent);
    result.set("schema", "ghimera.collection-health/1");
    result.set("policy_sha256", policy);
    result.set("phase", "running");
    result.set("jobs", jobs);
    result.set("active", active);
    result.set("active_capacity", settings.max_active_jobs);
    result.set("capacity", settings.max_jobs ? Value(settings.max_jobs) : Value());
    result.set("retained_checkpoint_bytes", absent ? Value() : Value(static_cast<long long>(saved)));
    result.set("disk_free_bytes", measured ? Value(static_cast<long long>(disk.f_bavail) * static_cast<long long>(disk.f_frsize)) : Value());
    result.set("states", std::move(states));
    if (settings.recovery) {
        result.set("adoption_attempts", attempts);
        result.set("recovery_holds", std::move(holds));
    }
    return result;
}

Value Control::manifest() {
    auto result = Value::object();
    result.set("schema", "ghimera.collection-manifest/1");
    result.set("policy_sha256", policy);
    result.set("service", settings.canonical);
    result.set("collector", settings.options);
    result.set("capabilities", capabilities);
    return result;
}

// Why a cut-off mission may not go on, or nothing.
const char* Control::recovery_hold(const Value& collection, const Value& record) {
    if (record.has("policy_sha256") && record.str("policy_sha256") != policy) return "policy_changed";
    try {
        const bool request = collection.integer("max_items") > 0;
        const auto spec = spec_from_value(request ? fetch("watch_request_specs", collection.str("id")) :
            *fetch("revision:" + collection.str("configuration_id"), collection.str("revision")).find("spec"));
        if (spec.digest != collection.str("spec_sha256")) return "recipe_changed";
        const auto run = collection.str("id") + "-" + collection.str("active_run");
        if (auto saved = state.control_get(ops::acquisition_kind, run)) {
            try {
                const auto receipt = ops::read_acquisition(*saved, run);
                const auto watch = request ? spec.watch_id : "mission-" + collection.str("id");
                const WatchOwner owner{spec.source_id(), watch};
                if (!owner.matches(receipt) || receipt.str("spec_sha256") != spec.digest)
                    return "acquisition_checkpoint_invalid";
            } catch (const std::exception&) { return "acquisition_checkpoint_invalid"; }
        }
    } catch (const std::exception&) { return "recipe_changed"; }
    return collection.integer("recovery_attempts") >= settings.recovery->max_attempts ? "attempts_exhausted" : nullptr;
}

// A mission still marked as running was cut off: this program is only starting.
void Control::settle_interrupted() {
    if (!settings.recovery) return;
    std::string after;
    for (;;) {
        const auto page = state.control_list("collections", after, 100);
        for (const auto& [id, saved] : page) {
            after = id;
            auto collection = json::parse(saved);
            const auto active = collection.str("active_run"), status = collection.str("state");
            if (collection.str("mode") != "mission" || active.empty() || status == "cancelling" || status == "pausing" || status == "held") continue;
            const auto record = fetch("runs:" + id, active);
            if (record.str("state") != "running" || flag(record, "delivery_only")) continue;
            const auto* hold = recovery_hold(collection, record);
            // One started without these settings cannot be compared, so a person decides.
            if (!hold && (settings.recovery->hold || !record.has("policy_sha256"))) hold = "manual_required";
            if (hold) {
                collection.set("state", "held");
                collection.set("recovery_hold", hold);
                put_off(collection, status);
            } else {
                collection.set("recovery_attempts", collection.integer("recovery_attempts") + 1);
            }
            put("collections", id, collection);
        }
        if (page.size() < 100) return;
    }
}

void Control::put_off_missions() {
    for (auto* slot : slots())
        if (*slot && !(*slot)->standing) {
            (*slot)->put_off = true;
            (*slot)->cancel->store(true);
        }
}

Value Control::resolve_mission_site(const Value& config, const Value& body) {
    if (config.str("mode") != "mission") throw BadRequest(409, "mission_configuration_required");
    fields(body, {"url", "site_ids"});
    const auto url = body.str("url");
    if (url.empty() || url.size() > 4096) throw BadRequest(400, "invalid_lead");
    const auto host = public_http_host(url);
    if (host.empty()) throw BadRequest(403, "lead_out_of_scope");
    const auto* choices = body.find("site_ids");
    if (!choices || !choices->is_array() || choices->size() < 2 || choices->size() > 100)
        throw BadRequest(400, "invalid_mission_sites");

    const auto spec = spec_from_value(*config.find("spec"));
    std::set<std::string> seen;
    std::vector<std::string> matches;
    for (const auto& choice : choices->as_array()) {
        if (!choice.is_string() || !segment(choice.as_string()) || !seen.insert(choice.as_string()).second)
            throw BadRequest(400, "invalid_mission_sites");
        const auto& id = choice.as_string();
        const auto site = std::find_if(spec.sites.begin(), spec.sites.end(), [&](const auto& entry) {
            return entry.site_id == id;
        });
        if (site == spec.sites.end() || !site->allows(host)) throw BadRequest(403, "lead_out_of_scope");
        const auto target = site->scope_url(url);
        const bool seed = std::any_of(site->seeds.begin(), site->seeds.end(), [&](const auto& entry) {
            return site->scope_url(entry.url) == target;
        });
        const bool follow = std::any_of(site->follow.begin(), site->follow.end(), [&](const auto& pattern) {
            return Regex(pattern).search(target).has_value();
        });
        if (!seed && !follow) continue;
        const auto checked = mission_lead_scope(spec, id, url, true);
        if (checked.refusal) throw BadRequest(403, checked.refusal);
        matches.push_back(id);
    }
    auto result = Value::object();
    result.set("state", matches.empty() ? "unmatched" : matches.size() == 1 ? "resolved" : "ambiguous");
    if (matches.size() == 1) result.set("site_id", matches.front());
    return result;
}

void Control::require_recipe_admission(const Spec& spec, bool mission) const {
    if (!mission && !flag(settings.options, "raw_store") && spec.edition_sites() == EditionSites::mixed)
        throw BadRequest(409, "mixed_pages_require_raw_store");
    if (!mission && !flag(settings.options, "raw_store") && artifacts::needs_originals(spec))
        throw BadRequest(409, "artifact_requires_raw_store");
    if (!allowed(spec)) throw BadRequest(403, "source_not_allowed");
    require_recipe_capabilities(spec, capabilities, mission);
}

std::string Control::trigger_policy() const {
    auto pinned = policy;
    if (const auto* decisions = settings.options.find("decisions"))
        for (const auto& path : decisions->as_array()) pinned += sha256_hex(read_file(path.as_string()));
    return sha256_hex(pinned);
}

Value Control::prepare_catalog(const profiles::Catalog& next, Value& policies) const {
    for (const auto& [id, plan] : next.plans) {
        if (plan.mode != "research") require_recipe_admission(plan.spec, plan.mode == "mission");
        else {
            if (!settings.runs || !allowed(plan.spec)) throw BadRequest(409, "research_service_or_source_missing");
            policies.set(id, settings.runs->preview(plan));
        }
    }
    return next.plans.empty() ? Value::object() : profiles::bind(next, trigger_policy(), policies);
}

void Control::refresh_returns() {
    std::set<std::string> ids;
    for (const auto& [run, _] : state.control_list("delegation-pending", "", 256)) ids.insert(run);
    pending_delegations = !ids.empty();
    if (!settings.runs) return;
    for (const auto& id : settings.runs->staged_returns()) {
        if (ids.contains(id)) continue;
        if (const auto saved = state.control_get("delegation-status", id))
            settings.runs->resolve_return(id, json::parse(*saved));
    }
    settings.runs->pending_returns(std::move(ids));
}

void Control::load_catalog() {
    // Existing file-based deployments keep their restart behavior until the first explicit activation.
    auto current = state.control_get("catalog", "active");
    if (current) {
        const auto saved = fetch("catalog-snapshots", *current);
        if (!saved.is_null()) catalog = profiles::compile(saved);
        if ((saved.is_null() ? "empty" : catalog.revision) != *current) throw SpecError("catalog snapshot mismatch");
    } else catalog = profiles::installed(specs);
    rules = prepare_catalog(catalog, research_policies);
    refresh_returns();
    pending_events = !state.control_list("trigger-pending", "", 1).empty();
    for (const auto& [target, rule] : rules.members()) {
        pending_events |= flag(rule, "enabled");
        save_rule(rule);
    }
}

void Control::save_rule(Value rule) {
    rule.erase("approval");
    rule.erase("enabled");
    put("trigger-policies", rule.str("required_approval"), rule);
}

void Control::apply_profile(Value& collection) {
    if (!collection.has("next_profile") || !collection.str("active_run").empty()) return;
    const auto scope = "revision:" + collection.str("configuration_id");
    const auto old = fetch(scope, collection.str("revision"));
    const auto next = fetch(scope, collection.str("next_profile"));
    const auto spec = spec_from_value(*next.find("spec"));
    const auto& prior = old.find("spec")->find("sites")->as_array();
    for (size_t i = 0; i < spec.sites.size(); ++i) {
        const auto& route = spec.canonical_value.find("sites")->as_array()[i];
        if (prior.at(i) == route) continue;
        const auto& site = spec.sites[i];
        if (publisher_extraction_changed(prior[i], route))
            state.refresh_publisher_extraction(spec.watch_id, site.site_id);
        state.refresh_discovery(spec.watch_id, site.site_id, site.keeps_discovery_url());
    }
    for (auto field : {"revision", "profile_revision", "spec_sha256", "sites"})
        collection.set(field, *next.find(field));
    collection.set("next_run_at", next_run_after(spec, now_seconds()));
    collection.erase("next_profile");
}

Value Control::catalog_request(const Request& req, const std::string& action) {
    const auto& body = req.body;
    const auto base = catalog.revision.empty() ? "empty" : catalog.revision;
    if (req.method == "GET" && action.empty()) {
        auto result = ai::fields({{"revision", base}, {"managed", state.control_get("catalog", "active").has_value()}});
        try {
            const auto disk = profiles::installed(specs);
            result.set("installed", disk.revision.empty() ? "empty" : disk.revision);
            result.set("drift", disk.revision != catalog.revision);
        } catch (const std::exception&) { result.set("drift", true); result.set("error", "invalid_installed_catalog"); }
        return result;
    }
    if (req.method != "POST" || (action != "preview" && action != "activate" && action != "rollback"))
        throw BadRequest(404, "unknown_route");
    fields(body, {"restore", "base", "review"});
    const bool restore = body.has("restore");
    if ((action == "rollback" && !restore) || (action == "activate" && restore))
        throw BadRequest(400, "wrong_catalog_operation");
    profiles::Catalog next;
    Value policies = Value::object(), bound;
    try {
        if (restore) {
            const auto id = field(body, "restore");
            const auto saved = fetch("catalog-snapshots", id);
            if (!saved.is_null()) next = profiles::compile(saved);
            if ((saved.is_null() ? "empty" : next.revision) != id) throw BadRequest(409, "catalog_snapshot_mismatch");
        } else {
            next = profiles::installed(specs);
            if (next.revision.empty()) throw BadRequest(409, "install_catalog_first");
        }
        bound = prepare_catalog(next, policies);
    } catch (const BadRequest&) { throw; }
    catch (const std::exception&) { throw BadRequest(400, "invalid_catalog_check_file_and_service_preflight"); }
    const auto revision = next.revision.empty() ? "empty" : next.revision;
    const auto diff = profiles::changes(catalog, next);
    auto review = ai::fields({{"base", base}, {"revision", revision}, {"restore", restore}, {"changes", diff},
                              {"triggers", bound}, {"policies", policies}, {"deployment", trigger_policy()}});
    if (next.delegations.size()) review.set("delegations", delegation::bind(next, trigger_policy(), policies));
    review.set("review", ai::content_digest_of(review));
    if (action == "preview") {
        auto renew = Value::array();
        for (const auto& [id, rule] : bound.members())
            if (flag(rule, "enabled") && rule.str("required_approval") != rule.str("approval")) renew.push(id);
        review.set("renew_approval", renew);
        review.set("profiles", *next.preview().find("profiles"));
        return review;
    }
    if (field(body, "base") != base || field(body, "review") != review.str("review"))
        throw BadRequest(409, "stale_catalog_review");
    state.transaction([&] {
        for (const auto& [name, change] : diff.members()) {
            const auto old = catalog.plans.find(name);
            if (old == catalog.plans.end()) continue;
            if (change.as_string() == "fresh_identity_required") throw BadRequest(409, "fresh_profile_name_required");
            if (old->second.mode != "standing") continue;
            const auto owner = state.control_get("standing_owner", old->second.spec.watch_id);
            if (!owner) continue;
            auto held = fetch("collections", *owner);
            if (held.str("profile") != name || held.str("state") == "stopped") continue;
            if (held.has("pending_revision")) throw BadRequest(409, "publisher_refresh_pending");
            if (change.as_string() == "retire" || change.as_string() == "disable") {
                held.erase("next_profile");
                held.set("state", "stopped");
            } else {
                const auto& plan = next.plans.at(name);
                const auto was = fetch("revision:" + held.str("configuration_id"), held.str("revision"));
                if (!profiles::compatible(spec_from_value(*was.find("spec")), plan.spec))
                    throw BadRequest(409, "standing_revision_requires_backfill");
                const auto config = register_plan(name, plan);
                held.set("next_profile", config.str("revision"));
                apply_profile(held);
            }
            put("collections", *owner, held);
        }
        for (const auto& [target, rule] : bound.members()) {
            save_rule(rule);
            const auto* old = rules.find(target);
            if (restore && (!old || *old != rule)) state.control_set("trigger-pause", target, "1");
        }
        put("catalog-snapshots", base, catalog.document);
        put("catalog-snapshots", revision, next.document);
        state.control_set("catalog", "active", revision);
        review.set("activated_at", now_seconds());
        put("catalog-history", std::to_string(static_cast<long long>(now_seconds() * 1000000)), review);
    });
    catalog = std::move(next);
    research_policies = std::move(policies);
    rules = std::move(bound);
    pending_events = true;
    if (pending_delegations) {
        const auto current = bindings();
        for (const auto& [run, _] : state.control_list("delegation-pending", "", 256)) {
            delegation::Request request{fetch("delegation-requests", run)};
            if (request.approved(current, static_cast<long long>(now_seconds()))) continue;
            const auto id = request.parameters.str("collection_id");
            auto item = fetch("collections", id);
            if (!item.str("active_run").empty()) {
                if (auto slot = working_on(id)) slot->cancel->store(true);
                item.set("state", "cancelling");
                item.set("completion_reason", "authorization_refused");
                put("collections", id, item);
            }
        }
    }
    return review;
}

Value Control::register_plan(const std::string& id, const profiles::Plan& plan) {
    const auto config_id = "p-" + sha256_hex(id).substr(0, 32);
    auto value = plan.limits;
    value.set("id", config_id);
    value.set("mode", plan.mode);
    value.set("profile", id);
    value.set("profile_revision", plan.revision);
    value.set("sites", plan.sites);
    return save_configuration(value, plan.spec);
}

void Control::process_events() {
    auto inspect = [&](const std::string& mode, const std::string& id) -> std::string {
        if (mode == "research") return settings.runs ? settings.runs->inspect(id).str("phase") : "";
        const auto value = state.control_get("collections", id);
        return value ? json::parse(*value).str("state") : "";
    };
    profiles::dispatch(state, rules, now_seconds(), inspect, [&](const Value& event) {
        const auto target = event.str("target");
        const auto& plan = catalog.plans.at(target);
        std::string current;
        try { current = trigger_policy(); }
        catch (const std::exception&) { throw profiles::Denied("policy_unavailable"); }
        if (rules.find(target)->str("policy_sha256") != current) throw profiles::Denied("policy_changed");
        try {
            if (plan.mode == "research") {
                settings.runs->submit_profile(plan, event.str("key"), research_policies.str(target));
            } else {
                auto config = register_plan(target, plan);
                config.set("trigger", ai::fields({{"event_id", event.str("id")}, {"authorization", event.str("authorization")}}));
                auto body = ai::fields({{"configuration_id", config.str("id")}, {"revision", config.str("revision")}});
                activate(body, config, plan.spec, event.str("job_id"));
            }
        } catch (const BadRequest& e) { throw profiles::Denied(e.what()); }
        catch (const std::invalid_argument&) { throw profiles::Denied("research_admission_refused"); }
    });
    if (rules.size() == 0) pending_events = !state.control_list("trigger-pending", "", 1).empty();
}

Value Control::delegate(const std::string& caller, Value selection, const std::string& key) {
    const auto& plan = catalog.plans.at(caller);
    if (plan.research.has("delegation")) {
        const auto installed = plan.research.str("delegation");
        if (!selection.is_object() || (selection.has("binding") && selection.str("binding") != installed))
            throw BadRequest(409, "delegation_binding_pinned");
        selection.set("binding", installed);
    }
    delegation::Request request;
    try {
        request = delegation::resolve(bindings(), caller, selection, key, static_cast<long long>(now_seconds()));
        if (settings.runs->preview(catalog.plans.at(caller)) != request.parameters.str("research_sha256"))
            throw BadRequest(409, "research_policy_changed");
        // Account for the outer request, approval, usage and bounded status fields separately from rows.
        const auto room = settings.runs->input_room(plan) - static_cast<long long>(json::dump(request.parameters).size()) - 8192;
        if (room <= 0) throw BadRequest(409, "research_command_input_too_small");
        request.parameters.set("handoff_bytes", room);
        if (key.empty()) {
            auto preview = request.parameters;
            preview.erase("run_id");
            preview.erase("collection_id");
            return preview;
        }
        // Pending collections also need a retained research slot when their evidence arrives.
        if (!settings.runs->reserve_return(request.parameters.str("run_id")))
            throw BadRequest(409, "research_capacity");
        pending_delegations = true;  // Reconcile even if the admission transaction rolls back.
        delegation::admit(state, request, key);
    } catch (const SpecError&) { throw BadRequest(409, "delegation_outside_approval"); }
    catch (const std::length_error&) { throw BadRequest(409, "delegation_capacity"); }
    const auto& p = request.parameters;
    const auto& target = catalog.plans.at(p.str("template"));
    auto config = register_plan(p.str("template"), target);
    config.set("delegation", p);
    auto start = ai::fields({{"configuration_id", config.str("id")}, {"revision", config.str("revision")}});
    activate(start, config, target.spec, p.str("collection_id"));
    pending_delegations = true;
    return ai::fields({{"run_id", p.str("run_id")}, {"collection_id", p.str("collection_id")},
                       {"request_sha256", request.id()}, {"phase", "collecting"}});
}

std::pair<int, Value> Control::profile_request(const Request& req, const std::vector<std::string>& p) {
    const auto get = req.method == "GET";
    const auto& body = req.body;
    if (p[2] == "delegations") {
        if (get && p.size() == 3) return {200, bindings()};
        if (p.size() < 4 || !state.control_get("delegation-requests", p[3])) throw BadRequest(404, "unknown_delegation");
        if (get && p.size() == 4) return {200, delegation::inspect(state, p[3], settings.runs.get())};
        if (!get && p.size() == 5 && p[4] == "retire") {
            fields(body, {"request_sha256", "apply"});
            if (!settings.runs) throw BadRequest(409, "research_unavailable");
            const auto digest = field(body, "request_sha256");
            const auto apply = flag(body, "apply");
            try { return {200, delegation::retire(state, p[3], digest, apply, *settings.runs)}; }
            catch (const std::invalid_argument&) { throw BadRequest(409, "delegation_not_settled_or_changed"); }
            catch (const std::exception&) { throw BadRequest(503, "delegation_archive_unavailable"); }
        }
        if (!get && p.size() == 5 && p[4] == "retry") {
            fields(body, {"request_sha256"});
            const auto status = delegation::inspect(state, p[3], settings.runs.get());
            if (status.str("phase") != "handoff_held" || status.str("request_sha256") != field(body, "request_sha256"))
                throw BadRequest(409, "handoff_not_held");
            auto phase = ai::fields({{"phase", "collecting"}});
            put("delegation-status", p[3], phase);
            pending_delegations = true;
            return {202, phase};
        }
        if (!get && p.size() == 5 && p[4] == "reconcile") {
            fields(body, {"action", "attempt", "request_sha256"});
            Value result;
            try { state.transaction([&] { result = delegation::reconcile(state, p[3], body); }); }
            catch (const std::invalid_argument&) { throw BadRequest(409, "stale_reconciliation"); }
            return {200, result};
        }
        throw BadRequest(404, "unknown_route");
    }
    if (p[2] == "events" && get) {
        if (p.size() == 3) return {200, list("trigger-events", req.after)};
        if (p.size() == 4) {
            auto event = fetch("trigger-events", p[3]);
            event.set("policy", fetch("trigger-policies", event.str("authorization")));
            return {200, event};
        }
    }
    if (p[2] == "profile-runs" && !get && p.size() == 5 && (p[4] == "proposals" || p[4] == "promotions")) {
        const auto mission = ai::fields({{"id", p[3]}, {"mode", "research"}});
        return {p[4] == "proposals" ? 200 : 202, promote_site(mission, body, p[4] == "proposals")};
    }
    if (p[2] == "profile-runs" && get && p.size() == 4) {
        if (auto origin = state.control_get("trigger-job", p[3])) return {200, fetch("trigger-events", *origin)};
        return {200, fetch("profile-admissions", p[3])};
    }
    if (p[2] == "triggers") {
        if (get && p.size() == 3) return {200, profiles::status(state, rules, now_seconds())};
        if (!get && p.size() == 5 && rules.has(p[3]) && (p[4] == "pause" || p[4] == "resume")) {
            fields(body, {"authorization"});
            if (field(body, "authorization") != rules.find(p[3])->str("required_approval"))
                throw BadRequest(409, "stale_authorization");
            if (p[4] == "pause") state.control_set("trigger-pause", p[3], "1");
            else state.control_erase("trigger-pause", p[3]);
            return {200, *profiles::status(state, rules, now_seconds()).find(p[3])};
        }
    }
    if (p[2] == "sites" && get) {
        auto definitions = Value::object();
        for (const auto& [name, plan] : catalog.plans)
            for (const auto& [id, digest] : plan.sites.members()) {
                if (!definitions.has(id)) definitions.set(id, ai::fields({{"revision", digest}, {"profiles", Value::array()}}));
                definitions.find(id)->find("profiles")->push(name);
            }
        if (p.size() == 3) return {200, definitions};
        if (p.size() == 4 && definitions.has(p[3])) return {200, *definitions.find(p[3])};
    }
    if (p[2] != "profiles") throw BadRequest(404, "unknown_route");
    if (get && p.size() == 3) {
        auto preview = catalog.preview();
        if (catalog.delegations.size()) preview.set("delegations", bindings());
        preview.set("triggers", profiles::status(state, rules, now_seconds()));
        return {200, preview};
    }
    if (p.size() < 4 || !catalog.plans.contains(p[3])) throw BadRequest(404, "unknown_profile");
    const auto& plan = catalog.plans.at(p[3]);
    if (get && p.size() == 4) {
        auto response = plan.summary();
        if (plan.enabled && plan.mode == "research" && settings.runs) {
            try { response.set("publication_revision", settings.runs->preview(plan)); }
            catch (const std::exception&) { response.set("publication_refusal", "research_policy_unavailable"); }
        }
        return {200, response};
    }
    if (get || p.size() != 5) throw BadRequest(404, "unknown_route");
    if (!plan.enabled) throw BadRequest(409, "profile_disabled");
    if (field(body, "revision") != plan.revision) throw BadRequest(409, "stale_profile");
    if (p[4] == "register" && plan.mode != "research") {
        fields(body, {"revision"});
        Value result;
        state.transaction([&] { result = register_plan(p[3], plan); });
        return {201, result};
    }
    if (p[4] == "preview" && plan.mode == "research") {
        fields(body, {"revision", "delegation"});
        return {200, delegate(p[3], body.has("delegation") ? *body.find("delegation") : Value::object(), "")};
    }
    if (p[4] != "start") throw BadRequest(404, "unknown_route");
    fields(body, {"revision", "idempotency_key", "run_now", "delegation"});
    if (body.has("delegation") && plan.mode != "research") throw BadRequest(400, "invalid_delegation_caller");
    if (plan.mode != "standing" && body.has("run_now")) throw BadRequest(400, "invalid_mode");
    return {202, replay("profile:" + p[3], body, [&] {
        const auto key = "manual:" + p[3] + ":" + field(body, "idempotency_key");
        auto admission = plan.summary();
        admission.set("profile", p[3]);
        admission.set("authorization", "operator");
        admission.set("key", key);
        Value result;
        if (plan.mode == "research") {
            auto selection = body.has("delegation") ? *body.find("delegation") : Value::object();
            if (body.has("delegation") || plan.research.has("delegation")) {
                result = delegate(p[3], selection, key);
                admission.set("request_sha256", result.str("request_sha256"));
                admission.set("collection_id", result.str("collection_id"));
            } else {
                try { result = settings.runs->submit_profile(plan, key, research_policies.str(p[3])); }
                catch (const std::invalid_argument&) { throw BadRequest(409, "research_admission_refused"); }
            }
            admission.set("research_sha256", research_policies.str(p[3]));
        } else {
            auto config = register_plan(p[3], plan);
            auto start = body;
            start.set("configuration_id", config.str("id"));
            start.set("revision", config.str("revision"));
            result = activate(start, config, plan.spec, sha256_hex("collection:" + key).substr(0, 32));
        }
        const auto job = plan.mode == "research" ? result.str("run_id") : result.str("id");
        admission.set("job_id", job);
        put("profile-admissions", job, admission);
        return result;
    })};
}

Value Control::configuration(const Value& body) {
    fields(body, {"id", "mode", "recipe", "max_requests", "max_seconds", "source_ready_delay_ms"});
    const auto id = field(body, "id"), mode = field(body, "mode"), recipe = field(body, "recipe");
    if (mode != "standing" && mode != "mission") throw BadRequest(400, "invalid_mode");
    const auto max_requests = body.integer("max_requests"), max_seconds = body.integer("max_seconds");
    if ((mode == "standing" && (body.has("max_requests") || body.has("max_seconds"))) ||
        (mode == "mission" && (max_requests < 1 || max_requests > 10000 || max_seconds < 1 || max_seconds > 86400)))
        throw BadRequest(400, "invalid_budget");
    if (body.has("source_ready_delay_ms") &&
        (mode != "mission" || body.integer("source_ready_delay_ms", -1) < 0 ||
         body.integer("source_ready_delay_ms") > profiles::max_source_ready_delay_ms(max_seconds)))
        throw BadRequest(400, "invalid_source_ready_delay");
    Spec spec;
    try { spec = load_spec_file(specs + "/" + recipe + ".toml"); }
    catch (const std::exception&) { throw BadRequest(400, "invalid_recipe"); }
    require_recipe_admission(spec, mode == "mission");
    Value value;
    state.transaction([&] { value = save_configuration(body, spec); });
    return value;
}

// Called within the caller's transaction, also when admitting a triggered mission.
Value Control::save_configuration(Value value, const Spec& spec) {
    const auto id = value.str("id"), mode = value.str("mode");
    value.set("spec", spec.canonical_value);
    const auto revision = sha256_hex(canonical_bytes(value));
    value.set("revision", revision);
    value.set("spec_sha256", spec.digest);
    value.set("watch_id", spec.watch_id);
    value.set("record_source", spec.record_source);
    auto previous = state.control_get("configs", id);
    if (previous) {
        auto old = json::parse(*previous);
        if (old.str("mode") != mode || !spec.owner().matches(old))
            throw BadRequest(409, "configuration_identity_changed");
        if (mode == "standing" && old.str("spec_sha256") != spec.digest) {
            auto old_spec = fetch("revision:" + id, old.str("revision"));
            if (!(value.has("profile") ? profiles::compatible : standing_revision_allowed)(spec_from_value(*old_spec.find("spec")), spec))
                throw BadRequest(409, "standing_revision_requires_backfill");
        }
    }
    put("revision:" + id, revision, value);
    value.erase("spec");
    put("configs", id, value);
    return value;
}

Value Control::replay(const std::string& route, const Value& body, const std::function<Value()>& operation) {
    auto key = field(body, "idempotency_key");
    auto digest = sha256_hex(canonical_bytes(body));
    Value result;
    state.write_with_pending([&] {
        auto held = state.control_get("idempotency:" + route, key);
        if (held) {
            auto value = json::parse(*held);
            if (value.str("request_sha256") != digest) throw BadRequest(409, "idempotency_conflict");
            result = *value.find("response");
            return;
        }
        result = operation();
        Value value = Value::object();
        value.set("request_sha256", digest);
        value.set("response", result);
        put("idempotency:" + route, key, value);
    });
    return result;
}

Value Control::queue(Value& collection, double now, const Value& leads, const std::string& round_id,
                     bool delivery_only, const Value& capture, std::optional<double> scheduled) {
    auto id = collection.str("id");
    auto existing = collection.str("active_run");
    if (!existing.empty()) return fetch("runs:" + id, existing);
    if (draining && !delivery_only) throw BadRequest(409, "service_draining");
    // Timed runs already checked on this controller thread before advancing
    // their schedule. A second sample could turn a deferral into an exception
    // in tick(). Starting the job still requires a live permit.
    if (!scheduled) {
        if (auto reason = queue_refusal(collection.str("mode") == "standing" && !collection.integer("max_items")); !reason.empty())
            throw BadRequest(409, reason.c_str());
    }
    const auto number = collection.integer("run_count") + 1;
    const std::string ordinal = std::to_string(number);
    const auto run_id = std::string(16 - ordinal.size(), '0') + ordinal;
    Value record = Value::object();
    record.set("id", run_id);
    record.set("state", "queued");
    record.set("queued_at", now);
    for (auto key : {"revision", "profile_revision", "authorization", "trigger"})
        if (const auto* value = collection.find(key)) record.set(key, *value);
    if (!delivery_only && collection.has("profile") && collection.str("mode") == "standing") {
        // A queued observation may survive activation and recovery. Only rules already
        // present with this exact approval at queue time may receive it.
        auto pins = Value::object();
        for (const auto& [target, rule] : rules.members())
            if (flag(rule, "enabled") && rule.str("watch") == collection.str("profile"))
                pins.set(target, ai::content_digest_of(rule));
        record.set("trigger_pins", pins);
    }
    if (scheduled) record.set("scheduled_at", *scheduled);
    if (delivery_only) record.set("delivery_only", true);
    if (!capture.is_null()) record.set("capture", capture);
    if (!round_id.empty()) {
        record.set("round_id", round_id);
        if (!leads.is_null()) record.set("leads", leads);
    }
    collection.set("active_run", run_id);
    collection.set("run_count", number);
    put("runs:" + id, run_id, record);
    put("collections", id, collection);
    return record;
}

Value Control::start(const Value& body) {
    fields(body, {"configuration_id", "revision", "idempotency_key", "run_now", "await_rounds", "defer_initial_run"});
    return replay("start", body, [&] {
        auto config_id = field(body, "configuration_id"), revision = field(body, "revision");
        auto config = fetch("revision:" + config_id, revision);
        auto id = sha256_hex("collection:" + field(body, "idempotency_key")).substr(0, 32);
        return activate(body, config, spec_from_value(*config.find("spec")), id);
    });
}

Value Control::activate(const Value& body, const Value& config, const Spec& spec, const std::string& id, const Value& promotion) {
    const auto config_id = field(body, "configuration_id"), revision = field(body, "revision");
    if (draining) throw BadRequest(409, "service_draining");
    bool standing = config.str("mode") == "standing";
    if (config.has("profile") && state.control_get("catalog", "active") &&
        (!catalog.plans.contains(config.str("profile")) || !catalog.plans.at(config.str("profile")).enabled ||
         catalog.plans.at(config.str("profile")).revision != config.str("profile_revision")))
        throw BadRequest(409, "retired_profile_revision");
    require_recipe_admission(spec, !standing);
    if ((!standing && body.has("run_now")) ||
        (standing && (body.has("await_rounds") || body.has("defer_initial_run"))))
        throw BadRequest(400, "invalid_mode");
    const bool deferred = flag(body, "defer_initial_run");
    const bool planner = flag(body, "await_rounds");
    if (deferred && !planner) throw BadRequest(400, "invalid_mode");
    const bool run_now = standing ? flag(body, "run_now") : !deferred;
    if (standing) {
        if (!delivery::claim_watch(state, spec)) throw BadRequest(409, "first_alert_provider_owned");
        auto owner = state.control_get("standing_owner", spec.watch_id);
        if (owner) {
            auto previous = fetch("collections", *owner);
            if (previous.str("state") != "stopped" || !previous.str("active_run").empty() ||
                previous.str("configuration_id") != config_id)
                throw BadRequest(409, "standing_already_active_or_owned");
            if (previous.str("revision") != revision) {
                const auto old = fetch("revision:" + config_id, previous.str("revision"));
                const auto& routes = old.find("spec")->find("sites")->as_array();
                const auto& new_routes = spec.canonical_value.find("sites")->as_array();
                for (size_t i = 0; i < spec.sites.size(); ++i) {
                    const auto& site = spec.sites[i];
                    const auto prior = std::find_if(routes.begin(), routes.end(), [&](const auto& route) {
                        return route.str("site_id") == site.site_id;
                    });
                    if (site.keeps_discovery_url() && prior != routes.end() &&
                        publisher_extraction_changed(*prior, new_routes[i]))
                        state.refresh_publisher_extraction(spec.watch_id, site.site_id);
                    else if (!site.document_config_sha256.empty() &&
                             (prior == routes.end() || prior->str("document_config_sha256") != site.document_config_sha256))
                        state.refresh_discovery(spec.watch_id, site.site_id, site.keeps_discovery_url());
                }
            }
        }
    }
    if (!standing) admit_mission();
    const double now = now_seconds();
    Value collection = Value::object();
    collection.set("id", id);
    collection.set("configuration_id", config_id);
    collection.set("revision", revision);
    collection.set("spec_sha256", spec.digest);
    collection.set("record_source", spec.record_source);
    collection.set("mode", config.str("mode"));
    collection.set("state", standing ? "active" : deferred ? "awaiting_round" : "queued");
    collection.set("created_at", now);
    for (auto key : {"profile", "profile_revision", "sites"})
        if (auto value = config.find(key)) collection.set(key, *value);
    if (auto origin = config.find("trigger")) collection.set("trigger", *origin);
    if (config.has("profile")) collection.set("authorization", config.has("trigger") ? config.find("trigger")->str("authorization") : "operator");
    collection.set("run_count", 0);
    if (standing) {
        collection.set("next_run_at", next_run_after(spec, now));
        state.control_set("standing_owner", spec.watch_id, id);
        if (!promotion.is_null()) collection.set("promoted_from", promotion);
    } else {
        collection.set("deadline", now + config.integer("max_seconds"));
        collection.set("max_requests", config.integer("max_requests"));
        if (run_now && config.integer("source_ready_delay_ms") > 0)
            collection.set("source_ready_at", now + config.integer("source_ready_delay_ms") / 1000.0);
        if (auto p = config.find("delegation")) {
            collection.set("authorization", p->str("approval"));
            collection.set("delegation", p->str("run_id"));
            collection.set("request_sha256", ai::content_digest_of(*p));
            collection.set("deadline", p->integer("deadline"));
            collection.set("max_requests", p->integer("max_requests"));
        }
        if (body.has("await_rounds")) collection.set("await_rounds", planner);
    }
    if (run_now) queue(collection, now);
    else put("collections", id, collection);
    return collection;
}

Value Control::promote_site(const Value& mission, const Value& body, bool propose) {
    const auto mission_id = mission.str("id");
    const bool research = mission.str("mode") == "research";
    if (propose) fields(body, {"run_id", "url"});
    else fields(body, {"run_id", "url", "configuration_id", "revision", "idempotency_key", "run_now"});
    auto operation = [&] {
        if ((!research && mission.str("mode") != "mission") || mission.has("request_id"))
            throw BadRequest(409, "promotion_requires_mission");
        const auto run_id = field(body, "run_id");
        const auto origin = public_http_origin(body.str("url"));
        if (origin.empty()) throw BadRequest(400, "invalid_promotion_url");
        if (research) {
            if (run_id != mission_id || !settings.runs || !settings.runs->contains_origin(run_id, origin))
                throw BadRequest(403, "promotion_origin_not_delivered");
        } else {
            const auto run = fetch("runs:" + mission_id, run_id);
            const auto* receipt = run.find("receipt");
            if (run.str("state") != "completed" || !receipt || receipt->str("run_id") != mission_id + "-" + run_id)
                throw BadRequest(409, "promotion_requires_completed_run");
            const auto* feed = receipt->find("feed");
            const auto* batches = feed ? feed->find("batches") : nullptr;
            const auto contains_origin = [&](const Value& batch) {
                const auto* origins = batch.find("evidence_origins");
                return batch.integer("written") > 0 && origins && origins->is_array() &&
                       std::find(origins->as_array().begin(), origins->as_array().end(), Value(origin)) != origins->as_array().end();
            };
            if (!batches || !batches->is_array() || !std::any_of(batches->as_array().begin(), batches->as_array().end(), contains_origin))
                throw BadRequest(403, "promotion_origin_not_delivered");
        }
        auto promotion = ai::fields({{"run_id", run_id}, {"origin", origin}});
        promotion.set(research ? "research_id" : "collection_id", mission_id);
        if (propose) return promotion;
        const auto config = fetch("revision:" + field(body, "configuration_id"), field(body, "revision"));
        const auto spec = spec_from_value(*config.find("spec"));
        if (config.str("mode") != "standing" || spec.sites.size() != 1 || spec.sites.front().seeds.empty() ||
            !std::all_of(spec.sites.front().seeds.begin(), spec.sites.front().seeds.end(), [&](const auto& seed) {
                return public_http_origin(seed.url) == origin;
            })) throw BadRequest(403, "promotion_recipe_origin_mismatch");
        if (state.control_get("standing_owner", spec.watch_id) || state.has_items(spec.watch_id))
            throw BadRequest(409, "promotion_requires_fresh_watch");
        const auto id = sha256_hex("mission-promotion:" + mission_id + ":" + field(body, "idempotency_key")).substr(0, 32);
        return activate(body, config, spec, id, promotion);
    };
    if (propose) return operation();
    return replay("promote-site:" + mission_id, body, operation);
}

std::string watch_request_collection(const std::string& request_id) {
    return sha256_hex("watch-request:" + request_id).substr(0, 32);
}

Value Control::start_watch_request(const Value& body) {
    if (!flag(capabilities, "watch_requests")) throw BadRequest(409, "watch_requests_disabled");
    WatchRequest request;
    try { request = watch_request_from_value(body); }
    catch (const SpecError&) { throw BadRequest(400, "invalid_watch_request"); }
    if (!allowed(request.spec) || !watch_request_allowed(request.spec))
        throw BadRequest(403, "watch_request_source_not_allowed");
    auto command = body;
    command.set("idempotency_key", request.id);
    return replay("watch-request", command, [&] {
        admit_mission();
        if (draining) throw BadRequest(409, "service_draining");
        const auto now = now_seconds();
        const auto id = watch_request_collection(request.id);
        Value collection = Value::object();
        collection.set("id", id);
        collection.set("mode", "mission");
        collection.set("state", "queued");
        collection.set("created_at", now);
        collection.set("run_count", 0);
        collection.set("request_id", request.id);
        collection.set("requested_by", request.requested_by);
        collection.set("record_source", request.spec.record_source);
        collection.set("watch_id", request.spec.watch_id);
        collection.set("spec_sha256", request.spec.digest);
        collection.set("deadline_seconds", request.deadline_seconds);
        collection.set("max_items", request.max_items);
        put("watch_request_specs", id, request.spec.canonical_value);
        queue(collection, now);
        return collection;
    });
}

void Control::admit_mission() {
    if (!settings.max_jobs) return;
    long long held = 0;
    for (const auto& count : state.mission_counts()) held += count.missions;
    if (held >= settings.max_jobs) throw BadRequest(409, "mission_capacity_exhausted");
}

Value Control::action(Value collection, const Value& body) {
    fields(body, {"action", "idempotency_key"});
    auto id = collection.str("id");
    return replay("action:" + id, body, [&] {
        auto verb = field(body, "action"), status = collection.str("state");
        if (collection.has("delegation") && verb != "pause" && verb != "resume" && verb != "cancel" && verb != "retry_delivery" &&
            !(verb == "recover" && collection.str("recovery_hold") != "provider_outcome_unknown"))
            throw BadRequest(409, "delegation_action_refused");
        const bool waiting = status == "paused" || status == "held";
        const bool mission = collection.str("mode") == "mission";
        if (verb == "retry_delivery" && status != "cancelling" && !(mission && (waiting || status == "pausing")))
            return queue(collection, now_seconds(), {}, "", true);
        if (collection.str("mode") == "standing") {
            if (verb == "run_now" && status == "active") return queue(collection, now_seconds());
            if (verb == "pause" && status == "active") collection.set("state", "paused");
            else if (verb == "resume" && status == "paused") {
                auto config = fetch("revision:" + collection.str("configuration_id"), collection.str("revision"));
                auto spec = spec_from_value(*config.find("spec"));
                collection.set("next_run_at", next_run_after(spec, now_seconds()));
                collection.erase("recovery_hold");
                collection.set("state", "active");
            } else if (verb == "stop" && (status == "active" || status == "paused")) collection.set("state", "stopped");
            else throw BadRequest(409, "invalid_transition");
        } else if (verb == "pause" && (status == "queued" || status == "running" || status == "awaiting_round")) {
            put_off(collection, status);
            auto* active = working_on(id);
            collection.set("state", active ? "pausing" : "paused");
            if (active) {
                active->put_off = true;
                active->cancel->store(true);
            }
            put("collections", id, collection);
            return collection;
        } else if ((verb == "resume" && status == "paused") || (verb == "recover" && status == "held")) {
            const auto active = collection.str("active_run");
            auto record = active.empty() ? Value{} : fetch("runs:" + id, active);
            if (record.str("state") != "queued" && !active.empty()) {
                if (auto reason = queue_refusal(collection.str("mode") == "standing" && !collection.integer("max_items")); !reason.empty())
                    throw BadRequest(409, reason.c_str());
            }
            if (verb == "recover") {
                if (!settings.recovery) throw BadRequest(409, "recovery_disabled");
                if (const auto* hold = recovery_hold(collection, record)) throw BadRequest(409, hold);
                collection.set("recovery_attempts", collection.integer("recovery_attempts") + 1);
            }
            take_up(collection, record);
            if (!record.is_null()) put("runs:" + id, active, record);
            put("collections", id, collection);
            return collection;
        } else if (verb == "forget" && (status == "completed" || status == "failed" || status == "cancelled") && collection.str("active_run").empty()) {
            const auto watch = collection.str("watch_id", "mission-" + id);
            if (state.has_pending_watch(collection.str("record_source"), watch))
                throw BadRequest(409, "delivery_pending");
            // The run records go. Evidence files and the action receipt survive.
            state.control_clear("runs:" + id);
            state.control_clear("unobserved_captures:" + id);
            for (const auto* kind : {"collections", "mission_requests", "watch_request_specs", "mission-acquisition-checkpoint"}) state.control_erase(kind, id);
            collection.set("state", "forgotten");
            return collection;
        } else if ((verb == "complete" || verb == "cancel") && waiting) {
            collection.set("state", verb == "cancel" ? "cancelled" : "completed");
            forget_putting_off(collection);
        } else if (verb == "complete" && status == "awaiting_round") {
            collection.set("state", "completed");
        } else if (verb == "cancel" && status == "awaiting_round") {
            collection.set("state", "cancelled");
        } else if (verb == "complete" && (status == "queued" || status == "running")) {
            collection.set("state", "completing");
        } else if (verb == "cancel" && (status == "queued" || status == "running" || status == "completing" || status == "pausing")) {
            collection.set("state", "cancelling");
            forget_putting_off(collection);
        } else {
            throw BadRequest(409, "invalid_transition");
        }
        const auto active = collection.str("active_run");
        if (!active.empty()) {
            auto record = fetch("runs:" + id, active);
            if ((record.str("state") == "queued" || (mission && waiting) ||
                 (verb == "stop" && collection.str("recovery_hold") == "acquisition_checkpoint_invalid")) && (verb == "cancel" || verb == "pause" || verb == "stop" || verb == "complete")) {
                record.set("state", "cancelled");
                record.set("finished_at", now_seconds());
                put("runs:" + id, active, record);
                state.control_erase(ops::acquisition_kind, id + "-" + active);
                collection.erase("active_run");
                if (verb == "cancel") collection.set("state", "cancelled");
                if (verb == "complete") collection.set("state", "completed");
            }
        }
        apply_publisher_refresh(collection);
        put("collections", id, collection);
        if (verb == "cancel") {
            if (auto* active = mission ? working_on(id) : nullptr) active->cancel->store(true);
        }
        return collection;
    });
}

Value Control::publisher_refresh(Value collection, const Value& body, bool preview) {
    if (preview) fields(body, {"recipe", "expected_revision", "apply_extraction"});
    else fields(body, {"recipe", "expected_revision", "idempotency_key", "expected_spec_sha256", "apply_extraction"});
    const auto apply_extraction = flag(body, "apply_extraction");
    const auto expected_digest = body.str("expected_spec_sha256");
    if (body.has("expected_spec_sha256") &&
        (expected_digest.size() != 64 || expected_digest.find_first_not_of("0123456789abcdef") != std::string::npos))
        throw BadRequest(400, "invalid_expected_spec_sha256");
    const auto id = collection.str("id");
    auto prepare = [&] {
        if (!flag(capabilities, "publisher_refresh")) throw BadRequest(409, "publisher_refresh_disabled");
        const auto status = collection.str("state");
        if (collection.str("mode") != "standing" || (status != "active" && status != "paused"))
            throw BadRequest(409, "publisher_refresh_requires_standing_watch");
        const auto config_id = collection.str("configuration_id");
        const auto current = collection.str("revision");
        auto desired = collection.str("pending_revision", current);
        if (field(body, "expected_revision") != desired) throw BadRequest(409, "revision_conflict");
        auto previous = fetch("revision:" + config_id, desired);
        auto base = spec_from_value(*previous.find("spec"));
        if (!base.output().refreshable || base.edition_sites() != EditionSites::all || !allowed(base))
            throw BadRequest(409, "publisher_refresh_requires_web_news");

        const auto recipe = field(body, "recipe");
        Spec incoming;
        try { incoming = load_spec_file(specs + "/" + recipe + ".toml"); }
        catch (const std::exception&) { throw BadRequest(400, "invalid_recipe"); }
        if (incoming.owner() != base.owner() || incoming.edition_sites() != EditionSites::all)
            throw BadRequest(409, "configuration_identity_changed");

        const auto hosts_key = "publisher_host_owners:" + base.watch_id;
        const auto exact_hosts_key = "publisher_exact_hosts:" + base.watch_id;
        const auto sites_key = "publisher_site_profiles:" + base.watch_id;
        const auto owner_key = [](const std::string& host) {
            if (host.starts_with('.')) throw BadRequest(409, "publisher_refresh_requires_exact_hosts");
            return host.starts_with("www.") ? host.substr(4) : host;
        };
        const auto remember = [&](const Site& site, const Value& canonical) {
            for (const auto& host : site.hosts) {
                const auto key = owner_key(host);
                auto owner = state.control_get(hosts_key, key);
                if (owner && *owner != site.site_id) throw BadRequest(409, "publisher_identity_conflict");
                if (!owner) state.control_set(hosts_key, key, site.site_id);
                if (!state.control_get(exact_hosts_key, host)) state.control_set(exact_hosts_key, host, site.site_id);
            }
            put(sites_key, site.site_id, canonical);
        };
        const auto& profiles = base.canonical_value.find("sites")->as_array();
        for (size_t i = 0; i < base.sites.size(); ++i) remember(base.sites[i], profiles[i]);

        Value routes = Value::array();
        Value source_ids = Value::object();
        Value prior_ids = Value::object();
        if (const auto* known = previous.find("manifest_site_ids")) prior_ids = *known;
        else for (const auto& site : base.sites) prior_ids.set(site.site_id, site.site_id);
        std::set<std::string> used;
        const auto& recipes = incoming.canonical_value.find("sites")->as_array();
        for (size_t i = 0; i < incoming.sites.size(); ++i) {
            auto site = incoming.sites[i];
            std::set<std::string> owners;
            for (const auto& host : site.hosts)
                if (auto owner = state.control_get(hosts_key, owner_key(host))) owners.insert(*owner);
            if (owners.size() > 1 || (owners.empty() && state.control_get(sites_key, site.site_id)))
                throw BadRequest(409, "publisher_identity_conflict");
            if (!owners.empty()) site.site_id = *owners.begin();
            if (!used.insert(site.site_id).second) throw BadRequest(409, "publisher_identity_conflict");
            source_ids.set(site.site_id, incoming.sites[i].site_id);
            auto route = recipes[i];
            if (!owners.empty()) {
                route = fetch(sites_key, site.site_id);
                for (const auto* key : {"hosts", "seeds", "follow"}) route.set(key, *recipes[i].find(key));
                if (const auto* policy = recipes[i].find("document_config_sha256")) route.set("document_config_sha256", *policy);
                if (const auto* render = recipes[i].find("render_html")) route.set("render_html", *render);
                if (const auto* parameter = recipes[i].find("paginate_query_parameter")) {
                    route.set("paginate_query_parameter", *parameter);
                    for (const auto* key : {"paginate", "paginate_order"}) route.set(key, *recipes[i].find(key));
                }
                auto& extraction = *route.find("extraction");
                const auto& incoming_extraction = *recipes[i].find("extraction");
                if (apply_extraction) {
                    for (const auto& key : site.explicit_publisher_extraction_fields)
                        extraction.set(key, *incoming_extraction.find(key));
                    if (const auto* comments = recipes[i].find("publisher_comments")) route.set("publisher_comments", *comments);
                } else {
                    extraction.set("language", incoming_extraction.str("language"));
                }
            }
            remember(site, route);
            routes.push(std::move(route));
        }

        auto raw = base.canonical_value;
        raw.set("sites", std::move(routes));
        auto& pace = *raw.find("pace");
        const auto minimum = std::max(base.pace.min_delay, incoming.pace.min_delay);
        pace.set("min_delay_seconds", minimum);
        pace.set("max_delay_seconds", std::max(base.pace.max_delay, minimum));
        pace.set("hourly_cap", std::min(base.pace.hourly_cap, incoming.pace.hourly_cap));
        Spec revised;
        try { revised = spec_from_value(raw); }
        catch (const std::exception&) { throw BadRequest(400, "invalid_publisher_revision"); }
        require_recipe_capabilities(revised, capabilities);
        if (!expected_digest.empty() && revised.digest != expected_digest)
            throw BadRequest(409, "publisher_spec_digest_changed");
        const bool changed = revised.digest != base.digest || canonical_bytes(source_ids) != canonical_bytes(prior_ids);
        if (preview) {
            auto result = Value::object();
            result.set("watch_id", base.watch_id);
            result.set("record_source", base.record_source);
            result.set("expected_revision", desired);
            result.set("current_spec_sha256", collection.str("spec_sha256"));
            result.set("spec_sha256", revised.digest);
            result.set("changed", changed);
            return result;
        }
        if (!changed) return collection;

        previous.erase("revision");
        previous.set("recipe", recipe);
        previous.set("parent_revision", desired);
        previous.set("manifest_site_ids", std::move(source_ids));
        previous.set("spec", revised.canonical_value);
        previous.set("spec_sha256", revised.digest);
        const auto revision = sha256_hex(canonical_bytes(previous));
        previous.set("revision", revision);
        put("revision:" + config_id, revision, previous);
        previous.erase("spec");
        previous.erase("manifest_site_ids");
        put("configs", config_id, previous);

        collection.set("pending_revision", revision);
        apply_publisher_refresh(collection);
        put("collections", id, collection);
        return collection;
    };
    if (!preview) return replay("publisher-refresh:" + id, body, prepare);
    Value proposed;
    // The same identity merge sees a consistent view, then discards its scratch writes.
    state.transaction([&] { proposed = prepare(); }, /*commit=*/false);
    return proposed;
}

void Control::apply_publisher_refresh(Value& collection) {
    const auto pending = collection.str("pending_revision");
    if (pending.empty() || !collection.str("active_run").empty()) return;
    const auto scope = "revision:" + collection.str("configuration_id");
    const auto old = fetch(scope, collection.str("revision"));
    const auto revision = fetch(scope, pending);
    const auto spec = spec_from_value(*revision.find("spec"));
    const auto& prior_routes = old.find("spec")->find("sites")->as_array();
    const auto& next_routes = revision.find("spec")->find("sites")->as_array();
    const std::array<const char*, 4> discovery_fields{"hosts", "seeds", "follow", "stop"};
    for (size_t i = 0; i < spec.sites.size(); ++i) {
        const auto& site = spec.sites[i];
        const auto held = std::find_if(prior_routes.begin(), prior_routes.end(), [&](const auto& route) {
            return route.str("site_id") == site.site_id;
        });
        if (held != prior_routes.end() && *held == next_routes[i]) continue;
        std::vector<std::string> roots;
        for (const auto& seed : site.seeds)
            if (seed.kind == "sitemap") roots.push_back(publisher_url(seed.url));
        const PublisherScope policy(site);
        state.reconcile_publisher_scope(spec.watch_id, site.site_id, roots,
            [&](const auto& url) { return policy.discovery(url); },
            [&](const auto& url) { return policy.article(url); });
        const bool pagination_changed = held != prior_routes.end() &&
            (held->str("paginate_query_parameter") != site.paginate_query_parameter ||
             *held->find("paginate") != *next_routes[i].find("paginate") ||
             *held->find("paginate_order") != *next_routes[i].find("paginate_order"));
        if (pagination_changed) state.set_cursor(spec.watch_id, site.site_id, "");
        if (held != prior_routes.end() && publisher_extraction_changed(*held, next_routes[i]))
            state.refresh_publisher_extraction(spec.watch_id, site.site_id);
        else if (held == prior_routes.end() || pagination_changed ||
            held->str("document_config_sha256") != site.document_config_sha256 ||
            flag(*held, "render_html") != site.render_html ||
            std::any_of(discovery_fields.begin(), discovery_fields.end(), [&](const auto* field) {
            return *held->find(field) != *next_routes[i].find(field);
        })) state.refresh_discovery(spec.watch_id, site.site_id, true);
    }
    collection.set("revision", pending);
    collection.set("spec_sha256", spec.digest);
    collection.erase("pending_revision");
}

CaptureOptions capture_options(const Value& capture) {
    CaptureOptions options;
    options.response_only = flag(capture, "response_only");
    constexpr std::pair<const char*, const char*> validators[] = {
        {"if_none_match", "If-None-Match"}, {"if_modified_since", "If-Modified-Since"},
    };
    for (const auto& [field, header] : validators) {
        const auto* value = capture.find(field);
        if (!value) continue;
        if (!options.response_only || !value->is_string()) throw BadRequest(400, "invalid_capture");
        const auto& text = value->as_string();
        if (text.empty() || text.size() > 4096 || std::any_of(text.begin(), text.end(),
            [](unsigned char byte) { return byte < ' ' || byte >= 127; }))
            throw BadRequest(400, "invalid_capture");
        options.validators.emplace_back(header, text);
    }
    return options;
}

Value Control::submit_round(Value collection, const Value& body) {
    if (collection.has("trigger")) throw BadRequest(409, "automatic_mission_has_fixed_scope");
    fields(body, {"round_id", "leads", "capture", "resume_recipe", "recover_unobserved"});
    const auto round = field(body, "round_id");
    const auto id = collection.str("id");
    auto* leads = body.find("leads");
    const auto* resume = body.find("resume_recipe");
    if (resume && (!resume->is_bool() || !resume->as_bool() || leads || body.has("capture")))
        throw BadRequest(400, "invalid_recipe_round");
    if (!resume && (!leads || !leads->is_array() || !leads->size() || leads->size() > 100))
        throw BadRequest(400, "invalid_leads");
    const auto* capture = body.find("capture");
    const bool recover = flag(body, "recover_unobserved");
    if (capture) {
        if (!capture->is_object() || leads->size() != 1)
            throw BadRequest(400, "invalid_capture");
        fields(*capture, {"max_bytes", "max_seconds", "response_only", "if_none_match", "if_modified_since"});
        const auto* bytes = capture->find("max_bytes");
        const auto* seconds = capture->find("max_seconds");
        const auto* response_only = capture->find("response_only");
        if (!bytes || !bytes->is_int() || bytes->as_int() < 1 ||
            !seconds || !seconds->is_number() || seconds->as_number() <= 0 || seconds->as_number() > 86400 ||
            (response_only && !response_only->is_bool()))
            throw BadRequest(400, "invalid_capture");
        capture_options(*capture);
    }
    if (recover && (!capture || !flag(*capture, "response_only")))
        throw BadRequest(400, "capture_recovery_requires_original_response");
    Value command = body;
    command.set("idempotency_key", round);
    std::string observation;
    const auto observations = "unobserved_captures:" + id;
    if (recover) {
        // A retry may have different local limits. The accepted run retains its original ones.
        auto& capture_identity = *command.find("capture");
        capture_identity.erase("max_bytes");
        capture_identity.erase("max_seconds");
        auto key = capture_identity;
        key.set("lead", leads->as_array().front());
        observation = sha256_hex(canonical_bytes(key));
    }
    return replay("round:" + id, command, [&] {
        if (collection.str("mode") != "mission") throw BadRequest(409, "invalid_transition");
        if (recover) {
            if (auto held = state.control_get(observations, observation)) {
                auto prior = fetch("runs:" + id, *held);
                if (!flag(prior, "observed")) {
                    prior.erase("receipt");
                    return prior;
                }
            }
        }
        if (collection.str("state") != "awaiting_round")
            throw BadRequest(409, "invalid_transition");
        if (time_field(collection, "deadline") <= now_seconds())
            throw BadRequest(409, "mission_budget_exhausted");
        auto config = fetch("revision:" + collection.str("configuration_id"), collection.str("revision"));
        auto spec = spec_from_value(*config.find("spec"));
        const json::Array no_leads;
        for (const auto& lead : leads ? leads->as_array() : no_leads) {
            if (!lead.is_object()) throw BadRequest(400, "invalid_lead");
            fields(lead, {"site_id", "url"});
            const auto admission = mission_lead_scope(spec, field(lead, "site_id"), lead.str("url"), capture != nullptr);
            if (admission.refusal) {
                const std::string_view reason = admission.refusal;
                const int status = reason == "invalid_lead" ? 400 : reason == "capture_requires_public_site" ? 409 : 403;
                throw BadRequest(status, admission.refusal);
            }
        }
        collection.set("state", "queued");
        auto record = queue(collection, now_seconds(), leads ? *leads : Value{}, round, false, capture ? *capture : Value{});
        if (recover) {
            record.set("recover_unobserved", true);
            put("runs:" + id, record.str("id"), record);
            state.control_set(observations, observation, record.str("id"));
        }
        return record;
    });
}

Value Control::acknowledge_capture(const std::string& collection, const std::string& run_id, const Value& body) {
    fields(body, {});
    const auto scope = "runs:" + collection;
    state.transaction([&] {
        auto record = fetch(scope, run_id);
        const auto status = record.str("state");
        if (!flag(record, "recover_unobserved") ||
            (status != "completed" && status != "failed" && status != "cancelled"))
            throw BadRequest(409, "capture_observation_unavailable");
        if (!flag(record, "observed")) {
            record.set("observed", true);
            put(scope, run_id, record);
        }
    });
    auto result = Value::object();
    result.set("observed", true);
    return result;
}

Demand Control::demand(const Value& collection) {
    const auto id = collection.str("configuration_id");
    const bool request = collection.integer("max_items") > 0;
    const auto key = std::pair{id, collection.str("revision")};
    const auto profile = collection.str("profile", id);
    // Cache the footprint of immutable revisions only. The live policy is
    // checked on every admission, including recovery and approval changes.
    if (!request) {
        if (auto found = revision_demands.find(key); found != revision_demands.end()) {
            auto result = found->second;
            result.profile = profile;
            result.workload = collection.str("mode");
            return result;
        }
    }
    const auto config = request ? fetch("watch_request_specs", collection.str("id")) :
                                  fetch("revision:" + id, key.second);
    const auto& value = request ? config : *config.find("spec");
    Demand result{collection.str("mode"), value.str("record_source"), profile, {}};
    for (const auto& site : value.find("sites")->as_array()) {
        const auto* seeds = site.find("seeds");
        const bool open = seeds && std::any_of(seeds->as_array().begin(), seeds->as_array().end(),
                                               [](const auto& seed) { return flag(seed, "open_web"); });
        if (const auto* refs = site.find("references"); open || (refs && flag(*refs, "outside"))) {
            result.hosts.clear();
            break;
        }
        for (const auto& host : site.find("hosts")->as_array()) result.hosts.insert(host.as_string());
    }
    if (!request) {
        if (revision_demands.size() >= 64) revision_demands.clear();
        revision_demands.emplace(key, result);
    }
    return result;
}

std::string Control::publication_target(const Value& collection) {
    const bool request = collection.integer("max_items") > 0;
    const bool watch = collection.str("mode") == "standing";
    const auto config = request ? fetch("watch_request_specs", collection.str("id")) :
        fetch("revision:" + collection.str("configuration_id"), collection.str("revision"));
    const auto& spec = request ? config : *config.find("spec");
    const auto subject = watch || request ? spec.str("watch_id") : "mission-" + collection.str("id");
    const auto source = spec.str("record_source");
    for (const auto& m : settings.publication->grants)
        if (m.mode == (request ? "request" : watch ? "standing" : "mission") &&
            m.source == source && m.revision == collection.str("spec_sha256") &&
            (m.subject.empty() || m.subject == subject)) return m.destination;
    return {};
}

publication::Backlog Control::publication_backlog() {
    if (!settings.publication) return {};
    const auto& limits = settings.publication->limits;
    auto backlog = publication::Ledger(state).pending(limits);
    // Reserve room for each running producer's first batch. The transactional
    // outbox check remains authoritative for actual bytes and multi-batch runs.
    auto running = slots();
    if (backlog.full(limits) || !backlog.near_capacity(limits, static_cast<long long>(running.size()))) return backlog;
    for (auto* slot : running) {
        if (!*slot) continue;
        const auto target = publication_target(fetch("collections", (*slot)->collection));
        if (!target.empty()) backlog.add(target);
    }
    return backlog;
}

std::string Control::blocked(const Value& collection, const publication::Backlog* snapshot) {
    if (time_field(collection, "source_ready_at") > now_seconds()) return "source_availability";
    if (state.journal().held) return "checkpoint_pressure";
    if (settings.publication) {
        if (auto reason = settings.publication->pressure(collection.str("mode")); !reason.empty()) return reason;
        const auto& limits = settings.publication->limits;
        auto pressured = [&](const publication::Backlog& backlog) {
            if (!backlog.near_capacity(limits)) return false;
            const auto target = publication_target(collection);
            return !target.empty() && backlog.full(limits, target);
        };
        if (snapshot ? pressured(*snapshot) : pressured(publication_backlog())) return "publication_backpressure";
    }
    if (settings.delivery_status && collection.str("mode") == "standing") {
        const auto reason = settings.delivery_status().str("reason");
        if (!reason.empty()) return reason;
    }
    if (settings.resources) {
        const auto reason = settings.resources->check(demand(collection), snapshot != nullptr);
        if (!reason.empty()) return reason;
    }
    if (!settings.max_active_collections && !settings.max_active_per_source && !settings.max_active_per_profile) return {};
    const auto identity = [](const Value& value) { return value.str("profile", value.str("configuration_id")); };
    const auto profile = identity(collection);
    auto source = collection.str("record_source");
    if (settings.max_active_per_source && source.empty() && collection.has("configuration_id")) {
        const auto config = fetch("revision:" + collection.str("configuration_id"), collection.str("revision"));
        source = config.find("spec")->str("record_source");
    }
    int total = 0, same_source = 0, same_profile = 0;
    for (auto* slot : slots()) if (*slot) {
        ++total;
        if (source.empty() || (*slot)->source == source) ++same_source;
        if (settings.max_active_per_profile && !profile.empty() && profile == identity(fetch("collections", (*slot)->collection)))
            ++same_profile;
    }
    if (settings.max_active_collections && total >= settings.max_active_collections) return "collection_capacity";
    if (settings.max_active_per_source && same_source >= settings.max_active_per_source) return "source_capacity";
    if (settings.max_active_per_profile && same_profile >= settings.max_active_per_profile) return "profile_capacity";
    return {};
}

Value Control::operations(const Request& req, const std::vector<std::string>& path) {
    const bool get = req.method == "GET";
    if (!get && path.size() == 4 && path[3] == "limits") {
        if (!settings.resources) throw BadRequest(409, "resources_not_configured");
        fields(req.body, {"revision", "limits"});
        if (req.body.str("revision") != settings.resources->status().str("revision"))
            throw BadRequest(409, "limits_changed");
        const auto* limits = req.body.find("limits");
        if (!limits || !limits->is_object() || limits->size() != settings.resources->ceiling().size()) throw BadRequest(400, "missing_limits");
        try {
            settings.resources->update(*limits, [&](const std::string& encoded) {
                state.control_set("operations", "limits", encoded);
            });
        } catch (const SpecError&) { throw BadRequest(400, "invalid_resource_limits"); }
        return settings.resources->status();
    }
    if (!get && path.size() == 4 && (path[3] == "drain" || path[3] == "resume")) {
        fields(req.body, {});
        const bool stop = path[3] == "drain";
        if (stop) state.control_set("operations", "draining", "1");
        else state.control_erase("operations", "draining");
        if (settings.runs) settings.runs->drain(stop);
        draining = stop;
        return ai::fields({{"draining", stop}});
    }
    if (get && path.size() == 3) {
        auto active = Value::array();
        for (auto* slot : slots()) if (*slot)
            active.push(ai::fields({{"collection", (*slot)->collection}, {"run", (*slot)->id}, {"source", (*slot)->source}}));
        auto report = ai::fields({{"schema", "ghimera.operations/1"}, {"draining", draining}, {"active", active},
            {"worker", capabilities.str("worker_state", "unconfigured")}, {"resources", ops::resources()},
            {"metrics", metrics()}, {"missions", health()}, {"catalog", catalog_request(req, "")},
            {"limits", ai::fields({{"max_queued", settings.max_queued}, {"max_active_collections", settings.max_active_collections},
                {"max_active_per_profile", settings.max_active_per_profile}, {"max_active_per_source", settings.max_active_per_source}})}});
        if (settings.reserved_watch_queue)
            report.find("limits")->set("reserved_watch_queue", settings.reserved_watch_queue);
        const auto groups = state.commit_stats();
        report.set("group_commits", ai::fields({{"waiting", groups.waiting}, {"writes", groups.writes}, {"commits", groups.commits},
            {"max_group", groups.max_group}, {"longest_us", groups.longest_us}}));
        const auto log = state.journal();
        report.set("journal", ai::fields({{"bytes", log.bytes}, {"pressure_bytes", log.pressure_bytes}, {"held", log.held}}));
        if (settings.resources) report.set("scheduler", settings.resources->status());
        if (settings.delivery_status) report.set("delivery_queue", settings.delivery_status());
        if (settings.publication) report.set("publication", publication::inspection(*settings.publication, state));
        if (settings.runs) report.set("research", settings.runs->health());
        report.set("alerts", ops::alerts(report));
        return report;
    }
    if (get && path.size() == 4) {
        const auto collection = read_collection(path[3]);
        auto result = ops::inspect(state, collection);
        if (result.str("phase") == "queued") {
            auto why = blocked(collection);
            if (why == "source_availability") result.set("source_ready_at", time_field(collection, "source_ready_at"));
            if (why.empty() && awaiting_worker(collection)) why = "worker_recovering";
            result.set("waiting_for", why.empty() ? "scheduler" : why);
        }
        return result;
    }
    if (!get && path.size() == 5 && path[3] == "publication") {
        if (!settings.publication) throw BadRequest(409, "publication_disabled");
        try {
            return publication::manage(*settings.publication, state, path[4], req.body);
        } catch (const publication::Refusal& e) {
            throw BadRequest(409, publication::identifier(e.what()) ? e.what() : "archive_refused");
        } catch (const std::exception&) {
            throw BadRequest(409, "archive_unavailable");
        }
    }
    if (!get && path.size() == 5 && path[3] == "research" && path[4] == "retire") {
        fields(req.body, {"run_id", "apply"});
        const auto id = field(req.body, "run_id");
        if (!settings.runs || state.control_get("delegation-pending", id))
            throw BadRequest(409, "research_unavailable_or_pending");
        try { return settings.runs->retire(id, flag(req.body, "apply")); }
        catch (const std::invalid_argument&) { throw BadRequest(409, "research_not_settled"); }
        catch (const std::exception&) { throw BadRequest(503, "research_archive_unavailable"); }
    }
    if (!get && path.size() == 5 && path[4] == "compact") {
        fields(req.body, {"keep", "apply", "after"});
        const auto* count = req.body.find("keep");
        if (!count || !count->is_int() || count->as_int() < 1) throw BadRequest(400, "keep_at_least_one_run");
        const auto collection = fetch("collections", path[3]);
        if (collection.str("mode") != "standing") throw BadRequest(409, "standing_history_only");
        Value result;
        state.transaction([&] {
            result = ops::compact(state, collection, req.body.str("after"), count->as_int(), flag(req.body, "apply"));
        });
        return result;
    }
    throw BadRequest(404, "unknown_route");
}

std::pair<int, Value> Control::dispatch(const Request& req) {
    auto p = split(req.path, '/');
    bool get = req.method == "GET";
    if (get && req.path == "/health") return {200, health()};
    if (get && req.path == "/manifest") return {200, manifest()};
    if (p.size() < 3 || !p[0].empty() || p[1] != "v1") throw BadRequest(404, "unknown_route");
    for (size_t i = 2; i < p.size(); ++i)
        if (!segment(p[i])) throw BadRequest(404, "unknown_route");
    if (p[2] == "operations") return {200, operations(req, p)};
    if (p[2] == "catalog" && p.size() <= 4) {
        if (get && p.size() == 4 && p[3] == "history") return {200, list("catalog-history", req.after)};
        return {200, catalog_request(req, p.size() == 4 ? p[3] : "")};
    }
    if (p[2] == "profiles" || p[2] == "delegations" || p[2] == "sites" || p[2] == "triggers" || p[2] == "events" || p[2] == "profile-runs")
        return profile_request(req, p);
    if (p[2] == "capabilities" && p.size() == 3 && get) return {200, capabilities};
    if (p[2] == "metrics" && p.size() == 3 && get) return {200, metrics()};
    if (p[2] == "watch-requests") {
        if (p.size() == 3 && !get) return {202, start_watch_request(req.body)};
        if (p.size() == 4 && get) return {200, fetch("collections", watch_request_collection(p[3]))};
    }
    if (p[2] == "configurations") {
        if (p.size() == 3) return get ? std::pair{200, list("configs", req.after)} : std::pair{201, configuration(req.body)};
        const bool preflight = p.size() == 7 && p[6] == "preflight";
        if ((p.size() == 6 || preflight) && p[4] == "revisions" && get) {
            auto value = fetch("revision:" + p[3], p[5]);
            if (preflight)
                require_recipe_admission(spec_from_value(*value.find("spec")), value.str("mode") == "mission");
            value.erase("spec");
            value.erase("manifest_site_ids");
            return {200, value};
        }
        if (p.size() == 7 && p[4] == "revisions" && p[6] == "resolve-mission-site" && !get)
            return {200, resolve_mission_site(fetch("revision:" + p[3], p[5]), req.body)};
    }
    if (p[2] == "collections") {
        if (p.size() == 3) return get ? std::pair{200, list("collections", req.after)} : std::pair{202, start(req.body)};
        auto collection = get ? read_collection(p[3]) : fetch("collections", p[3]);
        if (p.size() == 4 && get) return {200, collection};
        if (p.size() == 5 && p[4] == "runs" && get) return {200, list("runs:" + p[3], req.after)};
        if (p.size() == 6 && p[4] == "runs" && get) return {200, fetch("runs:" + p[3], p[5])};
        if (p.size() == 7 && p[4] == "runs" && p[6] == "coverage" && get) {
            auto run = fetch("runs:" + p[3], p[5]);
            if (!run.has("receipt")) {
                const auto* kind = collection.str("mode") == "mission" ?
                    "mission-acquisition-checkpoint" : "standing-acquisition-checkpoint";
                if (const auto saved = state.control_get(kind, p[3])) {
                    const auto checkpoint = json::parse(*saved);
                    if (checkpoint.str("run_id") == p[5] && checkpoint.has("receipt")) {
                        run.set("receipt", *checkpoint.find("receipt"));
                        run.set("checkpoint", true);
                    }
                }
            }
            return {200, collection_coverage(run)};
        }
        if (p.size() == 7 && p[4] == "runs" && p[6] == "observed" && !get)
            return {200, acknowledge_capture(p[3], p[5], req.body)};
        if (p.size() == 5 && p[4] == "capture-revalidation" && !get) {
            if (collection.str("mode") != "mission") throw BadRequest(409, "invalid_transition");
            fields(req.body, {"site_id", "url"});
            const auto site = field(req.body, "site_id"), url = req.body.str("url");
            if (url.empty()) throw BadRequest(400, "invalid_lead");
            auto result = Value::object();
            result.set("revalidated", state.capture_revalidated(p[3], site, url));
            return {200, result};
        }
        if (p.size() == 5 && p[4] == "rounds" && !get) return {202, submit_round(std::move(collection), req.body)};
        if (p.size() == 5 && p[4] == "actions" && !get) return {202, action(std::move(collection), req.body)};
        if (p.size() == 5 && p[4] == "publisher-refresh" && !get) return {202, publisher_refresh(std::move(collection), req.body)};
        if (p.size() == 5 && p[4] == "publisher-refresh-preview" && !get)
            return {200, publisher_refresh(std::move(collection), req.body, true)};
        if (p.size() == 5 && p[4] == "proposals" && !get) return {200, promote_site(collection, req.body, true)};
        if (p.size() == 5 && p[4] == "promotions" && !get) return {202, promote_site(collection, req.body)};
    }
    throw BadRequest(404, "unknown_route");
}

void Control::prepare(Value collection, Value record, std::optional<Work>& slot, std::vector<Launch>& launches) {
    if (!blocked(collection).empty()) return;  // another slot may have started in this tick
    const auto id = collection.str("id");
    Permit permit;
    if (settings.resources) {
        permit = settings.resources->acquire(demand(collection));
        if (!permit) return;
    }
    const auto run_id = record.str("id");
    const auto watch_request_max_items = static_cast<int>(collection.integer("max_items"));
    auto spec = watch_request_max_items > 0 ? spec_from_value(fetch("watch_request_specs", id)) :
        spec_from_value(*fetch("revision:" + collection.str("configuration_id"), collection.str("revision")).find("spec"));
    const bool mission = collection.str("mode") == "mission";
    if (!mission && record.has("scheduled_at"))  // a site with its own schedule waits for it
        keep_due_sites(spec, time_field(record, "scheduled_at"), time_field(record, "queued_at"));
    const auto* leads = record.find("leads");
    const auto* capture = record.find("capture");
    // A queued round may have been saved by a build with older admission rules.
    const char* lead_refusal = nullptr;
    if (leads) {
        for (const auto& lead : leads->as_array()) {
            lead_refusal = mission_lead_scope(spec, lead.str("site_id"), lead.str("url"), capture != nullptr).refusal;
            if (lead_refusal) break;
        }
    }
    double capture_deadline = 0;
    CaptureOptions capture_request;
    if (capture) {
        capture_request = capture_options(*capture);
        const auto seconds = capture->find("max_seconds")->as_number();
        capture_deadline = time_field(record, "queued_at") + seconds;
        spec.max_body_bytes = std::min<long long>(spec.max_body_bytes, capture->integer("max_bytes"));
        spec.timeout_seconds = std::min(spec.timeout_seconds, seconds);
        spec.max_redirects = 0;
        spec.pace.max_retries = 0;
        for (auto& site : spec.sites) if (site.pace) site.pace->max_retries = 0;
        spec.publisher_limits.reset();
        for (auto& site : spec.sites) {
            site.page_identity = PageIdentity::site_key;
            site.grounding.reset();
            site.media.capture = false;
            site.render_html = false;
            site.document_config_sha256.clear();
        }
    }
    if (mission && !watch_request_max_items) {
        spec.watch_id = "mission-" + id;
        for (auto& site : spec.sites) {
            site.revisit_after_seconds.clear();
            site.adaptive_revisit = {};
        }
        if (leads) {
            for (auto& site : spec.sites) {
                if (site.seeds.front().ranked_chart) {
                    if (std::none_of(leads->as_array().begin(), leads->as_array().end(), [&](const auto& lead) {
                            return lead.str("site_id") == site.site_id && lead.str("url") == site.seeds.front().url;
                        })) site.seeds.clear();
                    continue;
                }
                site.seeds.clear();
                site.owner_post.reset();
                site.first_alert.reset();
                for (const auto& lead : leads->as_array()) {
                    if (site.site_id != lead.str("site_id")) continue;
                    Seed seed;
                    seed.kind = "item";
                    seed.url = lead.str("url");
                    site.seeds.push_back(std::move(seed));
                }
            }
            std::erase_if(spec.sites, [](const Site& site) { return site.seeds.empty(); });
        }
    }
    record.set("state", "running");
    if (mission && settings.recovery) record.set("policy_sha256", policy);
    if (!record.has("started_at")) record.set("started_at", now_seconds());
    const bool delivery_only = flag(record, "delivery_only");
    const bool set_deadline = watch_request_max_items > 0 && !collection.has("deadline");
    const bool starting = mission && !delivery_only && collection.str("state") == "queued";
    if (set_deadline)
        collection.set("deadline", time_field(record, "started_at") + time_field(collection, "deadline_seconds"));
    if (starting) collection.set("state", "running");
    auto watch_id = spec.watch_id;
    auto source = spec.record_source;
    const bool standing = collection.str("mode") == "standing";
    const bool allows_parallel_http = private_acquisition(collection, record) ||
        (!delivery_only && standing && native_stream_watch(spec));
    const bool ordinary_http = standing && !delivery_only && standing_http_batch(spec);
    const bool per_watch_queue = ordinary_http && spec.output().queue == StandingQueue::per_watch &&
        flag(capabilities, "parallel_outlet_standing");
    std::optional<StandingScope> disjoint;
    if (ordinary_http && spec.output().queue == StandingQueue::disjoint_seeds && flag(capabilities, compat::boards::parallel))
        disjoint = standing_scope(spec);
    auto cancel = std::make_shared<std::atomic<bool>>(false);
    auto stopped_for_restart = checkpoint_standing_on_stop && standing && !delivery_only ?
        std::make_shared<std::atomic<bool>>(false) : nullptr;
    // Capture the binding on the controller thread. Reload may replace rules during acquisition.
    auto source_rules = delivery_only ? Value{} : profiles::arm(rules, collection, run_id);
    if (source_rules.is_object()) {
        const auto* pins = record.find("trigger_pins");
        auto kept = Value::object();
        for (const auto& [target, rule] : source_rules.find("rules")->members())
            if (pins && pins->str(target) == ai::content_digest_of(rule)) kept.set(target, rule);
        source_rules.set("rules", kept);
    }
    if (!delivery_only && collection.has("delegation")) {
        auto p = fetch("delegation-requests", collection.str("delegation"));
        spec.max_body_bytes = std::min<long long>(spec.max_body_bytes, p.integer("max_bytes") / p.integer("max_requests"));
        source_rules = ai::fields({{"delegation", p}});
    }
    auto deadline = time_field(collection, "deadline");
    if (capture_deadline > 0) deadline = std::min(deadline, capture_deadline);
    const auto budget = collection.integer("max_requests");
    std::packaged_task<Value()> task([this, spec = std::move(spec), id, run_id, source_rules = std::move(source_rules),
                                      deadline, budget, mission, cancel, delivery_only, stopped_for_restart,
                                      watch_request_max_items, lead_refusal, capture_request = std::move(capture_request)] {
        if (!allowed(spec)) return error("source_not_allowed");
        if (watch_request_max_items > 0 && !watch_request_allowed(spec))
            return error("watch_request_source_not_allowed");
        if (lead_refusal) return error(lead_refusal);
        auto exhausted = std::make_shared<std::atomic<bool>>(false);
        auto interrupt_fetch = [this, cancel, deadline, stopped_for_restart] {
            if (stopped_for_restart && stop_standing.load()) {
                stopped_for_restart->store(true);
                return true;
            }
            return cancel->load() || (deadline > 0 && now_seconds() >= deadline);
        };
        // Request exhaustion prevents new requests. Transfers already admitted may finish.
        auto stopped = [interrupt_fetch, exhausted, delivery_only] {
            return delivery_only || exhausted->load() || interrupt_fetch();
        };
        std::function<double()> request_time;
        const auto* delegated = source_rules.find("delegation");
        if (watch_request_max_items > 0 || (delegated && delegated->str("route") == "api")) {
            request_time = [deadline, stopped] { return stopped() ? 0.0 : deadline - now_seconds(); };
        } else if (mission) {
            request_time = [this, deadline, budget, id, stopped, exhausted] {
                if (stopped()) return 0.0;
                double remaining = 0;
                state.transaction([&] {
                    double time_left = deadline - now_seconds();
                    auto held = state.control_get("mission_requests", id);
                    long long n = held ? std::stoll(*held) : 0;
                    if (time_left <= 0 || n >= budget) {
                        exhausted->store(true);
                        return;
                    }
                    state.control_set("mission_requests", id, std::to_string(n + 1));
                    remaining = time_left;
                });
                return remaining;
            };
        }
        const auto private_id = mission && !watch_request_max_items ? id : "";
        ops::MissionBytes::Writer writing(mission_bytes, private_id);
        auto receipt = acquire(spec, id + "-" + run_id, private_id,
                               stopped, interrupt_fetch, request_time, watch_request_max_items, capture_request,
                               source_rules);
        if (watch_request_max_items > 0 && !delivery_only && !cancel->load() && now_seconds() >= deadline)
            receipt.set("acquisition_deadline_reached", true);
        return receipt;
    });
    // Reserve the slot and permit now so later decisions see the exact remaining capacity.
    slot.emplace(Work{run_id, id, std::move(watch_id), std::move(source), allows_parallel_http, standing,
                      ordinary_http, per_watch_queue, std::move(disjoint), cancel, stopped_for_restart,
                      task.get_future(), std::move(permit), {}});
    launches.push_back({*slot, std::move(record), starting || set_deadline ? std::move(collection) : Value{}, std::move(task)});
    if (launches.size() == 8) dispatch(launches);
}

void Control::dispatch(std::vector<Launch>& launches) {
    if (launches.empty()) return;
    // Only validated starts in the same scheduling pass share this durable intent.
    // No worker can make a request before its run identity and policy are committed.
    state.grouped_write([&] {
        for (const auto& [slot, record, changed, task] : launches) {
            put("runs:" + slot.collection, slot.id, record);
            if (!changed.is_null()) put("collections", slot.collection, changed);
        }
    });
    for (auto& launch : launches) {
        launch.slot.worker = std::jthread([task = std::move(launch.task), fd = completed.fd]() mutable {
            task();
            while (::eventfd_write(fd, 1) < 0 && errno == EINTR) {}
        });
    }
    launches.clear();
}

void Control::finish(std::optional<Work>& slot) {
    if (!slot || slot->result.wait_for(0s) != std::future_status::ready) return;
    auto id = slot->collection;
    auto run_id = slot->id;
    Value receipt;
    try { receipt = slot->result.get(); }
    catch (const std::exception&) { receipt = error("acquisition_failed"); }
    const bool resume = slot->stopped_for_restart && slot->stopped_for_restart->load();
    const bool standing = slot->standing, deferred = slot->put_off;
    slot.reset();
    constexpr auto checkpoint_kind = "standing-acquisition-checkpoint";
    const auto saved = standing ? state.control_get(checkpoint_kind, id) : std::nullopt;
    if (saved) {
        const auto checkpoint = json::parse(*saved);
        if (checkpoint.str("run_id") == run_id)
            ops::merge_standing_report(receipt, *checkpoint.find("receipt"));
    }
    if (resume) {
        if (state.control_get(ops::acquisition_kind, id + "-" + run_id)) return;
        // Delivery batches settle independently. Save only acquisition evidence for this segment.
        if (receipt.str("schema") == "ghimera.watch-run/1") {
            receipt.erase("feed");
            auto checkpoint = Value::object();
            checkpoint.set("run_id", run_id);
            checkpoint.set("receipt", std::move(receipt));
            put(checkpoint_kind, id, checkpoint);
        }
        return;
    }
    auto collection = fetch("collections", id);
    auto record = fetch("runs:" + id, run_id);
    if (receipt.str("what") == "acquisition_checkpoint_invalid" && collection.str("state") != "cancelling") {
        if (!standing) put_off(collection, collection.str("state"));
        collection.set("state", standing ? "paused" : "held");
        collection.set("recovery_hold", "acquisition_checkpoint_invalid");
        put("collections", id, collection);
        return;
    }
    // A concurrent producer may have filled the spool after dispatch. This
    // refusal precedes acquisition, so keep the original run, clocks and pins.
    if (receipt.str("event") == "error" && (receipt.str("what") == "publication_backpressure" ||
         (settings.publication && starts_with(receipt.str("what"), "storage_"))) &&
        (collection.str("state") == "active" || collection.str("state") == "running") && !deferred) {
        record.set("state", "queued");
        if (!standing) collection.set("state", "queued");
        state.transaction([&] {
            put("runs:" + id, run_id, record);
            put("collections", id, collection);
        });
        return;
    }
    constexpr auto mission_checkpoint = "mission-acquisition-checkpoint";
    if (const auto earlier = standing ? std::nullopt : state.control_get(mission_checkpoint, id)) {
        const auto checkpoint = json::parse(*earlier);
        if (checkpoint.str("run_id") == run_id) {
            const auto feed = ops::add_feed(*checkpoint.find("receipt"), receipt);
            ops::merge_standing_report(receipt, *checkpoint.find("receipt"));
            if (!feed.is_null()) receipt.set("feed", feed);
        }
    }
    if (deferred && collection.str("state") != "cancelling") {
        if (receipt.str("schema") == "ghimera.watch-run/1" &&
            !state.control_get(ops::acquisition_kind, id + "-" + run_id)) {
            auto checkpoint = Value::object();
            checkpoint.set("run_id", run_id);
            checkpoint.set("receipt", std::move(receipt));
            put(mission_checkpoint, id, checkpoint);
        }
        if (collection.str("state") != "pausing") return;  // the program stops: its next start finds a run that was cut off
        collection.set("state", "paused");
        collection.set("put_off_at", now_seconds());
        record.set("state", "queued");
        state.transaction([&] {
            put("runs:" + id, run_id, record);
            put("collections", id, collection);
        });
        return;
    }
    const bool cancelled = collection.str("state") == "cancelling";
    const bool expired = flag(receipt, "acquisition_deadline_reached");
    const bool failed = expired || receipt.has("error") || receipt.str("event") == "error";
    const char* result = cancelled ? "cancelled" : failed ? "failed" : "completed";
    record.set("state", result);
    record.set("finished_at", now_seconds());
    collection.erase("active_run");
    if (collection.str("mode") == "mission" && !flag(record, "delivery_only")) {
        const auto budget = state.control_get("mission_requests", id);
        const auto* awaiting = collection.find("await_rounds");
        if (!cancelled && !failed && collection.str("state") != "completing" && awaiting && awaiting->as_bool() &&
            time_field(collection, "deadline") > now_seconds() &&
            (!budget || std::stoll(*budget) < collection.integer("max_requests"))) {
            collection.set("state", "awaiting_round");
        } else {
            collection.set("state", result);
            if (expired) collection.set("completion_reason", "deadline");
        }
    }
    state.write_with_pending([&] {
        ops::attach_delivery_receipts(state, id + "-" + run_id, receipt);
        if (saved) state.control_erase(checkpoint_kind, id);
        if (!standing) state.control_erase(mission_checkpoint, id);
        record.set("receipt", std::move(receipt));
        // Older controllers understand packed receipts on ordinary missions.
        // Delegation retirement and conditional captures need the original JSON fields.
        if (!standing && !collection.has("delegation")) ops::pack_receipt(record);
        apply_profile(collection);
        apply_publisher_refresh(collection);
        put("runs:" + id, run_id, record);
        put("collections", id, collection);
    });
}

bool Control::awaiting_worker(const Value& collection) {
    if (capabilities.str("worker_state") != "recovering" || collection.integer("max_items") > 0) return false;
    const auto revision = collection.str("revision");
    if (const auto held = worker_requirements.find(revision); held != worker_requirements.end())
        return held->second;
    const auto config = fetch("revision:" + collection.str("configuration_id"), revision);
    const auto spec = spec_from_value(*config.find("spec"));
    const bool asks_worker = !flag(capabilities, "search_seeds");
    const bool renders = !flag(capabilities, "render_html"), attends = !flag(capabilities, "attended_browser");
    const bool needs_worker = std::any_of(spec.sites.begin(), spec.sites.end(), [&](const Site& site) {
        return (site.grounding && asks_worker) || (site.references && site.references->cited_by && asks_worker) || (site.render_html && renders) || (site.attended_browser && attends) || !site.document_config_sha256.empty() ||
               (site.first_alert && site.first_alert->maritime) ||
               std::any_of(site.seeds.begin(), site.seeds.end(), [&](const Seed& seed) { return seed.mtproto.has_value() || (seed.kind == "search" && asks_worker); });
    });
    if (worker_requirements.size() >= 256) worker_requirements.clear();
    worker_requirements.emplace(revision, needs_worker);
    return needs_worker;
}

void Control::tick(bool stopping) {
    next_source_ready.reset();
    if (stopping && checkpoint_standing_on_stop) stop_standing.store(true);
    for (auto* slot : slots()) finish(*slot);
    if (stopping) return;
    if (state.journal().held) return;
    if (pending_delegations && !draining) {
        delegation::advance(state, catalog, bindings(), settings.runs.get(), static_cast<long long>(now_seconds()));
        refresh_returns();
    }
    if (pending_events && !draining && queue_refusal().empty()) process_events();
    const auto now = now_seconds();
    const bool overlap_sources = flag(capabilities, "parallel_standing_sources");
    const bool parallel_sources = work && work->standing && overlap_sources;
    const bool third_slot = capabilities.integer("standing_slots") == 3;
    const Work* secondary = standing_work ? &*standing_work :
        extra_standing_work ? &*extra_standing_work : nullptr;
    auto* free_standing = !standing_work ? &standing_work : nullptr;
    if (!free_standing && parallel_sources && !extra_standing_work && third_slot)
        free_standing = &extra_standing_work;
    const bool can_move_primary = third_slot && free_standing && parallel_sources && work->ordinary_http;
    auto pending = PendingCollections::none;
    if (!work) pending = secondary && !overlap_sources ? PendingCollections::missions : PendingCollections::all;
    else if (free_standing && (parallel_sources ||
                               (work->allows_parallel_http && flag(capabilities, "parallel_standing"))))
        pending = PendingCollections::standing;
    const bool private_available = work && work->standing && !private_work &&
                                   flag(capabilities, "parallel_private_mission");
    const auto rank = [&](const Value& r, const std::string& id) {
        const double bonus = settings.resources ? settings.resources->priority(true) : 0;
        return time_field(r, "queued_at") - (bonus && fetch("collections", id).str("mode") == "standing" ? bonus : 0);
    };
    const auto select = [&](std::optional<Value>& first, Value& record, const std::string& id) {
        if (first && rank(record, id) >= rank(*first, first->str("collection_id"))) return false;
        record.set("collection_id", id);
        first = std::move(record);
        return true;
    };
    const auto missions = std::count_if(extra_missions.begin(), extra_missions.end(), [](const auto& slot) { return slot.has_value(); }) +
        (work && !work->standing) + private_work.has_value();
    const bool more_missions = settings.max_active_jobs > 1 && missions < settings.max_active_jobs;
    std::vector<Value> side_by_side;
    std::optional<Value> first, private_first;
    bool move_primary = false;
    std::optional<publication::Backlog> waiting_pressure;
    std::string after;
    for (;;) {
        auto ids = state.control_due(now, after, private_available || more_missions ? PendingCollections::all : pending);
        if (ids.empty()) break;
        for (const auto& id : ids) {
            after = id;
            if (working_on(id)) continue;
            auto collection = fetch("collections", id);
            auto status = collection.str("state");
            if (collection.str("mode") == "mission" && (status == "paused" || status == "held")) continue;
            if (status == "paused" && collection.str("recovery_hold") == "acquisition_checkpoint_invalid") continue;
            if (status == "pausing") {  // the program ended before the run did
                collection.set("state", "paused");
                collection.set("put_off_at", now);
                put("collections", id, collection);
                continue;
            }
            const auto active = collection.str("active_run");
            auto record = active.empty() ? Value{} : fetch("runs:" + id, active);
            if (status == "cancelling" && !active.empty()) {
                record.set("state", "cancelled");
                record.set("finished_at", now);
                collection.erase("active_run");
                collection.set("state", "cancelled");
                state.transaction([&] {
                    state.control_erase(ops::acquisition_kind, id + "-" + active);
                    put("runs:" + id, active, record);
                    put("collections", id, collection);
                });
                continue;
            }
            if (collection.has("delegation") && !flag(record, "delivery_only") && !active.empty()) {
                delegation::Request request{fetch("delegation-requests", collection.str("delegation"))};
                if (request.id() != collection.str("request_sha256") || !request.approved(bindings(), static_cast<long long>(now))) {
                    collection.set("state", "cancelling");
                    collection.set("completion_reason", "authorization_refused");
                    put("collections", id, collection);
                    continue;
                }
                if (state.control_get("provider-inflight", "mission-" + id)) {
                    collection.set("state", "held");
                    collection.set("recovery_hold", "provider_outcome_unknown");
                    collection.set("before_hold", status);
                    put("collections", id, collection);
                    continue;
                }
            }
            const auto scheduled = time_field(collection, "next_run_at");
            // Retrying delivery never acquires the sources due on this timer.
            if (!draining && status == "active" && scheduled <= now && !flag(record, "delivery_only") && queue_refusal(true).empty() &&
                !awaiting_worker(collection)) {
                auto config = fetch("revision:" + collection.str("configuration_id"), collection.str("revision"));
                auto spec = spec_from_value(*config.find("spec"));
                collection.set("next_run_at", next_run_after(spec, now));
                state.transaction([&] {
                    record = queue(collection, now, {}, "", false, {}, scheduled);
                    put("collections", id, collection);
                });
            }
            if (status == "awaiting_round" && time_field(collection, "deadline") <= now) {
                collection.set("state", "completed");
                collection.set("completion_reason", "deadline");
                put("collections", id, collection);
            }
            if (record.is_null()) continue;
            // Wait for a known publisher lag in the queue. Do not consume a worker,
            // pace slot or request, or shift the admission clock and deadline.
            const auto ready = time_field(collection, "source_ready_at");
            if (ready > now) {
                if (!next_source_ready || ready < *next_source_ready) next_source_ready = ready;
                continue;
            }
            // Use one snapshot for ranking. prepare() samples again before reserving each slot.
            if (!waiting_pressure) waiting_pressure = publication_backlog();
            if (!blocked(collection, &*waiting_pressure).empty()) continue;
            const auto deadline = time_field(collection, "deadline");
            // Only settle work that never started. An interrupted running capture may have saved a receipt.
            if (const auto* capture = record.find("capture"); capture && record.str("state") == "queued" &&
                time_field(record, "queued_at") + time_field(*capture, "max_seconds") <= now) {
                record.set("state", "failed");
                record.set("finished_at", now);
                record.set("receipt", error("capture_deadline_exceeded"));
                collection.erase("active_run");
                collection.set("state", deadline <= now ? "completed" : "awaiting_round");
                if (deadline <= now) collection.set("completion_reason", "deadline");
                state.transaction([&] {
                    put("runs:" + id, record.str("id"), record);
                    put("collections", id, collection);
                });
                continue;
            }
            if (pending == PendingCollections::none && !private_available && !more_missions) continue;
            if (!flag(record, "delivery_only") && !record.has("capture") &&
                (deadline <= 0 || deadline > now) && awaiting_worker(collection)) continue;
            if (settings.max_active_jobs > 1 && !more_missions && private_acquisition(collection, record)) continue;
            if (more_missions && private_acquisition(collection, record)) {
                side_by_side.push_back(record);
                side_by_side.back().set("collection_id", id);
            }
            if (private_available && private_acquisition(collection, record)) {
                select(private_first, record, id);
                continue;
            }
            const bool standing = collection.str("mode") == "standing";
            if (pending == PendingCollections::none || (private_work && !standing)) continue;
            const Work* concurrent = pending == PendingCollections::standing ? &*work :
                pending == PendingCollections::all ? secondary : nullptr;
            if (pending == PendingCollections::standing && !standing) continue;
            bool needs_primary = false;
            if (concurrent && standing) {
                if (status != "active" || flag(record, "delivery_only")) continue;
                const auto config = fetch("revision:" + collection.str("configuration_id"), collection.str("revision"));
                const auto spec = spec_from_value(*config.find("spec"));
                const bool ordinary_http = standing_http_batch(spec);
                if (concurrent->standing && overlap_sources) {
                    needs_primary = pending == PendingCollections::standing && !ordinary_http;
                    if (needs_primary && !can_move_primary) continue;
                } else if (!record.has("scheduled_at") || !single_site_http(spec) ||
                           spec.watch_id == concurrent->watch_id) continue;
                if (overlap_sources) {
                    int same_source = 0;
                    bool can_share = ordinary_http;
                    std::optional<StandingScope> disjoint;
                    if (ordinary_http && spec.output().queue == StandingQueue::disjoint_seeds && flag(capabilities, compat::boards::parallel))
                        disjoint = standing_scope(spec);
                    for (const auto* slot : {&work, &standing_work, &extra_standing_work}) {
                        if (!*slot || !(*slot)->standing || (*slot)->source != spec.record_source) continue;
                        ++same_source;
                        can_share = can_share && shares_standing_queue(**slot, spec, disjoint);
                    }
                    if (same_source > 1 || (same_source == 1 && !can_share)) continue;
                }
            }
            if (pending == PendingCollections::missions ||
                (pending == PendingCollections::all && secondary && !standing)) {
                if (!private_acquisition(collection, record) || "mission-" + id == secondary->watch_id) continue;
            }
            if (select(first, record, id)) move_primary = needs_primary;
        }
        if (ids.size() < 100) break;
    }
    std::vector<Launch> launches;
    if (private_first) prepare(fetch("collections", private_first->str("collection_id")), *private_first, private_work, launches);
    if (first) {
        // The acquisition and its receipt keep their identity when the scheduler moves its handle.
        if (move_primary) work.swap(*free_standing);
        auto& slot = pending == PendingCollections::standing && !move_primary ? *free_standing : work;
        prepare(fetch("collections", first->str("collection_id")), *first, slot, launches);
    }
    std::stable_sort(side_by_side.begin(), side_by_side.end(), [](const auto& a, const auto& b) { return time_field(a, "queued_at") < time_field(b, "queued_at"); });
    auto room = settings.max_active_jobs - missions - (first && work && !work->standing && work->collection == first->str("collection_id")) - private_first.has_value();
    for (auto& record : side_by_side) {
        const auto id = record.str("collection_id");
        const auto free = std::find_if(extra_missions.begin(), extra_missions.end(), [](const auto& slot) { return !slot.has_value(); });
        if (room <= 0 || free == extra_missions.end()) break;
        if (working_on(id)) continue;
        prepare(fetch("collections", id), record, *free, launches);
        --room;
    }
    dispatch(launches);
}

// Requests from the HTTP listener's threads, answered one at a time beside the scheduler.
class Mailbox {
public:
    Mailbox() : wake(::eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK)) {
        if (wake.fd < 0) throw std::runtime_error("cannot make the listener's queue");
    }
    std::pair<int, Value> ask(const ApiRequest& request, double seconds) {
        auto letter = std::make_shared<Letter>();
        letter->request = request;
        std::unique_lock lock(mu);
        if (closed) return {503, error("stopping")};
        letters.push_back(letter);
        const uint64_t one = 1;
        [[maybe_unused]] const auto told = ::write(wake.fd, &one, sizeof one);
        if (!answered.wait_for(lock, std::chrono::duration<double>(seconds), [&] { return letter->reply || closed; }) || !letter->reply) {
            std::erase(letters, letter);
            return {503, error(closed ? "stopping" : "request_timeout")};
        }
        return *letter->reply;
    }
    void serve(const std::function<std::pair<int, Value>(const ApiRequest&)>& answer) {
        uint64_t count;
        [[maybe_unused]] const auto drained = ::read(wake.fd, &count, sizeof count);
        for (;;) {
            std::unique_lock lock(mu);
            if (letters.empty()) return;
            const auto letter = letters.front();
            letters.pop_front();
            lock.unlock();
            auto reply = answer(letter->request);
            lock.lock();
            letter->reply = std::move(reply);
            answered.notify_all();
        }
    }
    void close() {
        std::lock_guard lock(mu);
        closed = true;
        answered.notify_all();
    }
    Fd wake;

private:
    struct Letter {
        ApiRequest request;
        std::optional<std::pair<int, Value>> reply;
    };
    std::mutex mu;
    std::condition_variable answered;
    std::deque<std::shared_ptr<Letter>> letters;
    bool closed = false;
};

}  // namespace

void serve_control(State& state, const std::string& socket_path, const std::string& specs_directory,
                   const Value& capabilities, const std::function<bool(const Spec&)>& allowed,
                   const std::function<bool(const Spec&)>& watch_request_allowed,
                   const Acquire& acquire, const std::function<bool()>& stopping,
                   const std::function<void()>& refresh_capabilities, const ServiceSettings& settings) {
    Listener listener(socket_path);
    Control control(state, specs_directory, capabilities, allowed, watch_request_allowed, acquire, settings);
    const auto answer = [&](const std::function<Request()>& read) -> std::pair<int, Value> {
        try { return control.dispatch(read()); }
        catch (const BadRequest& e) { return {e.status, error(e.what())}; }
        catch (const DatabaseError&) { return {503, error("storage_unavailable")}; }
        catch (const std::exception&) {
            // Errors may contain private site selectors, source URLs, or session details.
            return {500, error("internal_error")};
        }
    };
    Mailbox mailbox;
    std::optional<DirectoryDeliverySink> results;
    if (settings.delivery_destination) results.emplace(*settings.delivery_destination);
    std::optional<PrivateApi> api;
    if (settings.listener) {
        api.emplace(*settings.listener, [&](const ApiRequest& request, double seconds) -> ApiReply {
            if (results && starts_with(request.target, "/deliveries/")) return answer_delivery(*results, request);
            if (settings.runs)
                if (auto reply = settings.runs->answer(request)) return *reply;
            auto reply = mailbox.ask(request, seconds);
            if (settings.runs && request.method == "GET" && reply.first == 200) {
                if (request.target == "/health") reply.second.set("research", settings.runs->health());
                if (request.target == "/manifest") reply.second.set("research", settings.runs->manifest());
            }
            if (request.method == "GET" && request.target == "/health" && reply.first == 200) {
                const auto bytes = control.mission_bytes.read();
                reply.second.set("retained_archive_bytes", bytes);
                if (bytes < 0) reply.second.set("retained_archive_error", "measurement_unavailable");
            }
            return {reply.first, json::dump(reply.second)};
        });
        auto ready = answer([] { return request_of("GET", "/health", ""); }).second;
        ready.set("address", json::Array{settings.listener->host, api->port()});
        std::cout << json::dump(ready) << std::endl;
    }
    struct CloseMailbox {
        Mailbox& mailbox;
        ~CloseMailbox() { mailbox.close(); }
    } closing{mailbox};
    std::optional<double> stop_at;
    while (!stopping() || control.working()) {
        if (!stopping()) refresh_capabilities();
        control.tick(stopping());
        if (stopping()) {
            if (settings.runs) settings.runs->closing();
            if (settings.shutdown_grace_seconds) {
                if (!stop_at) stop_at = now_seconds() + *settings.shutdown_grace_seconds;
                if (now_seconds() >= *stop_at) control.put_off_missions();
            }
            ::poll(nullptr, 0, 100);
            continue;
        }
        pollfd fds[]{{listener.fd.fd, POLLIN, 0}, {mailbox.wake.fd, POLLIN, 0}, {control.completed.fd, POLLIN, 0}};
        if (::poll(fds, std::size(fds), control.poll_timeout_ms()) <= 0) continue;
        if (fds[2].revents) {
            eventfd_t count{};
            while (::eventfd_read(control.completed.fd, &count) < 0 && errno == EINTR) {}
        }
        if (fds[1].revents) mailbox.serve([&](const ApiRequest& request) {
            return answer([&] {
                const bool get = request.method == "GET";
                if ((!get && request.method != "POST") || (get && !request.body.empty())) throw BadRequest(400, "invalid_request_line");
                return request_of(request.method, request.target, request.body);
            });
        });
        if (!fds[0].revents) continue;
        Fd client(::accept4(listener.fd.fd, nullptr, nullptr, SOCK_CLOEXEC));
        if (client.fd < 0) continue;
        ucred peer{};
        socklen_t size = sizeof(peer);
        if (::getsockopt(client.fd, SOL_SOCKET, SO_PEERCRED, &peer, &size) != 0 || peer.uid != ::geteuid()) continue;
        const auto [status, result] = answer([&] { return receive(client.fd); });
        try { respond(client.fd, status, result); } catch (const BadRequest&) {}
    }
    if (settings.runs) settings.runs->stop();
}

}  // namespace ghn
