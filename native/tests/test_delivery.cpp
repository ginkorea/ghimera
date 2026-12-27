// Whole results in the durable queue: records and digests as the Python version writes them, retries,
// a local and a remote destination, removal by age, the background program, and the receiving side.
#include <sqlite3.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <filesystem>
#include <sstream>

#include "delivery.hpp"
#include "fake_service.hpp"
#include "testing.hpp"

using namespace ghn;

std::string temp_dir();
json::Value item_n(int n);

namespace {

const std::string kFixtures = GHN_FIXTURES;
const std::string kExamples = kFixtures + "/../../../examples/";
// From the Python version, for tests/fixtures/harvest.json delivered to owned_archive at fixture-1.
const std::string kHarvestId = "d98218dd24d0568c562371feac472e8680503eb20d6e2a70d6088ff6f9395160";
const std::string kTarget = "[target]\nschema = \"ghimera.delivery-target/1\"\nid = \"owned_archive\"\nrevision = \"fixture-1\"\n";

std::string harvest() { return read_file(kFixtures + "/harvest.json"); }
std::string another(int n) {
    return "{\"schema\":\"chimera.harvest/1\",\"goal\":{\"text\":\"port " + std::to_string(n) + "\"},\"documents\":[],\"ledger\":[],\"receipt\":{}}";
}

std::string outbox_text(const std::string& directory, const std::string& changes = "") {
    std::string text = "schema = \"ghimera.delivery-outbox/1\"\ndirectory = \"" + directory + "\"\nmax_items = 100\nmax_item_bytes = 1000000\n"
                       "max_total_item_bytes = 10000000\nmax_ack_bytes = 4096\nmax_attempt_records = 100\nmax_attempts = 3\nmax_claims_per_dispatch = 1\n"
                       "dispatch_concurrency = 1\ndatabase_timeout_seconds = 2.0\ndelivery_timeout_seconds = 5.0\nclaim_seconds = 10.0\nretry_delay_seconds = 1.0\n";
    for (const auto& change : split(changes, ';')) {
        if (change.empty()) continue;
        const auto key = change.substr(0, change.find(' '));
        const auto at = text.find(key + " = ");
        text.replace(at, text.find('\n', at) - at, change);
    }
    return text + kTarget;
}
DeliveryOutboxConfig outbox_config(const std::string& directory, const std::string& changes = "") {
    return read_outbox(toml_to_json(outbox_text(directory, changes)), "outbox");
}
DirectoryDeliveryConfig store_config(const std::string& directory, const std::string& more = kTarget, long long max_items = 100) {
    return read_directory_delivery(toml_to_json("schema = \"ghimera.directory-delivery/1\"\ndirectory = \"" + directory + "\"\nmax_items = " + std::to_string(max_items) +
                                                "\nmax_item_bytes = 1000000\nmax_total_item_bytes = 10000000\ndatabase_timeout_seconds = 2.0\n" + more), "destination");
}
DeliveryWorkerConfig worker_config(const std::string& more = "", const std::string& schema = "1", const std::string& grace = "1.0") {
    return read_delivery_worker(toml_to_json("schema = \"ghimera.delivery-worker/" + schema + "\"\npoll_seconds = 0.02\nshutdown_grace_seconds = " + grace +
                                             "\nretention = \"prune_acknowledged\"\nmax_prunes_per_cycle = 1\n" + more), "worker");
}
RemoteDeliveryConfig remote_config(const std::string& endpoint, const std::string& more = "") {
    return read_remote_delivery(toml_to_json("schema = \"ghimera.remote-delivery/1\"\nendpoint = \"" + endpoint + "\"\napproved_addresses = [\"127.0.0.1\"]\n"
                                             "allow_plaintext = true\nallow_plaintext_credentials = true\nauthorization = \"bearer\"\n"
                                             "credential_environment_variable = \"GHN_TEST_DELIVERY\"\ntimeout_seconds = 5.0\nmax_request_bytes = 1000000\n"
                                             "max_response_bytes = 10000\nmax_header_bytes = 10000\n" + more + kTarget), "destination");
}

template <class Work>
std::string refusal(Work&& work) {
    try { work(); } catch (const std::exception& e) { return e.what(); }
    return "";
}
bool says(const std::string& text, const std::string& part) { return text.find(part) != std::string::npos; }

long long rows(const std::string& path, const std::string& sql) {
    sqlite3* db = nullptr;
    sqlite3_open(path.c_str(), &db);
    sqlite3_stmt* s = nullptr;
    sqlite3_prepare_v2(db, sql.c_str(), -1, &s, nullptr);
    const auto n = sqlite3_step(s) == SQLITE_ROW ? sqlite3_column_int64(s, 0) : -1;
    sqlite3_finalize(s);
    sqlite3_close(db);
    return n;
}

bool eventually(const std::function<bool()>& holds) {
    for (int i = 0; i < 500; ++i) {
        if (holds()) return true;
        ::usleep(10000);
    }
    return false;
}

struct AwaySink : DeliverySink {  // a destination that never answers
    DeliveryTarget where{"owned_archive", "fixture-1"};
    const DeliveryTarget& target() const override { return where; }
    std::optional<DeliveryAck> lookup(const std::string&, const DeliveryLimit&) override { throw DeliveryUnavailable("secret detail"); }
    DeliveryAck write(const DeliveryItem&, const DeliveryLimit&) override { throw DeliveryUnavailable("secret detail"); }
};

struct InterruptedSink : DirectoryDeliverySink {  // keeps the copy, then loses the answer
    using DirectoryDeliverySink::DirectoryDeliverySink;
    std::atomic<int> writes{0};
    DeliveryAck write(const DeliveryItem& item, const DeliveryLimit& limit) override {
        DirectoryDeliverySink::write(item, limit);
        ++writes;
        for (;;) {
            limit.left();
            ::usleep(2000);
        }
    }
};

struct Bench {
    std::string dir = temp_dir();
    double now = 1000;
    DeliveryOutbox box;
    DirectoryDeliverySink store{store_config(dir + "/store"), true};
    explicit Bench(const std::string& changes = "") : box(outbox_config(dir + "/queue", changes), true, [this] { return now; }) {}
    std::string queue_file() const { return dir + "/queue/outbox.sqlite"; }
};

}  // namespace

TEST(a_delivery_has_the_python_versions_identity_and_policy_digests) {
    const auto config = load_delivery_file(kExamples + "delivery-command.toml");
    CHECK_EQ(config.outbox.digest, std::string("89e970dea9108c4b7ff74de842c50e76543131510c4a5f5dc39a58afb0552f07"));
    CHECK_EQ(config.worker.digest, std::string("bf5fc8a1b07436f982be8f7b4de4c9c8801b6c048e59c974f192aa57ca8efb84"));
    const DeliveryItem item{{"owned_archive", "fixture-1"}, delivery_payload(harvest())};
    CHECK_EQ(item.identity(), kHarvestId);
    CHECK_EQ(DeliveryItem::parse(item.bytes()).identity(), kHarvestId);
    // Laid out for reading, it is the same result: 0.00015885599998455290 keeps its spelling.
    std::string spaced = "\n" + replace_all(harvest(), ",\"documents\":", " ,\n  \"documents\" : ");
    CHECK_EQ(sha256_hex(delivery_payload(spaced)), sha256_hex(harvest()));
    CHECK(says(refusal([&] { DeliveryItem::parse(item.bytes() + " "); }), "exact form"));
    CHECK(says(refusal([] { delivery_payload("{\"schema\":\"someone.else/1\"}"); }), "not a result a queue carries"));
    CHECK(says(refusal([] { delivery_payload("{\"schema\":\"chimera.harvest/1\",\"goal\":{}}"); }), "documents"));
    const auto kept = [](const std::string& digest) {
        return "{\"schema\":\"ghimera.persistent-collection/1\",\"result\":" + another(1) + ",\"corpus\":{\"harvest_sha256\":\"" + digest + "\"}}";
    };
    CHECK_EQ(refusal([&] { delivery_payload(kept(sha256_hex(another(1)))); }), std::string());
    CHECK(says(refusal([&] { delivery_payload(kept(sha256_hex(another(2)))); }), "another harvest"));
}

TEST(a_queued_result_survives_a_restart_and_is_dropped_only_after_a_fresh_look_at_its_copy) {
    Bench b;
    const auto state = b.box.enqueue(harvest());
    CHECK_EQ(state.delivery_id, kHarvestId);
    CHECK(state.status == "pending" && state.payload_retained && !state.acknowledged);
    CHECK(b.box.enqueue(harvest()) == state);
    struct stat st{};
    ::stat((b.dir + "/queue").c_str(), &st);
    CHECK_EQ(st.st_mode & 0777, 0700u);
    ::stat(b.queue_file().c_str(), &st);
    CHECK_EQ(st.st_mode & 0777, 0600u);
    DeliveryOutbox again(outbox_config(b.dir + "/queue"), false, [&] { return b.now; });
    CHECK_EQ(again.result(kHarvestId), harvest());
    CHECK(says(refusal([&] { again.prune(kHarvestId, b.store); }), "unacknowledged"));
    const auto done = again.dispatch(b.store);
    CHECK_EQ(done.size(), size_t(1));
    CHECK(done.front().status == "acknowledged" && done.front().attempts == 1);
    CHECK_EQ(done.front().acknowledged->bytes(), "{\"schema\":\"ghimera.delivery-ack/1\",\"delivery_id\":\"" + kHarvestId + "\",\"payload_sha256\":\"" + sha256_hex(harvest()) +
             "\",\"target\":{\"schema\":\"ghimera.delivery-target/1\",\"id\":\"owned_archive\",\"revision\":\"fixture-1\"},\"payload_bytes\":3789,\"reference\":\"" + kHarvestId + "\"}");
    CHECK_EQ(b.store.result(kHarvestId), harvest());
    CHECK(again.dispatch(b.store).empty());
    const auto pruned = again.prune(kHarvestId, b.store);
    CHECK(!pruned.payload_retained && pruned.acknowledged == done.front().acknowledged);
    CHECK(again.enqueue(harvest()) == pruned);  // the record of it stays, so it is not sent twice
    CHECK(says(refusal([&] { again.result(kHarvestId); }), "dropped"));
}

TEST(a_result_whose_copy_is_gone_is_not_dropped) {
    Bench b;
    const auto id = b.box.enqueue(harvest()).delivery_id;
    b.box.dispatch(b.store);
    sqlite3* db = nullptr;
    sqlite3_open((b.dir + "/store/results.sqlite").c_str(), &db);
    sqlite3_exec(db, "DELETE FROM results", nullptr, nullptr, nullptr);
    sqlite3_close(db);
    CHECK(says(refusal([&] { b.box.prune(id, b.store); }), "no longer holds"));
    CHECK(b.box.state(id).payload_retained);
}

TEST(a_failed_delivery_waits_and_stops_at_its_limit_of_tries) {
    Bench b("max_attempts = 2");
    AwaySink away;
    const auto id = b.box.enqueue(harvest()).delivery_id;
    CHECK_EQ(b.box.dispatch(away).front().last_failure, std::string("unavailable"));
    CHECK(b.box.dispatch(away).empty());  // retry_delay_seconds has not passed
    b.now += 1;
    const auto last = b.box.dispatch(away).front();
    CHECK(last.exhausted && last.attempts == 2 && last.payload_retained);
    b.now += 100;
    CHECK(b.box.dispatch(b.store).empty());
    CHECK_EQ(b.box.summary().exhausted, 1);
    CHECK_EQ(rows(b.queue_file(), "SELECT COUNT(*) FROM attempts WHERE outcome='unavailable'"), 2);
    CHECK(!says(read_file(b.queue_file()), "secret detail"));
    DeliveryOutbox more(outbox_config(b.dir + "/queue", "max_attempts = 3"), false, [&] { return b.now; });
    CHECK_EQ(more.dispatch(b.store).front().status, std::string("acknowledged"));
    CHECK_EQ(more.state(id).attempts, 3);
}

TEST(the_log_of_tries_has_a_limit) {
    Bench b("max_attempt_records = 1");
    AwaySink away;
    b.box.enqueue(harvest());
    b.box.dispatch(away);
    b.now += 1;
    CHECK(says(refusal([&] { b.box.dispatch(away); }), "log of tries is full"));
}

TEST(a_copy_that_arrived_before_a_crash_is_acknowledged_and_not_written_again) {
    Bench b;
    InterruptedSink sink(store_config(b.dir + "/other"), true);
    const auto id = b.box.enqueue(harvest()).delivery_id;
    std::atomic<bool> stopped{false};
    std::thread sending([&] { CHECK(b.box.dispatch(sink, &stopped).empty()); });
    CHECK(eventually([&] { return sink.writes == 1; }));
    stopped = true;
    sending.join();
    auto state = b.box.state(id);
    CHECK(state.status == "delivering" && state.last_failure == "uncertain");
    CHECK(b.box.dispatch(sink).empty());  // the claim still stands
    b.now += 11;
    state = b.box.dispatch(sink).front();
    CHECK(state.status == "acknowledged" && state.attempts == 2);
    CHECK_EQ(sink.writes.load(), 1);
}

TEST(delivery_reconciliation_reads_an_independent_ledger_without_resending) {
    Bench b("max_attempts = 1");
    InterruptedSink sink(store_config(b.dir + "/other"), true);
    const auto id = b.box.enqueue(harvest()).delivery_id;
    std::atomic<bool> stopped{false};
    std::thread sending([&] { b.box.dispatch(sink, &stopped); });
    CHECK(eventually([&] { return sink.writes == 1; }));
    stopped = true;
    sending.join();
    CHECK_THROWS(b.box.reconcile(id, sink));
    b.now += 11;
    AwaySink away;
    CHECK_THROWS(b.box.reconcile(id, away));
    CHECK_THROWS(b.box.reconcile(id, b.store));
    CHECK(b.box.state(id).exhausted);
    CHECK(b.box.dispatch(sink).empty());
    auto settled = b.box.reconcile(id, sink);
    CHECK(settled.acknowledged && settled.attempts == 1);
    CHECK(b.box.reconcile(id, sink) == settled);
    CHECK_EQ(sink.writes.load(), 1);
}

TEST(native_senders_share_claim_capacity_and_producers_keep_idempotency_under_pressure) {
    Bench b;
    DeliveryOutbox peer(b.box.config(), false, [&] { return b.now; });
    const auto id = b.box.enqueue(another(1), 1).delivery_id;
    CHECK_EQ(peer.enqueue(another(1), 1).delivery_id, id);
    CHECK_THROWS(peer.enqueue(another(2), 1));
    const auto second = peer.enqueue(another(2), 2).delivery_id;
    InterruptedSink sink(store_config(b.dir + "/shared"), true);
    std::atomic<bool> stopped{false};
    std::thread sending([&] { b.box.dispatch(sink, &stopped); });
    const auto started = eventually([&] { return sink.writes == 1; });
    stopped = true;
    sending.join();
    CHECK(started);
    DirectoryDeliverySink receiver(store_config(b.dir + "/shared"));
    CHECK(peer.dispatch(receiver).empty());
    CHECK_EQ(peer.state(second).attempts, 0);
    b.now += 11;
    CHECK_EQ(peer.dispatch(receiver).at(0).delivery_id, id);
    CHECK_EQ(b.box.dispatch(receiver).at(0).delivery_id, second);
    CHECK_EQ(peer.summary().acknowledged, 2);
}

TEST(a_slow_delivery_does_not_hold_up_the_one_beside_it) {
    struct Slow : DirectoryDeliverySink {
        using DirectoryDeliverySink::DirectoryDeliverySink;
        std::atomic<bool> neighbor{false};
        std::string slow;
        DeliveryAck write(const DeliveryItem& item, const DeliveryLimit& limit) override {
            if (item.identity() == slow) while (!neighbor) { limit.left(); ::usleep(1000); }
            auto ack = DirectoryDeliverySink::write(item, limit);
            if (item.identity() != slow) neighbor = true;
            return ack;
        }
    };
    Bench b("max_claims_per_dispatch = 2;dispatch_concurrency = 2");
    Slow sink(store_config(b.dir + "/other"), true);
    sink.slow = b.box.enqueue(another(1)).delivery_id;
    b.box.enqueue(another(2));
    const auto done = b.box.dispatch(sink);
    CHECK_EQ(done.size(), size_t(2));
    CHECK(std::all_of(done.begin(), done.end(), [](const auto& state) { return state.acknowledged.has_value(); }));
}

TEST(a_destination_is_believed_only_when_it_shows_the_exact_result) {
    struct Forged : DirectoryDeliverySink {
        using DirectoryDeliverySink::DirectoryDeliverySink;
        std::function<void(DeliveryAck&)> change;
        bool forgets = false;
        std::optional<DeliveryAck> lookup(const std::string& id, const DeliveryLimit& limit) override { return forgets ? std::nullopt : DirectoryDeliverySink::lookup(id, limit); }
        DeliveryAck write(const DeliveryItem& item, const DeliveryLimit& limit) override {
            auto ack = DirectoryDeliverySink::write(item, limit);
            if (change) change(ack);
            return ack;
        }
    };
    const DeliveryItem item{{"owned_archive", "fixture-1"}, harvest()};
    const std::vector<std::function<void(DeliveryAck&)>> changes{[](auto& a) { a.delivery_id = std::string(64, '0'); }, [](auto& a) { a.payload_sha256 = std::string(64, '0'); },
                                                                 [](auto& a) { a.payload_bytes = 1; }};
    for (const auto& change : changes) {
        Forged sink(store_config(temp_dir() + "/store"), true);
        sink.change = change;
        CHECK(says(refusal([&] { sink.deliver(item, DeliveryLimit(5)); }), "another result"));
    }
    Bench b;
    Forged forgets(store_config(b.dir + "/other"), true);
    forgets.forgets = true;
    b.box.enqueue(harvest());
    CHECK_EQ(b.box.dispatch(forgets).front().last_failure, std::string("refused"));
}

TEST(limits_and_the_named_target_are_kept) {
    Bench b("max_items = 1");
    b.box.enqueue(another(1));
    CHECK(says(refusal([&] { b.box.enqueue(another(2)); }), "queue is full"));
    CHECK_EQ(b.box.enqueue(another(1)).status, std::string("pending"));
    Bench small("max_item_bytes = 3000");
    CHECK(says(refusal([&] { small.box.enqueue(harvest()); }), "max_item_bytes=3000"));
    const auto elsewhere = replace_all(kTarget, "fixture-1", "fixture-2");
    DirectoryDeliverySink other(store_config(b.dir + "/elsewhere", elsewhere), true);
    CHECK(says(refusal([&] { b.box.dispatch(other); }), "not the one this queue was made for"));
    CHECK(says(refusal([&] { DirectoryDeliverySink(store_config(b.dir + "/store", elsewhere)); }), "another target"));
    CHECK(says(refusal([&] { DeliveryOutbox(outbox_config(b.dir + "/queue", "max_item_bytes = 10")); }), "more than its settings allow"));
    DirectoryDeliverySink full(store_config(b.dir + "/full", kTarget, 1), true);
    const DeliveryLimit limit(5);
    full.deliver({full.target(), another(1)}, limit);
    CHECK(says(refusal([&] { full.deliver({full.target(), another(2)}, limit); }), "store is full"));
    CHECK(says(refusal([&] { outbox_config("/"); }), "directory"));
    CHECK(says(refusal([&] { outbox_config("/x", "claim_seconds = 5.0"); }), "claim_seconds"));
    CHECK(says(refusal([&] { outbox_config("/x", "max_claims_per_dispatch = 101"); }), "max_claims_per_dispatch"));
    CHECK(says(refusal([&] { outbox_config("/x", "retry_delay_seconds = nan"); }), "finite"));
    CHECK(says(refusal([&] { read_outbox(toml_to_json("max_retries = 1\n" + outbox_text("/x")), "outbox"); }), "outbox.max_retries"));
}

TEST(private_storage_refuses_links_open_modes_and_a_swapped_directory) {
    const auto dir = temp_dir();
    PrivateDatabase db(dir + "/one", "own.sqlite", 1, true);
    db.script("CREATE TABLE t(v)");
    CHECK_THROWS(db.transaction([&] { db.script("INSERT INTO t VALUES(1)"); throw std::runtime_error("no"); }));
    auto count = db.query("SELECT COUNT(*) FROM t");
    count.step();
    CHECK_EQ(count.number(0), 0);
    PrivateDatabase second(dir + "/one", "own.sqlite", 1, false);
    CHECK_THROWS(db.alone([&] { second.alone([] {}); }));
    const auto refuses = [&](const std::string& at, const std::string& why) { return says(refusal([&] { PrivateDatabase(at, "own.sqlite", 1, false); }), why); };
    std::filesystem::create_directory_symlink(dir + "/one", dir + "/link");
    CHECK(refuses(dir + "/link", "symlink"));
    ::chmod((dir + "/one").c_str(), 0750);
    CHECK(refuses(dir + "/one", "other users"));
    ::chmod((dir + "/one").c_str(), 0700);
    ::link((dir + "/one/own.sqlite").c_str(), (dir + "/one/again").c_str());
    CHECK(refuses(dir + "/one", "second name"));
    ::unlink((dir + "/one/again").c_str());
    std::filesystem::rename(dir + "/one", dir + "/moved");
    ::mkdir((dir + "/one").c_str(), 0700);
    CHECK_THROWS(db.check());
}

TEST(removal_by_age_counts_from_the_acknowledgement_and_keeps_the_record) {
    Bench b;
    AwaySink away;
    const auto id = b.box.enqueue(harvest()).delivery_id;
    b.box.dispatch(away);
    b.now += 100;
    b.box.dispatch(b.store);
    CHECK(b.box.acknowledged(1, "", 10).empty());
    CHECK(says(refusal([&] { b.box.rotate_attempts(id); }), "only after the payload"));
    b.now += 9;
    CHECK(b.box.acknowledged(1, "", 10).empty());
    b.now += 1;
    CHECK_EQ(b.box.acknowledged(1, "", 10).size(), size_t(1));
    DeliveryWorker worker(worker_config("acknowledged_age_seconds = 10.0\nrotate_acknowledged_attempts = true\ncompact_after_pruned_items = 1\n"
                                        "compaction_minimum_free_bytes = 1\n", "2"), b.box, b.store);
    const auto before = std::filesystem::file_size(b.queue_file());
    worker.start();
    CHECK(eventually([&] { return worker.status().integer("cycles") > 1; }));
    worker.stop();
    CHECK_EQ(worker.status().integer("pruned_items"), 1);
    const auto state = b.box.state(id);
    CHECK(!state.payload_retained && state.attempts == 2);
    CHECK_EQ(rows(b.queue_file(), "SELECT COUNT(*) FROM attempts"), 1);
    CHECK_EQ(rows(b.queue_file(), "SELECT COUNT(*) FROM items"), 1);
    CHECK(std::filesystem::file_size(b.queue_file()) < before);
    CHECK(b.box.enqueue(harvest()) == state);
    CHECK(says(refusal([&] { b.box.compact(1LL << 62); }), "free disk space"));
    CHECK(says(refusal([] { worker_config("acknowledged_age_seconds = 1.0\n"); }), "worker.schema"));
    CHECK(says(refusal([] { worker_config("", "2"); }), "acknowledged_age_seconds"));
    CHECK(says(refusal([] { worker_config("acknowledged_age_seconds = 1.0\ncompact_after_pruned_items = 1\n", "2"); }), "go together"));
}

TEST(the_background_worker_sends_what_arrives_later_and_one_lost_copy_does_not_stop_the_rest) {
    struct MissingOne : DirectoryDeliverySink {
        using DirectoryDeliverySink::DirectoryDeliverySink;
        std::mutex mu;
        std::string missing;
        std::optional<DeliveryAck> lookup(const std::string& id, const DeliveryLimit& limit) override {
            std::lock_guard lock(mu);
            return id == missing ? std::nullopt : DirectoryDeliverySink::lookup(id, limit);
        }
    };
    Bench b;
    MissingOne sink(store_config(b.dir + "/other"), true);
    const auto first = b.box.enqueue(another(1)).delivery_id;
    b.box.dispatch(sink);
    sink.missing = first;
    DeliveryWorker worker(worker_config(), b.box, sink);
    worker.start();
    CHECK_THROWS(worker.start());
    const auto second = b.box.enqueue(another(2)).delivery_id;
    CHECK(eventually([&] { return worker.status().integer("pruned_items") == 1; }));
    CHECK(worker.status().integer("prune_refusals") >= 1);
    CHECK(b.box.state(first).payload_retained && !b.box.state(second).payload_retained);
    {
        std::lock_guard lock(sink.mu);
        sink.missing.clear();
    }
    worker.wake();
    CHECK(eventually([&] { return worker.status().integer("pruned_items") == 2; }));
    worker.stop();
    const auto status = worker.status();
    CHECK_EQ(status.str("phase"), std::string("stopped"));
    CHECK_EQ(status.find("queue")->integer("acknowledged"), 2);
    CHECK_EQ(status.find("queue")->integer("retained_payload_bytes"), 0);
}

TEST(a_worker_told_to_stop_gives_up_after_its_grace_and_a_broken_one_says_so) {
    Bench b;
    InterruptedSink sink(store_config(b.dir + "/other"), true);
    const auto id = b.box.enqueue(harvest()).delivery_id;
    DeliveryWorker worker(worker_config("", "1", "0.02"), b.box, sink);
    worker.start();
    CHECK(eventually([&] { return sink.writes == 1; }));
    worker.stop();
    CHECK_EQ(worker.status().str("phase"), std::string("stopped"));
    CHECK_EQ(b.box.state(id).last_failure, std::string("uncertain"));

    struct Broken : AwaySink {
        std::optional<DeliveryAck> lookup(const std::string&, const DeliveryLimit&) override { throw std::logic_error("secret detail"); }
    } broken;
    b.now += 11;
    DeliveryWorker failing(worker_config(), b.box, broken);
    failing.start();
    CHECK(eventually([&] { return !failing.running(); }));
    CHECK_EQ(failing.status().str("phase"), std::string("failed"));
    CHECK_EQ(failing.status().str("last_failure"), std::string("worker_failed"));
    CHECK(!says(json::dump(failing.status()), "secret"));
}

TEST(remote_delivery_reads_the_destinations_answer_as_the_python_version_does) {
    ::setenv("GHN_TEST_DELIVERY", "fixture-owner", 1);
    const DeliveryItem item{{"owned_archive", "fixture-1"}, harvest()};
    const auto ack = DeliveryAck::of(item).bytes();
    FakeWire wire;
    bool held = false;
    wire.answer = [&](const auto& call) {
        if (call.request.method == "PUT") held = true;
        return held ? FakeWire::json(ack) : FakeWire::json("{}", 404);
    };
    RemoteDeliverySink sink(remote_config("http://127.0.0.1:9/deliveries/"), wire);
    CHECK_EQ(sink.deliver(item, DeliveryLimit(5)).delivery_id, kHarvestId);
    CHECK_EQ(wire.calls.size(), size_t(3));
    CHECK_EQ(wire.calls[1].policy.endpoint, "http://127.0.0.1:9/deliveries/" + kHarvestId);
    CHECK_EQ(wire.calls[1].request.body, item.bytes());
    const auto fails = [&](ServiceResponse response) {
        wire.answer = [response](const auto&) { return response; };
        try { sink.lookup(kHarvestId, DeliveryLimit(5)); }
        catch (const DeliveryUnavailable&) { return std::string("unavailable"); }
        catch (const DeliveryRefused&) { return std::string("refused"); }
        return std::string();
    };
    for (const int status : {408, 429, 500, 503}) CHECK_EQ(fails(FakeWire::json(ack, status)), std::string("unavailable"));
    for (const int status : {201, 302, 401, 409}) CHECK_EQ(fails(FakeWire::json(ack, status)), std::string("refused"));
    CHECK_EQ(fails({200, ack, {{"content-type", "text/html"}}}), std::string("refused"));
    CHECK_EQ(fails(FakeWire::json(replace_all(ack, "fixture-1", "fixture-2"))), std::string("refused"));
    CHECK_EQ(fails(FakeWire::json(ack)), std::string());
    wire.answer = [](const auto&) -> ServiceResponse { throw ServiceError("no answer"); };
    CHECK_THROWS(sink.lookup(kHarvestId, DeliveryLimit(5)));

    ::unsetenv("GHN_TEST_DELIVERY");
    CHECK(says(refusal([&] { RemoteDeliverySink(remote_config("http://127.0.0.1:9/deliveries"), wire); }), "$GHN_TEST_DELIVERY"));
    CHECK(says(refusal([&] { remote_config("http://10.0.0.8/deliveries"); }), "not among approved_addresses"));
    CHECK(says(refusal([&] { remote_config("https://user@127.0.0.1/deliveries"); }), "user name"));
    auto raw = toml_to_json(read_file(kExamples + "remote-delivery.toml"));
    CHECK_EQ(read_remote_delivery(raw, "destination").service.timeout_seconds, 30.0);
    raw.set("approved_addresses", json::Array{"100.101.102.103"});
    CHECK(says(refusal([&] { read_remote_delivery(raw, "destination"); }), "not private"));
    raw.set("allow_shared_addresses", true);  // an overlay network such as Tailscale
    CHECK_EQ(refusal([&] { read_remote_delivery(raw, "destination"); }), std::string());
    raw.set("approved_addresses", json::Array{"203.0.113.9"});
    CHECK(says(refusal([&] { read_remote_delivery(raw, "destination"); }), "not private"));
}

TEST(a_result_crosses_to_another_collector_over_http_and_only_with_its_token) {
    ::setenv("GHN_TEST_DELIVERY", "fixture-owner", 1);
    Bench b;
    ListenerConfig listener;
    listener.credential_env = "GHN_TEST_DELIVERY";
    listener.max_request_bytes = 1000000;
    listener.max_header_bytes = 4096;
    listener.max_connections = 4;
    listener.request_timeout_seconds = 5;
    PrivateApi api(listener, [&](const ApiRequest& request, double) { return answer_delivery(b.store, request); });
    const auto endpoint = "http://127.0.0.1:" + std::to_string(api.port()) + "/deliveries";
    CurlServiceWire wire;
    RemoteDeliverySink remote(remote_config(endpoint), wire);
    const auto id = b.box.enqueue(harvest()).delivery_id;
    CHECK_EQ(b.box.dispatch(remote).front().status, std::string("acknowledged"));
    CHECK_EQ(b.store.result(id), harvest());
    CHECK(!b.box.prune(id, remote).payload_retained);
    // The receiving side checks the bytes itself.
    const DeliveryItem item{{"owned_archive", "fixture-1"}, another(1)};
    CHECK_EQ(answer_delivery(b.store, {"PUT", "/deliveries/" + kHarvestId, item.bytes()}).status, 409);
    CHECK_EQ(answer_delivery(b.store, {"PUT", "/deliveries/" + item.identity(), replace_all(item.bytes(), "fixture-1", "fixture-2")}).status, 409);
    CHECK_EQ(answer_delivery(b.store, {"GET", "/deliveries/" + item.identity(), ""}).status, 404);
    CHECK_EQ(answer_delivery(b.store, {"DELETE", "/deliveries/" + kHarvestId, ""}).status, 404);
    b.box.enqueue(another(2));
    ::setenv("GHN_TEST_DELIVERY", "someone-else", 1);
    CHECK_EQ(b.box.dispatch(remote).front().last_failure, std::string("refused"));
    ::unsetenv("GHN_TEST_DELIVERY");
}

TEST(the_delivery_program_makes_its_stores_delivers_and_reports) {
    const auto dir = temp_dir();
    auto text = read_file(kExamples + "delivery-command.toml");
    text = replace_all(text, "/srv/ghimera/delivery/outbox-example", dir + "/queue");
    text = replace_all(text, "/srv/ghimera/delivery/destination-example", dir + "/store");
    text = replace_all(text, "status_seconds = 10.0", "status_seconds = 0.02");
    text = replace_all(text, "poll_seconds = 2.0", "poll_seconds = 0.02");
    write_file_atomic(dir + "/delivery.toml", text);
    std::atomic<bool> stop{false};
    const auto command = [&](std::vector<std::string> arguments, int expected = 0) {
        std::ostringstream out;
        arguments.insert(arguments.end(), {"--config", dir + "/delivery.toml"});
        CHECK_EQ(delivery_command(arguments, stop, out), expected);
        return out.str();
    };
    CHECK(says(command({"run"}, 2), "delivery_io_failed"));  // nothing is made unless asked
    command({"create"});
    command({"create"});
    const auto id = json::parse(command({"enqueue", kFixtures + "/harvest.json"})).str("delivery_id");
    std::string reported;
    std::thread running([&] { reported = command({"run"}); });
    CHECK(eventually([&] { return says(command({"status", id}), "\"status\":\"acknowledged\""); }));
    stop = true;
    running.join();
    const auto lines = split(reported, '\n');
    CHECK(says(lines.front(), "\"phase\":\"running\""));
    CHECK(says(lines[lines.size() - 2], "\"phase\":\"stopped\""));
    CHECK(says(lines[lines.size() - 2], "\"acknowledged_items\":1"));
    CHECK_EQ(command({"result", id}), harvest() + "\n");
    CHECK_EQ(json::parse(command({"status"})).integer("acknowledged"), 1);
    CHECK(says(command({"run", "--unknown"}, 2), "delivery_arguments_invalid"));
    std::ostringstream out;
    CHECK_EQ(delivery_command({"status", "--config", dir + "/delivery.toml", "--max-config-bytes", "10"}, stop, out), 2);
    CHECK(says(out.str(), "over 10 bytes"));
}

TEST(the_collectors_own_files_cross_through_the_queue_and_come_out_the_same) {
    const auto dir = temp_dir();
    State state(dir + "/state", true);
    Decisions decisions;
    decisions.load_file(kFixtures + "/decisions.toml");
    const auto config = outbox_config(dir + "/queue", "max_claims_per_dispatch = 5");
    DeliveryOutbox box(config, true);
    QueueStore queue(config, false);
    DirectoryStore plain(dir + "/plain");
    const double now = parse_instant("2026-12-09T10:00:00Z").value();
    SinkConfig settings;
    const auto write = [&](ObjectStore& store, State& at) { return FeedSink(settings, store, at, decisions).write("forum_web", {item_n(1), item_n(2)}, {}, now); };
    State other(dir + "/state2", true);
    const auto key = write(queue, state).find("keys")->as_array()[0].str("key");
    CHECK_EQ(write(plain, other).find("keys")->as_array()[0].str("key"), key);
    CHECK_EQ(box.summary().pending, 1);
    DirectoryDeliverySink store(store_config(dir + "/store"), true);
    const auto id = box.dispatch(store).front().delivery_id;
    box.prune(id, store);
    CHECK_EQ(write(queue, state).find("keys")->as_array()[0].str("key"), key);  // delivered before: proved by its record
    CHECK_EQ(box.summary().items, 1);
    box.enqueue(harvest());
    box.dispatch(store);
    write_file_atomic(dir + "/delivery.toml", "schema = \"ghimera.delivery-command/1\"\nstatus_seconds = 1.0\n[outbox]\n" + replace_all(outbox_text(dir + "/queue"), "[target]", "[outbox.target]") +
                      "[destination]\nschema = \"ghimera.directory-delivery/1\"\ndirectory = \"" + dir + "/store\"\nmax_items = 100\nmax_item_bytes = 1000000\nmax_total_item_bytes = 10000000\n"
                      "database_timeout_seconds = 2.0\n" + replace_all(kTarget, "[target]", "[destination.target]") +
                      "[worker]\nschema = \"ghimera.delivery-worker/1\"\npoll_seconds = 1.0\nshutdown_grace_seconds = 1.0\nretention = \"keep\"\nmax_prunes_per_cycle = 1\n");
    std::atomic<bool> stop{false};
    std::ostringstream out;
    CHECK_EQ(delivery_command({"unpack", "--config", dir + "/delivery.toml", "--out", dir + "/unpacked"}, stop, out), 0);
    CHECK_EQ(out.str(), std::string("{\"written\":1,\"already_there\":0,\"not_files\":1,\"conflicts\":0,\"refused\":0}\n"));
    CHECK_EQ(read_file(dir + "/unpacked/" + key), read_file(dir + "/plain/" + key));
    const auto escaping = "{\"schema\":\"ghimera.feed-object/1\",\"key\":\"../x\",\"content_type\":\"\",\"sha256\":\"" + sha256_hex("x") + "\",\"body_base64\":\"eA==\"}";
    store.deliver({store.target(), escaping}, DeliveryLimit(5));
    CHECK_EQ(delivery_command({"unpack", "--config", dir + "/delivery.toml", "--out", dir + "/unpacked"}, stop, out), 1);
    CHECK(QueueStore(config, true).live());
}
