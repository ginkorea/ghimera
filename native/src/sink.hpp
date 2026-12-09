// The feed sink (plan §2e, the collector kit's writer moved into Ghimera): every item checked
// against the one format and the terms decision it names, the US-persons hold, selection before
// storage, (item_id, version) dedup, a daily cap per (source, collector), gzip JSON Lines written
// create-only and read back by sha256 before the receipt says "written". No shipper.
#pragma once
#include <memory>
#include <string>
#include <vector>

#include "json.hpp"
#include "policy.hpp"
#include "runner.hpp"
#include "state.hpp"

namespace ghn {

class ObjectStore {
public:
    virtual ~ObjectStore() = default;
    // Create-only. Returns false when the key already exists (the read-back decides).
    virtual bool put_new(const std::string& key, const std::string& payload, const std::string& content_type) = 0;
    virtual std::string read(const std::string& key) = 0;  // throws when absent
    virtual bool live() const = 0;
    virtual std::string describe() const = 0;
};

class DirectoryStore : public ObjectStore {
public:
    explicit DirectoryStore(std::string root);
    bool put_new(const std::string& key, const std::string& payload, const std::string& content_type) override;
    std::string read(const std::string& key) override;
    bool live() const override { return false; }
    std::string describe() const override { return "dir:" + root_; }

private:
    std::string root_;
};

// S3 over libcurl's SigV4: PUT with If-None-Match: * (412 = exists), GET for the read-back.
// Credentials from the environment or AWS_SHARED_CREDENTIALS_FILE; never printed.
class S3Store : public ObjectStore {
public:
    S3Store(std::string bucket, std::string region, std::string endpoint = "");
    bool put_new(const std::string& key, const std::string& payload, const std::string& content_type) override;
    std::string read(const std::string& key) override;
    bool live() const override { return true; }
    std::string describe() const override { return "s3://" + bucket_; }

private:
    std::string object_url(const std::string& key) const;
    std::string bucket_, region_, endpoint_;
    std::string access_, secret_, token_;
};

struct SinkConfig {
    std::string collector = "ghimera-native";
    std::string prefix = "platform-curated/external/";
    int daily_cap = 20000;           // items per UTC day per (source, collector)
    int batch_max_items = 2000;
    std::string uspi_ruling;         // names d-uspi-90-day-hash to let a held source be written
    bool raw_store = false;          // keep original bytes, create-only, by digest
    std::vector<std::string> languages;  // selection: primary subtags admitted (empty = all)
    std::vector<std::string> keywords;   // selection: case-folded substrings of title or text
    std::string state_dir;           // receipts are appended under <state_dir>/receipts/
};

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

private:
    void check(const std::string& source, const json::Value& item, size_t index) const;
    bool admits(const json::Value& item) const;
    json::Value put_batch(const std::string& source, const std::vector<json::Value>& batch, const std::string& day_path);
    SinkConfig config_;
    ObjectStore& store_;
    State& state_;
    const Decisions& decisions_;
};

// The headers of a create-only PUT (If-None-Match: * makes S3 answer 412 when the key exists).
std::vector<std::string> s3_put_headers(const std::string& payload, const std::string& content_type, const std::string& token);

std::string batch_key(const std::string& prefix, const std::string& source, const std::string& day_path,
                      const std::string& collector, const std::string& batch);

}  // namespace ghn
