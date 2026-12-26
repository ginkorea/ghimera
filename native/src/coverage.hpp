#pragma once

#include <map>
#include <mutex>
#include <string>

#include "json.hpp"

namespace ghn {

// A bounded observation log. Keys are digests of addresses, never the addresses themselves.
class Coverage {
public:
    void lead(const std::string& url, const std::string& parent, const std::string& digest);
    void mark(const std::string& url, const std::string& stage);
    void refuse(const std::string& url, const std::string& code);
    void extracted(const std::string& url, const std::string& digest, const std::string& identity, long long version,
                   bool verified = false);
    void schedule(const std::string& url, double due, double now);
    void frontier(const std::string& site, size_t pending, double oldest, double now, long long checkpoint);
    void merge(const json::Value& report);
    json::Value report(bool interrupted = false) const;

private:
    json::Value* entry(const std::string& key);
    void append(json::Value& row, const char* key, const json::Value& value);

    mutable std::mutex mutex_;
    std::map<std::string, json::Value> rows_;
    json::Value frontiers_ = json::Value::object();
    bool truncated_ = false;
};

std::string record_proof(const std::string& identity_digest, long long version, const std::string& source_digest);
json::Value collection_coverage(const json::Value& run);
json::Value research_coverage(const json::Value& result, bool queued);
void merge_coverage(json::Value& current, const json::Value& earlier);

}  // namespace ghn
