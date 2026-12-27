// Whole results kept in a durable queue and handed to one named destination: a private results store
// on this machine, or another machine over HTTP. Files, records and digests are the Python version's.
// Delivery is at least once: a claim whose outcome is unknown expires, and the destination is read
// before it is written, so a copy that arrived is acknowledged and never written twice.
#pragma once
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <functional>
#include <iosfwd>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#include "private_api.hpp"
#include "private_store.hpp"
#include "service.hpp"
#include "sink.hpp"
#include "strict.hpp"

namespace ghn {

struct DeliveryUnavailable : std::runtime_error {  // no answer, or one that asks to come back later
    using std::runtime_error::runtime_error;
};
struct DeliveryRefused : std::runtime_error {  // the same try would fail the same way
    using std::runtime_error::runtime_error;
};
struct DeliveryStopped : std::runtime_error {  // told to stop mid-delivery: the outcome is not known
    DeliveryStopped() : std::runtime_error("delivery stopped") {}
};

struct DeliveryTarget {
    std::string id, revision;
    std::string bytes() const;
    bool operator==(const DeliveryTarget&) const = default;
};

struct DeliveryItem {
    DeliveryTarget target;
    std::string payload;  // one result, as compact JSON, byte for byte
    std::string bytes() const;
    std::string identity() const;
    static DeliveryItem parse(const std::string& bytes);  // throws DeliveryRefused
};

struct DeliveryAck {
    std::string delivery_id, payload_sha256;
    DeliveryTarget target;
    long long payload_bytes = 0;
    std::string reference;
    std::string bytes() const;
    void binds(const DeliveryItem& item) const;  // throws DeliveryRefused
    static DeliveryAck of(const DeliveryItem& item);
    static DeliveryAck parse(const std::string& bytes);
    bool operator==(const DeliveryAck&) const = default;
};

struct DeliveryState {
    std::string delivery_id, status;  // pending | delivering | acknowledged
    long long attempts = 0;
    bool exhausted = false, payload_retained = false;
    std::string last_failure;  // "" | unavailable | refused | uncertain
    std::optional<DeliveryAck> acknowledged;
    json::Value value() const;
    bool operator==(const DeliveryState&) const = default;
};

struct DeliveryQueue {
    long long items = 0, pending = 0, delivering = 0, acknowledged = 0, exhausted = 0, retained_payload_bytes = 0;
    json::Value value() const;
};

// A result as a file may hold it, spacing removed and nothing else changed. Refuses anything but the
// result formats a queue carries.
std::string delivery_payload(const std::string& text);

struct DeliveryStoreConfig {
    std::string directory;
    DeliveryTarget target;
    long long max_items = 0, max_item_bytes = 0, max_total_item_bytes = 0;
    double database_timeout_seconds = 0;
};

struct DirectoryDeliveryConfig : DeliveryStoreConfig {
    json::Value canonical;
};

struct DeliveryOutboxConfig : DeliveryStoreConfig {
    long long max_ack_bytes = 0, max_attempt_records = 0, max_attempts = 0, max_claims_per_dispatch = 0, dispatch_concurrency = 0;
    double delivery_timeout_seconds = 0, claim_seconds = 0, retry_delay_seconds = 0;
    std::string digest;
};

struct RemoteDeliveryConfig {
    DeliveryTarget target;
    ServicePolicy service;
};

struct DeliveryWorkerConfig {
    double poll_seconds = 0, shutdown_grace_seconds = 0;
    bool prune = false, rotate_attempts = false;
    long long max_prunes_per_cycle = 0, compact_after = 0, compact_free_bytes = 0;  // compact_after 0: never
    std::optional<double> acknowledged_age_seconds;
    std::string digest;
};

struct DeliveryCommandConfig {
    DeliveryOutboxConfig outbox;
    std::optional<DirectoryDeliveryConfig> directory;
    std::optional<RemoteDeliveryConfig> remote;
    DeliveryWorkerConfig worker;
    double status_seconds = 0;
};

DeliveryOutboxConfig read_outbox(const json::Value& raw, const std::string& where);
DirectoryDeliveryConfig read_directory_delivery(const json::Value& raw, const std::string& where);
RemoteDeliveryConfig read_remote_delivery(const json::Value& raw, const std::string& where);
DeliveryWorkerConfig read_delivery_worker(const json::Value& raw, const std::string& where);
DeliveryCommandConfig read_delivery_command(const json::Value& raw);
DeliveryCommandConfig load_delivery_file(const std::string& path, long long max_bytes = 65536);

// How long one delivery may still take, and whether its owner has given up on it.
class DeliveryLimit {
public:
    explicit DeliveryLimit(double seconds, const std::atomic<bool>* stopped = nullptr);
    double left() const;  // throws DeliveryStopped or DeliveryUnavailable
    bool stopped() const { return stopped_ && stopped_->load(); }

private:
    std::chrono::steady_clock::time_point end_;
    const std::atomic<bool>* stopped_;
};

class DeliverySink {
public:
    virtual ~DeliverySink() = default;
    virtual const DeliveryTarget& target() const = 0;
    // Only what is durable there; a copy still on its way is not an answer.
    virtual std::optional<DeliveryAck> lookup(const std::string& delivery_id, const DeliveryLimit& limit) = 0;
    virtual DeliveryAck write(const DeliveryItem& item, const DeliveryLimit& limit) = 0;
    // Reads, writes when absent, and reads back. Every destination goes through this one.
    DeliveryAck deliver(const DeliveryItem& item, const DeliveryLimit& limit);
};

class DirectoryDeliverySink : public DeliverySink {
public:
    explicit DirectoryDeliverySink(DirectoryDeliveryConfig config, bool create = false);
    const DeliveryTarget& target() const override { return config_.target; }
    const DirectoryDeliveryConfig& config() const { return config_; }
    std::optional<DeliveryAck> lookup(const std::string& delivery_id, const DeliveryLimit& limit) override;
    DeliveryAck write(const DeliveryItem& item, const DeliveryLimit& limit) override;
    std::string result(const std::string& delivery_id);
    void each(const std::function<void(const DeliveryItem&)>& visit);

private:
    std::unique_ptr<PrivateDatabase> open(bool create = false) const;
    std::optional<DeliveryItem> read(PrivateDatabase& db, const std::string& delivery_id) const;
    DirectoryDeliveryConfig config_;
};

// The receiving side of a RemoteDeliverySink: GET and PUT /deliveries/<delivery id>.
ApiReply answer_delivery(DirectoryDeliverySink& store, const ApiRequest& request);

// GET and PUT <endpoint>/<delivery id>, both answered with the same acknowledgement.
class RemoteDeliverySink : public DeliverySink {
public:
    RemoteDeliverySink(RemoteDeliveryConfig config, ServiceWire& wire);  // refuses a credential that is not set
    const DeliveryTarget& target() const override { return config_.target; }
    std::optional<DeliveryAck> lookup(const std::string& delivery_id, const DeliveryLimit& limit) override;
    DeliveryAck write(const DeliveryItem& item, const DeliveryLimit& limit) override;

private:
    std::optional<DeliveryAck> call(const std::string& delivery_id, const std::string& body, const DeliveryLimit& limit);
    RemoteDeliveryConfig config_;
    ServiceWire& wire_;
};

// Any number of processes may put in and send at once: the claims are in the database.
class DeliveryOutbox {
public:
    explicit DeliveryOutbox(DeliveryOutboxConfig config, bool create = false, std::function<double()> clock = now_seconds);
    const DeliveryOutboxConfig& config() const { return config_; }

    DeliveryState enqueue(const std::string& payload, long long max_backlog = 0);  // the same result again changes nothing
    DeliveryState state(const std::string& delivery_id);
    std::string result(const std::string& delivery_id);
    DeliveryQueue summary();
    DeliveryState reconcile(const std::string& id, DeliverySink& sink);
    std::vector<DeliveryState> dispatch(DeliverySink& sink, const std::atomic<bool>* stopped = nullptr);
    std::vector<std::string> acknowledged(long long limit, const std::string& after = "", std::optional<double> minimum_age_seconds = {});
    // Drops the payload once the destination, asked again, still holds it. The record of it stays.
    DeliveryState prune(const std::string& delivery_id, DeliverySink& sink, const std::atomic<bool>* stopped = nullptr);
    int rotate_attempts(const std::string& delivery_id);  // keeps the last try of a dropped payload
    void compact(long long minimum_free_bytes);
    void accepts(const DeliverySink& sink) const;  // throws DeliveryRefused

private:
    std::unique_ptr<PrivateDatabase> open(bool create = false) const;
    std::string identity(PrivateDatabase& db) const;
    DeliveryItem item(PrivateDatabase& db, const std::string& delivery_id) const;
    DeliveryState state(PrivateDatabase& db, const std::string& delivery_id) const;
    std::optional<std::pair<DeliveryItem, std::string>> claim();
    DeliveryState finish(const std::string& delivery_id, const std::string& token, const DeliveryAck* ack, const std::string& failure);
    double now() const;
    DeliveryOutboxConfig config_;
    std::function<double()> clock_;
    std::string identity_;
};

class DeliveryWorker {
public:
    DeliveryWorker(DeliveryWorkerConfig config, DeliveryOutbox& outbox, DeliverySink& sink);
    ~DeliveryWorker();
    void start();
    void wake();          // something was put in: do not wait for the next poll
    void request_stop();  // finish the cycle under way
    void stop();          // the same, for shutdown_grace_seconds; then what is under way is left uncertain
    bool running() const;
    json::Value status() const;

private:
    void run();
    void deliver();
    void prune();
    DeliveryWorkerConfig config_;
    DeliveryOutbox& outbox_;
    DeliverySink& sink_;
    std::thread thread_;
    mutable std::mutex mu_;
    std::condition_variable changed_;
    std::atomic<bool> abandon_{false};
    bool stop_ = false, wake_ = false;
    std::string phase_ = "stopped", last_failure_, cursor_;
    long long cycles_ = 0, acknowledged_ = 0, failed_ = 0, pruned_ = 0, refused_ = 0, since_compaction_ = 0;
    std::optional<DeliveryQueue> queue_;
};

// The collector's own files as queue entries (--delivery-queue): each batch or original becomes one
// ghimera.feed-object/1 result, and the delivery program takes it from there.
class QueueStore : public ObjectStore {
public:
    QueueStore(DeliveryOutboxConfig config, bool leaves_machine);
    void backlog_limit(std::function<long long()> limit) { limit_ = std::move(limit); }
    json::Value status();
    bool put_new(const std::string& key, const std::string& payload, const std::string& content_type) override;
    bool put_new_file(const std::string& key, std::FILE* data, uint64_t bytes, const std::string& digest,
                      const std::string& content_type) override;
    std::string read(const std::string& key) override;
    std::string read_sha256(const std::string& key, uint64_t bytes) override;
    bool live() const override { return leaves_machine_; }
    std::string describe() const override;

private:
    struct Entry {
        std::string delivery_id, dropped_payload;
        int unread = 0;  // each writer reads its own copy back, once
    };
    DeliveryOutbox outbox_;
    bool leaves_machine_;
    std::function<long long()> limit_;
    std::chrono::steady_clock::time_point refresh_{};
    DeliveryQueue queue_;
    std::mutex mu_;
    std::map<std::string, Entry> entries_;
};

int delivery_command(const std::vector<std::string>& arguments, const std::atomic<bool>& stop, std::ostream& out);

}  // namespace ghn
