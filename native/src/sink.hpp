// The feed sink (plan §2e, the collector kit's writer moved into Ghimera): every item checked
// against the one format and the terms decision it names, the US-persons hold, selection before
// storage, (item_id, version) dedup, a daily cap per (source, collector), gzip JSON Lines written
// create-only and read back by sha256 before the receipt says "written". No shipper.
#pragma once
#include <cstdio>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "json.hpp"
#include "policy.hpp"
#include "runner.hpp"
#include "state.hpp"
#include "names.hpp"

namespace ghn {

namespace publication { struct Policy; }
class DurableLinks;

class ObjectStore {
public:
    virtual ~ObjectStore() = default;
    // Create-only. Returns false when the key already exists (the read-back decides).
    virtual bool put_new(const std::string& key, const std::string& payload, const std::string& content_type) = 0;
    virtual std::string read(const std::string& key) = 0;  // throws when absent
    virtual bool put_new_file(const std::string& key, std::FILE* data, uint64_t bytes,
                              const std::string& digest, const std::string& content_type);
    virtual std::string read_sha256(const std::string& key, uint64_t bytes);
    virtual bool live() const = 0;
    virtual std::string describe() const = 0;
    virtual std::string identity() const { return describe(); }
};

class DirectoryStore : public ObjectStore {
public:
    explicit DirectoryStore(std::string root);
    void stage_original(DurableLinks& group, const std::string& key, const std::string& bytes);
    bool put_new(const std::string& key, const std::string& payload, const std::string& content_type) override;
    bool put_new_file(const std::string& key, std::FILE* data, uint64_t bytes, const std::string& digest,
                      const std::string& content_type) override;
    std::string read_sha256(const std::string& key, uint64_t bytes) override;
    std::string read(const std::string& key) override;
    bool live() const override { return false; }
    std::string describe() const override { return "dir:" + root_; }

private:
    std::string output_path(const std::string& key);
    std::string root_;
};

// S3 over libcurl's SigV4: PUT with If-None-Match: * (412 = exists), GET for the read-back.
// Credentials from the environment or AWS_SHARED_CREDENTIALS_FILE; never printed.
class S3Store : public ObjectStore {
public:
    S3Store(std::string bucket, std::string region, std::string endpoint = "");
    bool put_new(const std::string& key, const std::string& payload, const std::string& content_type) override;
    bool put_new_file(const std::string& key, std::FILE* data, uint64_t bytes, const std::string& digest,
                      const std::string& content_type) override;
    std::string read_sha256(const std::string& key, uint64_t bytes) override;
    std::string read(const std::string& key) override;
    std::string read_bounded(const std::string& key, uint64_t max_bytes);
    // An archive or scheduled batch can end before an individual transfer timeout.
    void cancel_when(std::function<bool()> interrupted) { interrupted_ = std::move(interrupted); }
    // A missing key is distinct from an inaccessible destination or damaged content.
    std::optional<std::string> probe_sha256(const std::string& key, uint64_t bytes);
    bool live() const override { return true; }
    std::string describe() const override { return "s3://" + bucket_; }
    std::string identity() const override;

private:
    bool put(const std::string& key, const std::string& digest, const std::string& content_type,
             uint64_t bytes, const char* payload, std::FILE* file);
    bool read_into(const std::string& key, size_t (*write)(char*, size_t, size_t, void*), void* data,
                   bool allow_missing = false);
    std::string object_url(const std::string& key) const;
    std::string bucket_, region_, endpoint_;
    std::string access_, secret_, token_;
    std::function<bool()> interrupted_;
};

struct SinkConfig {
    std::string collector = "ghimera-native";
    std::string prefix = names().prefix;
    std::string quota_scope;
    std::string stream_watch;
    std::string outbox_shard;  // queue partition when a collection shares a delivery allowance
    int daily_cap = 20000;           // items per UTC day per (source, collector)
    std::optional<int> video_comment_daily_cap;
    int batch_max_items = 2000;
    std::string person_ruling;         // what the operator decided on sources that hold posts by private persons
    bool raw_store = false;          // keep original bytes, create-only, by digest
    bool board_origin_spool = false;   // keep originals only for BBS rows with protected origin evidence
    bool mission_evidence = false;   // record the origins represented in acknowledged private items
    std::vector<std::string> languages;  // selection: primary subtags admitted (empty = all)
    std::vector<std::string> keywords;   // selection: case-folded substrings of title or text
    std::string state_dir;           // receipts are appended under <state_dir>/receipts/
    std::string standing_run_id;
    bool shared_standing_queue = false;
    // The decisions an item is checked against, by the watch and run that read it; the sink's own when unset.
    std::function<std::shared_ptr<const Decisions>(const std::string& watch, const std::string& run)> decisions_of;
    std::string receipt_site_id;
    const publication::Policy* publication = nullptr;
    std::string publication_pin;
};

inline std::string standing_delivery_receipts(const std::string& run_id) {
    return "standing-delivery-receipts:" + run_id;
}

class SinkRefused : public std::runtime_error {
public:
    SinkRefused(std::string code, const std::string& detail) : std::runtime_error(code + ": " + detail), code_(std::move(code)) {}
    const std::string& code() const { return code_; }

private:
    std::string code_;
};

class FeedSink {
public:
    FeedSink(SinkConfig config, ObjectStore& store, State& state, const Decisions& decisions);
    // Stores what the checks and the selection admit, up to today's cap. Returns the receipt.
    json::Value write(const std::string& source, std::vector<json::Value> items, const std::vector<RawBody>& raw, double now);

    void stage(const std::string& source, const json::Value& first, const json::Array& rest, const RawBody& raw);
    json::Value drain_one(const std::string& source, double now, const json::Value* acquisition = nullptr);
    bool pending(const std::string& source);
    int delivery_room(const std::string& source, double now) const;
    int comment_delivery_room(const std::string& source, double now) const;
    void check_source(const std::string& source) const;
    // The watch and run that every item of the last batch of a shared queue came from, or empty names.
    const std::pair<std::string, std::string>& batch_owner() const { return batch_owner_; }

private:
    json::Value write_batch(const std::string& source, std::vector<json::Value> items,
                            const std::vector<RawBody>& raw, double now,
                            const std::vector<PendingDelivery>& pending = {}, bool comments = false);
    json::Value drain_queue(const std::string& source, double now, bool comments, const json::Value* acquisition);
    std::string destination(bool comments = false) const;
    std::string quota_counter(bool comments = false) const;
    int queue_room(const std::string& source, int cap, double now, bool comments) const;
    void check(const std::string& source, const json::Value& item, size_t index) const;
    bool admits(const json::Value& item) const;
    json::Value put_batch(const std::string& source, const std::vector<json::Value>& batch, const std::string& day_path);
    SinkConfig config_;
    ObjectStore& store_;
    bool partitioned_comments_ = false;
    std::pair<std::string, std::string> batch_owner_;
    State& state_;
    const Decisions& decisions_;
};

// The headers of a create-only PUT (If-None-Match: * makes S3 answer 412 when the key exists).
std::vector<std::string> s3_put_headers(const std::string& payload, const std::string& content_type, const std::string& token);

std::string batch_key(const std::string& prefix, const std::string& source, const std::string& day_path,
                      const std::string& collector, const std::string& batch);

}  // namespace ghn
