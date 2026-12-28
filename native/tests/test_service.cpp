// The private HTTP listener, secrets by variable name, the fixed refusal reasons, limits on stages,
// and helper processes that run locked down and side by side.
#include <arpa/inet.h>
#include <sys/inotify.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <filesystem>
#include <future>
#include <set>

#include "credentials.hpp"
#include "private_api.hpp"
#include "private_store.hpp"
#include "operations.hpp"
#include "refusals.hpp"
#include "service_settings.hpp"
#include "stages.hpp"
#include "testing.hpp"
#include "util.hpp"
#include "worker.hpp"

using namespace ghn;

std::string temp_dir();

TEST(operation_totals_distinguish_extraction_from_access_and_delivery) {
    ops::RunActivity runs;
    auto row = json::parse(R"({"state":"completed","queued_at":1.25,"started_at":1.5,"finished_at":3})");
    auto receipt = json::parse(R"({"refusals":[{"reason":"locator_drift"},{"reason":"login_wall"}]})");
    runs.observe(row, receipt);
    row.set("state", "failed");
    row.set("finished_at", 4);
    runs.observe(row, receipt);
    row.set("state", "completed");
    row.set("delivery_only", true);
    runs.observe(row, receipt);
    const auto totals = runs.report();
    CHECK_EQ(totals.integer("completed"), 1);
    CHECK_EQ(totals.integer("failed"), 1);
    CHECK_EQ(totals.integer("extraction_failures"), 2);
    CHECK_EQ(totals.integer("last_completed_ms"), 3000);
    CHECK_EQ(totals.integer("max_queue_ms"), 250);
}

namespace {

const std::string kExamples = std::string(GHN_FIXTURES) + "/../../../examples/";

template <class Work>
std::string refusal(Work&& work) {
    try { work(); } catch (const std::exception& e) { return e.what(); }
    return "";
}
bool says(const std::string& text, const std::string& part) { return text.find(part) != std::string::npos; }

struct Token {
    explicit Token(const std::string& value) { ::setenv("GHN_TEST_TOKEN", value.c_str(), 1); }
    ~Token() { ::unsetenv("GHN_TEST_TOKEN"); }
};

ListenerConfig listener(const std::string& more = "") {
    const auto raw = toml_to_json("credential_environment_variable = \"GHN_TEST_TOKEN\"\n" + more);
    strict::Model m(raw, "service");
    auto config = read_listener(m);
    m.finish();
    return config;
}

int connect_to(int port) {
    const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    sockaddr_in at{};
    at.sin_family = AF_INET;
    at.sin_port = htons(static_cast<uint16_t>(port));
    at.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (::connect(fd, reinterpret_cast<sockaddr*>(&at), sizeof at) != 0) throw std::runtime_error("cannot connect to the test listener");
    return fd;
}
std::string all_of(int fd) {
    std::string out;
    char part[4096];
    for (ssize_t n; (n = ::recv(fd, part, sizeof part, 0)) > 0;) out.append(part, static_cast<size_t>(n));
    ::close(fd);
    return out;
}
std::string say(int port, const std::string& wire) {
    const int fd = connect_to(port);
    (void)!::send(fd, wire.data(), wire.size(), MSG_NOSIGNAL);
    return all_of(fd);
}

const std::string kGood = "Authorization: Bearer right\r\n";

}  // namespace

TEST(the_private_listener_answers_only_its_own_token) {
    Token token("right");
    std::atomic<int> answered{0};
    PrivateApi api(listener(), [&](const ApiRequest& request, double) {
        ++answered;
        return ApiReply{200, "{\"was\":" + json::quote(request.method + " " + request.target + " " + request.body) + "}"};
    });
    CHECK(api.port() > 0);
    const auto good = say(api.port(), "PUT /x HTTP/1.1\r\n" + kGood + "Content-Length: 2\r\n\r\nhi");
    CHECK(says(good, "HTTP/1.1 200 ") && says(good, "PUT /x hi"));
    for (const auto* header : {"", "Authorization: Bearer wrong\r\n", "Authorization: right\r\n", "Authorization: Bearer right2\r\n"})
        CHECK(says(say(api.port(), std::string("GET /x HTTP/1.1\r\n") + header + "\r\n"), " 401 "));
    // Repeated or chunked framing, another protocol and a bad length get no answer at all.
    for (const auto& wire : {"GET /x HTTP/1.1\r\n" + kGood + kGood + "\r\n", "GET /x HTTP/1.0\r\n" + kGood + "\r\n", "GET /x HTTP/1.1\r\n" + kGood + "Transfer-Encoding: chunked\r\n\r\n",
                             "GET /x HTTP/1.1\r\n" + kGood + "Content-Length: -1\r\n\r\n", std::string("nonsense\r\n\r\n")})
        CHECK_EQ(say(api.port(), wire), std::string());
    CHECK_EQ(answered.load(), 1);
    CHECK(says(refusal([] { ::unsetenv("GHN_TEST_TOKEN"); PrivateApi(listener(), {}); }), "$GHN_TEST_TOKEN"));
}

TEST(the_private_listener_reuses_its_only_slot_after_each_completed_reply) {
    Token token("right");
    PrivateApi api(listener("max_connections = 1\n"), [](const ApiRequest&, double) { return ApiReply{200, "{}"}; });
    const auto request = "GET /quick HTTP/1.1\r\n" + kGood + "\r\n";
    int received = 0;
    for (int i = 0; i < 256; ++i)
        if (says(say(api.port(), request), " 200 ")) ++received;
    CHECK_EQ(received, 256);
}

TEST(the_private_listener_keeps_its_limits_and_serves_several_at_once) {
    Token token("right");
    std::promise<void> release;
    auto released = release.get_future().share();
    PrivateApi api(listener("max_request_bytes = 100\nmax_header_bytes = 256\nmax_connections = 2\nrequest_timeout_seconds = 1.0\n"), [&](const ApiRequest& request, double) {
        if (request.target == "/slow") released.wait();
        return ApiReply{200, "{}"};
    });
    CHECK(says(say(api.port(), "PUT /x HTTP/1.1\r\n" + kGood + "Content-Length: 101\r\n\r\n"), " 413 "));
    CHECK_EQ(say(api.port(), "GET /x HTTP/1.1\r\n" + kGood + "X: " + std::string(300, 'a') + "\r\n\r\n"), std::string());
    const auto begun = std::chrono::steady_clock::now();
    CHECK_EQ(say(api.port(), "GET /x HTTP/1.1\r\n"), std::string());  // never finishes its headers
    CHECK(std::chrono::steady_clock::now() - begun < std::chrono::seconds(4));
    const int slow = connect_to(api.port());
    const auto wire = "GET /slow HTTP/1.1\r\n" + kGood + "\r\n";
    (void)!::send(slow, wire.data(), wire.size(), MSG_NOSIGNAL);
    ::usleep(150000);
    CHECK(says(say(api.port(), "GET /quick HTTP/1.1\r\n" + kGood + "\r\n"), " 200 "));
    const int idle = connect_to(api.port());
    ::usleep(150000);
    CHECK_EQ(say(api.port(), "GET /third HTTP/1.1\r\n" + kGood + "\r\n"), std::string());
    release.set_value();
    CHECK(says(all_of(slow), " 200 "));
    ::close(idle);
}

TEST(the_listener_stays_on_this_machine_unless_told) {
    for (const auto* host : {"0.0.0.0", "::", "8.8.8.8", "169.254.1.1", "example.org"}) CHECK(says(refusal([&] { listener(std::string("allow_private_address = true\nhost = \"") + host + "\"\n"); }), "service.host"));
    CHECK(says(refusal([] { listener("host = \"10.0.0.4\"\n"); }), "allow_private_address = true"));
    CHECK_EQ(listener("allow_private_address = true\nhost = \"100.64.0.9\"\n").host, std::string("100.64.0.9"));
    CHECK_EQ(listener("host = \"::1\"\n").max_connections, 16);
    CHECK(says(refusal([] { listener("port = 70000\n"); }), "service.port"));
    const auto settings = read_service_settings(toml_to_json(read_file(kExamples + "native-service.toml")));
    CHECK(settings.max_jobs == 1000 && settings.recovery && settings.recovery->hold && settings.listener->port == 8765);
    auto changed = settings;
    CHECK_EQ(changed.policy_sha256(), settings.policy_sha256());
    changed.options.set("version", "2");
    CHECK_EQ(changed.policy_sha256(), settings.policy_sha256());
    changed.options.set("egress", "elsewhere");
    CHECK(changed.policy_sha256() != settings.policy_sha256());
    const auto with = [](const std::string& more) {
        return refusal([&] { read_service_settings(toml_to_json("schema = \"ghimera.native-service/1\"\ncredential_environment_variable = \"T\"\n" + more)); });
    };
    CHECK_EQ(with(""), std::string());
    CHECK(says(with("[recovery]\non_restart = \"forget\"\n"), "service.recovery.on_restart"));
    CHECK(says(with("[jobs]\nmax_jobs = 1\nmax_active_jobs = 2\n"), "max_active_jobs"));
    CHECK(says(with("[jobs]\nmax_job = 1\n"), "service.jobs.max_job:"));
    CHECK(says(with("[jobs]\nreserved_watch_queue = 1\n"), "service.jobs.reserved_watch_queue"));
    CHECK(says(with("[jobs]\nmax_queued = 2\nreserved_watch_queue = 2\n"), "reserved_watch_queue"));
    CHECK_EQ(with("[jobs]\nmax_queued = 2\nreserved_watch_queue = 1\n"), std::string());
    CHECK(says(with("token = \"x\"\n"), "service.token"));
}

TEST(secrets_are_bound_by_the_name_of_their_variable) {
    const auto bindings = load_credentials(kExamples + "credential-bindings.json");
    CHECK_EQ(bindings.variable("http://127.0.0.1:19001/v1/chat/completions"), std::string("COLLECTOR_COMPLETION_KEY"));
    CHECK_EQ(bindings.variable("", true), std::string("COLLECTOR_EMBEDDING_KEY"));
    CHECK_EQ(bindings.sources.at("replace-with-declared-session").front().second, std::string("COLLECTOR_ENTITLED_COOKIE"));
    const auto with = [](const std::string& rows) {
        return refusal([&] { read_credentials(json::parse("{\"schema\":\"chimera.command-credentials/1\",\"completions\":[" + rows + "]}")); });
    };
    const std::string one = "{\"endpoint\":\"http://a/\",\"environment_variable\":\"GHN_TEST_TOKEN\"}";
    CHECK_EQ(with(one), std::string());
    CHECK(says(with(one + "," + one), "repeats"));
    CHECK(says(with("{\"endpoint\":\"http://a/\",\"environment_variable\":\"sk-live value\"}"), "never the value"));
    CHECK(!says(with("{\"endpoint\":\"http://a/\",\"environment_variable\":\"sk-live value\"}"), "sk-live"));
    CHECK(says(with("{\"endpoint\":\"http://a/\",\"secret\":\"x\"}"), "completions[0]"));

    auto bound = read_credentials(json::parse("{\"schema\":\"chimera.command-credentials/1\",\"completions\":[" + one + "],\"encoder_environment_variable\":\"GHN_TEST_TOKEN\"}"));
    CHECK(says(refusal([&] { bound.check(); }), "GHN_TEST_TOKEN"));
    {
        Token token("two\nlines");
        const auto why = refusal([&] { bound.check(); });
        CHECK(says(why, "GHN_TEST_TOKEN") && !says(why, "two"));
    }
    Token token("right");
    CHECK_EQ(refusal([&] { bound.check(); }), std::string());
    const auto service = [](const std::string& endpoint, bool encoder = false) {
        const auto raw = toml_to_json("endpoint = \"" + endpoint + "\"\napproved_addresses = [\"127.0.0.1\"]\nallow_plaintext = true\nallow_plaintext_credentials = true\nauthorization = \"bearer\"\n");
        strict::Model m(raw, "model");
        return read_service(m, encoder);
    };
    const std::string mine = "http://127.0.0.1:1/v1";
    CHECK(says(refusal([&] { service(mine); }), "credential_env"));
    bound.completions = {{mine, "GHN_TEST_TOKEN"}};
    bind_credentials(bound);
    CHECK_EQ(service(mine).credential_env.front(), std::string("GHN_TEST_TOKEN"));
    CHECK_THROWS(service("http://127.0.0.1:2/v1"));
    CHECK_EQ(service("http://127.0.0.1:2/v1", true).credential_env.front(), std::string("GHN_TEST_TOKEN"));
    bind_credentials({});
}

TEST(refusals_come_from_one_list_and_removed_settings_are_named) {
    CHECK_EQ(refusals().size(), size_t(25));
    CHECK_EQ(refusal_sentence("paywall"), std::string_view("Subscription required; supply an entitled session or another source."));
    CHECK(refusal_sentence("made_up").empty());
    CHECK_THROWS(GhimeraRefused("made_up", "x"));
    const GhimeraRefused refused("bound_exceeded", bound_detail("max_chars", 12, 10));
    CHECK_EQ(std::string(refused.what()), std::string("bound_exceeded: One input exceeded an input bound and could not be cut; this page or call only. "
                                                      "(input bound max_chars exceeded: 12 over limit 10; an input bound, not a spend limit)"));
    CHECK_EQ(py_len(refusal_detail(replace_all(std::string(500, 'x'), "x", "港 "))), size_t(400));
    CHECK_EQ(refusal_detail("two\n lines"), std::string("two lines"));

    const auto recipe = [](const std::string& text) { return refusal([&] { refuse_removed_settings(toml_to_json(text)); }); };
    CHECK_EQ(recipe("wall_seconds = 5\n"), std::string("recipe key 'wall_seconds' is refused: the core no longer has run ceilings (removed in 0.4.12); delete the key"));
    CHECK(says(recipe("[research]\nquery_budget = 5\n"), "'research.query_budget'"));
    CHECK(says(recipe("[model_work.results]\nmax_total_result_bytes = 5\n"), "'model_work.results.max_total_result_bytes'"));
    CHECK(says(recipe("[[discovery.providers]]\nid = \"a\"\n[[discovery.providers]]\nmax_calls = 5\n"), "'discovery.providers[1].max_calls'"));
    CHECK_EQ(recipe("title = \"x\"\n[research]\nmax_calls = 5\n"), std::string());
}

TEST(each_kind_of_step_has_its_own_places) {
    StageSlots free;
    { const auto a = free.enter(Stage::judge); const auto b = free.enter(Stage::judge); }
    auto raw = toml_to_json(read_file(kExamples + "execution.toml"));
    raw.set("judge_workers", 1);
    StageSlots slots(raw);
    std::atomic<int> judging{0}, most{0};
    const auto judge = [&] {
        const auto place = slots.enter(Stage::judge);
        most = std::max(most.load(), ++judging);
        ::usleep(5000);
        --judging;
    };
    std::future<void> waiting;
    {
        const auto held = slots.enter(Stage::judge);
        const auto beside = slots.enter(Stage::extraction);  // does not wait for the judge
        waiting = std::async(std::launch::async, judge);
        CHECK(waiting.wait_for(std::chrono::milliseconds(50)) == std::future_status::timeout);
    }
    waiting.get();
    std::vector<std::thread> all;
    for (int i = 0; i < 4; ++i) all.emplace_back(judge);
    for (auto& one : all) one.join();
    CHECK_EQ(most.load(), 1);
    raw.erase("visual_workers");
    CHECK(says(refusal([&] { StageSlots bad(raw); }), "execution.visual_workers"));
}

namespace {

// Says who it is and what it sees; "sleep" lasts, "die" ends the process.
constexpr const char* kHelper = R"PY(import json, os, sys, time
import shared
for line in sys.stdin:
    ask = json.loads(line)
    out = {"schema": "ghimera.worker/1", "id": ask["id"], "ok": True}
    if ask["op"] == "hello":
        out["ops"] = ["hello", "look", "sleep", "die", "telegram_poll"]
    elif ask["op"] == "die":
        os._exit(1)
    else:
        if ask["op"] == "sleep":
            time.sleep(0.4)
        out.update(pid=os.getpid(), cwd=os.getcwd(), env=sorted(os.environ), path=os.environ.get("PYTHONPATH", ""), word=shared.WORD,
                   fds=len(os.listdir("/proc/self/fd")))
    print(json.dumps(out), flush=True)
)PY";

}  // namespace

TEST(helper_processes_run_side_by_side_from_a_pinned_copy_and_without_the_collectors_secrets) {
    const auto dir = temp_dir();
    make_dirs(dir + "/code/helper/__pycache__");
    write_file_atomic(dir + "/code/helper/__init__.py", "");
    write_file_atomic(dir + "/code/helper/__main__.py", replace_all(kHelper, "import shared", "from helper import shared"));
    write_file_atomic(dir + "/code/helper/shared.py", "WORD = 'first'\n");
    write_file_atomic(dir + "/code/helper/notes.txt", "not code");
    Token secret("collector-secret");
    ::setenv("GHN_TEST_ALLOWED", "yes", 1);
    auto pool = read_worker_pool(toml_to_json(read_file(kExamples + "native-worker-pool.toml")));
    CHECK_EQ(pool.processes, 2);
    pool.directory = dir + "/private";
    pool.packages = {dir + "/code/helper"};
    pool.environment = {"GHN_TEST_ALLOWED"};
    const std::vector<std::string> argv{"python3", "-m", "helper"};
    {
        Worker worker(argv, 20, 0, {}, pool);
        CHECK(says(refusal([&] { Worker second(argv, 20, 0, {}, pool); }), "another collector"));
        const auto seen = worker.call("look", json::Value::object());
        std::string variables;
        for (const auto& name : seen.find("env")->as_array()) variables += name.as_string() + " ";
        CHECK(says(variables, "GHN_TEST_ALLOWED") && !says(variables, "GHN_TEST_TOKEN"));
        CHECK_EQ(seen.str("cwd"), std::filesystem::canonical(dir + "/private").string());
        CHECK(seen.integer("fds") <= 4);
        const auto copy = seen.str("path");
        CHECK(starts_with(copy, dir + "/private/package-"));
        CHECK(path_exists(copy + "/helper/shared.py") && !path_exists(copy + "/helper/notes.txt") && !path_exists(copy + "/helper/__pycache__"));
        struct stat st{};
        ::stat((copy + "/helper/shared.py").c_str(), &st);
        CHECK_EQ(st.st_mode & 0777, 0400u);
        ::stat((copy + "/helper").c_str(), &st);
        CHECK_EQ(st.st_mode & 0777, 0500u);

        auto one = std::async(std::launch::async, [&] { return worker.call("sleep", json::Value::object()).integer("pid"); });
        auto two = std::async(std::launch::async, [&] { return worker.call("sleep", json::Value::object()).integer("pid"); });
        const auto first = one.get(), second = two.get();
        CHECK(first != second);
        // A session stays with one process, whichever ones are free.
        const auto session = worker.call("telegram_poll", json::Value::object()).integer("pid");
        auto busy = std::async(std::launch::async, [&] { return worker.call("sleep", json::Value::object()).integer("pid"); });
        ::usleep(100000);
        CHECK_EQ(worker.call("telegram_poll", json::Value::object()).integer("pid"), session);
        CHECK(busy.get() != session);

        // The code was read once: a change on disk reaches no process, not even one started later.
        write_file_atomic(dir + "/code/helper/shared.py", "WORD = 'second'\n");
        CHECK_THROWS(worker.call("die", json::Value::object()));
        CHECK_THROWS(worker.call("die", json::Value::object()));
        CHECK_EQ(worker.call("look", json::Value::object()).str("word"), std::string("first"));
    }
    CHECK(std::filesystem::is_empty(dir + "/private"));
    make_dirs(dir + "/private/package-left/x");
    const auto unrelated = dir + "/other";
    make_dirs(unrelated);
    write_file_atomic(unrelated + "/keep", "retained");
    std::filesystem::permissions(unrelated, std::filesystem::perms(0750));
    std::filesystem::create_directory_symlink(unrelated, dir + "/private/package-link");
    std::filesystem::create_directory_symlink(unrelated, dir + "/private/package-left/x/link");
    { Worker worker(argv, 20, 0, {}, pool); CHECK(!path_exists(dir + "/private/package-left")); }
    CHECK(std::filesystem::is_empty(dir + "/private"));
    CHECK(std::filesystem::status(unrelated).permissions() == std::filesystem::perms(0750));
    CHECK_EQ(read_file(unrelated + "/keep"), std::string("retained"));

    std::filesystem::create_symlink("/etc/hostname", dir + "/code/helper/linked.py");
    CHECK(says(refusal([&] { WorkerCode code(pool.packages); }), "is a link"));
    std::filesystem::remove(dir + "/code/helper/linked.py");
    std::filesystem::remove(dir + "/code/helper/__init__.py");
    CHECK(says(refusal([&] { WorkerCode code(pool.packages); }), "not a Python package"));
    ::unsetenv("GHN_TEST_ALLOWED");
    const auto with = [](const std::string& more) { return refusal([&] { read_worker_pool(toml_to_json("schema = \"ghimera.worker-pool/1\"\ndirectory = \"/x/y\"\n" + more)); }); };
    CHECK(says(with("processes = 33\n"), "worker_pool.processes"));
    CHECK(says(with("environment = [\"LD_PRELOAD\"]\n"), "LD_"));
    CHECK(says(with("environment = [\"A=b\"]\n"), "never values"));
}

TEST(mission_archive_size_survives_cold_start_retry_and_failure) {
    const auto root = temp_dir() + "/missions";
    ops::MissionBytes usage(root);
    CHECK_EQ(usage.read(), 0);
    make_dirs(root + "/one/nested");
    make_dirs(root + "/two");
    {
        ops::MissionBytes::Writer first(usage, "one");
        write_file_atomic(root + "/one/nested/partial", "1234");
        std::filesystem::create_symlink("partial", root + "/one/nested/other");
        CHECK_EQ(usage.read(), 4);
        auto peer = std::async(std::launch::async, [&] {
            ops::MissionBytes::Writer second(usage, "two");
            write_file_atomic(root + "/two/record", "ABC");
            CHECK_EQ(usage.read(), 7);
        });
        peer.get();
        CHECK_EQ(usage.read(), 7);
    }
    CHECK_EQ(usage.read(), 7);

    ops::MissionBytes restored(root);
    CHECK_THROWS(([&] {
        ops::MissionBytes::Writer retry(restored, "one");
        CHECK_EQ(restored.read(), 7);
        write_file_atomic(root + "/one/nested/partial", "12");
        throw std::runtime_error("interrupted");
    }()));
    CHECK_EQ(restored.read(), 5);
    {
        ops::MissionBytes::Writer retry(restored, "one");
        CHECK_EQ(restored.read(), 5);
        write_file_atomic(root + "/one/nested/partial", "12345");
        CHECK_EQ(restored.read(), 8);
    }
    CHECK_EQ(restored.read(), 8);
    CHECK_EQ(ops::MissionBytes(root).read(), 8);
}

TEST(mission_archive_size_does_not_reopen_retired_directories) {
    const auto root = temp_dir();
    make_dirs(root + "/settled");
    write_file_atomic(root + "/settled/sealed", "one");
    Descriptor events(::inotify_init1(IN_NONBLOCK | IN_CLOEXEC));
    CHECK(events && ::inotify_add_watch(events.get(), (root + "/settled").c_str(), IN_OPEN) >= 0);
    ops::MissionBytes usage(root);
    CHECK_EQ(usage.read(), 3);
    char buffer[4096];
    CHECK(::read(events.get(), buffer, sizeof buffer) > 0);
    for (int i = 0; i < 32; ++i) CHECK_EQ(usage.read(), 3);
    CHECK(::read(events.get(), buffer, sizeof buffer) == -1 && errno == EAGAIN);
}

TEST(mission_archive_size_retries_a_failed_measurement_and_ignores_symlinks) {
    const auto root = temp_dir();
    const auto missions = root + "/missions";
    write_file_atomic(missions, "unexpected file");
    ops::MissionBytes usage(missions);
    CHECK_EQ(usage.read(), -1);
    std::filesystem::rename(missions, root + "/other");
    make_dirs(missions + "/one");
    std::filesystem::create_directory_symlink(root, missions + "/one/loop");
    write_file_atomic(missions + "/one/body", "page");
    CHECK_EQ(usage.read(), 4);
    {
        ops::MissionBytes::Writer first(usage, "one");
        std::filesystem::rename(missions + "/one", root + "/old");
        write_file_atomic(missions + "/one", "invalid");
    }
    CHECK_EQ(usage.read(), 7);
    std::filesystem::rename(missions, root + "/unmounted");
    CHECK_EQ(usage.read(), -1);
    make_dirs(missions);
    CHECK_EQ(usage.read(), -1);
    std::filesystem::remove(missions);
    std::filesystem::rename(root + "/unmounted", missions);
    CHECK_EQ(usage.read(), 7);
    CHECK_EQ(ops::MissionBytes("").read(), 0);
}

TEST(resource_reservations_leave_both_schedulers_room_and_release_on_exit) {
    ghn::Resources gate(ghn::json::parse(R"({"max_active":3,"reserved_research":1,"reserved_collection":1})"));
    const ghn::Demand mission{"mission", "web", "one", {"one.test"}};
    const ghn::Demand question{"research", "web", "two", {}};
    CHECK(!gate.acquire(question));
    gate.start(".", {});
    auto first = gate.acquire(mission), second = gate.acquire(mission);
    CHECK(first && second && !gate.acquire(mission));
    auto third = gate.acquire(question);
    CHECK(third && !gate.acquire(question));
    first.reset();
    auto fourth = gate.acquire(question);
    second.reset();
    CHECK(fourth && !gate.acquire(question) && gate.acquire(mission));
}

TEST(waiting_schedulers_alternate_when_a_single_slot_is_contended) {
    ghn::Resources gate(ghn::json::parse(R"({"max_active":1})"));
    gate.start(".", {});
    const ghn::Demand mission{"mission", "web", "one", {"one.test"}};
    const ghn::Demand question{"research", "web", "two", {}};
    auto current = gate.acquire(mission);
    for (int i = 0; i < 100; ++i) {
        CHECK(current && !gate.acquire(question));
        current.reset();
        CHECK_EQ(gate.check(mission), "scheduler_turn");
        current = gate.acquire(question);
        CHECK(current && gate.check(mission, true) == "global_capacity");
        current.reset();
        CHECK(!gate.acquire(question));
        current = gate.acquire(mission);
    }
}

TEST(waiting_schedulers_can_drain_overlapping_hosts_before_the_last_permit_returns) {
    const ghn::Demand first{"mission", "first", "a", {"one.test"}};
    const ghn::Demand second{"mission", "second", "b", {"two.test"}};
    const ghn::Demand third{"mission", "third", "c", {"three.test"}};
    for (const auto& hosts : {std::set<std::string>{}, std::set<std::string>{"one.test", "two.test"}}) {
        ghn::Resources gate(ghn::json::parse(R"({"max_active":3,"max_per_host":1,"reserved_research":1,"reserved_collection":1})"));
        gate.start(".", {});
        const ghn::Demand study{"research", "study", "q", hosts};
        auto one = gate.acquire(first), two = gate.acquire(second);
        CHECK(one && two && !gate.acquire(study));
        one.reset();
        CHECK_EQ(gate.check(study), "host_capacity");
        CHECK_EQ(gate.check(first), "scheduler_turn");
        CHECK_EQ(gate.check(third), hosts.empty() ? "scheduler_turn" : "");
        two.reset();
        auto research = gate.acquire(study);
        CHECK(research && !gate.acquire(first) && !gate.acquire(second));
    }
}

TEST(waiting_schedulers_preserve_standing_capacity_without_blocking_spare_permits) {
    ghn::Resources gate(ghn::json::parse(R"({"max_active":6,"max_per_host":2,"max_per_source":1,"max_per_profile":1})"));
    gate.start(".", {});
    const ghn::Demand watch{"standing", "feed", "daily", {"one.test", "two.test"}};
    auto a = gate.acquire({"research", "a", "a", {"one.test"}});
    auto b = gate.acquire({"research", "b", "b", {"one.test"}});
    CHECK(a && b && gate.check(watch, true) == "host_capacity");
    CHECK_EQ(gate.check({"research", "feed", "c", {"three.test"}}), "scheduler_turn");
    CHECK_EQ(gate.check({"research", "c", "daily", {"three.test"}}), "scheduler_turn");
    const ghn::Demand peer{"research", "d", "d", {"two.test"}};
    auto spare = gate.acquire({"research", "c", "c", {"two.test"}});
    CHECK(spare && !gate.acquire(peer));
    a.reset();
    CHECK(gate.acquire(watch));
}

TEST(watch_alerts_track_missed_schedules_and_failures_within_one_revision) {
    State db(temp_dir() + "/state", true);
    auto watch = json::parse(R"({"id":"daily","mode":"standing","state":"active","next_run_at":1})");
    const auto late = ops::inspect(db, watch);
    CHECK_EQ(late.find("alerts")->as_array().at(0).str("reason"), std::string("watch_overdue"));
    watch.set("state", "paused");
    CHECK_EQ(ops::inspect(db, watch).find("alerts")->size(), 0U);
    watch.set("run_count", 2);
    auto run = json::parse(R"({"revision":"first","state":"failed","receipt":{"error":"private text"}})");
    const auto save = [&](int n) {
        db.control_set("runs:daily", "000000000000000" + std::to_string(n), json::dump(run));
    };
    save(1);
    save(2);
    const auto failed = ops::inspect(db, watch);
    CHECK_EQ(failed.find("alerts")->as_array().at(0).str("reason"), std::string("repeated_run_failure"));
    CHECK(json::dump(failed).find("private text") == std::string::npos);
    run.set("state", "completed");
    run.set("receipt", json::parse(R"({"refusals":[{"reason":"extraction_failed"}]})"));
    save(1);
    CHECK_EQ(ops::inspect(db, watch).find("alerts")->size(), 0U);
    save(2);
    const auto broken = ops::inspect(db, watch);
    CHECK_EQ(broken.find("alerts")->as_array().at(0).str("reason"), std::string("repeated_extraction_failure"));
    run.set("revision", "second");
    save(2);
    CHECK_EQ(ops::inspect(db, watch).find("alerts")->size(), 0U);
}
