#pragma once
#include "json.hpp"
#include <filesystem>
#include <map>
#include <set>

namespace ghn::ops {
class Bundle {
public:
    explicit Bundle(std::filesystem::path root) : root_(std::move(root)) {}
    void validate_layout() const;
    static std::filesystem::path destination(const std::filesystem::path& store);
    void item(const json::Value&);
    void expect_return(const std::string& run, const json::Value& receipt);
    void partial(const std::string&, const json::Value&);
    size_t active_transfers() const { return protected_.size(); }
    void file(const std::filesystem::path&, const std::string& digest, long long size, long long blocks, int fd);
    void capacity(json::Value& report, const json::Value& earlier = {}, double interval = 0) const;
    void verify_required(const Bundle&) const;
    void report(json::Value&) const;
    void reclaim(json::Value&, bool apply) const;

private:
    bool verify_research(const std::filesystem::path& path) const;
    void raw_link(const std::filesystem::path& directory, const json::Value& row);
    std::filesystem::path root_, last_raw_;
    long long checked_raw_ = 0;
    std::map<std::string, long long> expected_, objects_;
    struct Store {
        long long logical = 0, allocated = 0, files = 0;
    };
    std::map<std::string, Store> stores_;
    std::map<std::string, std::string> returns_;
    std::map<std::string, std::pair<std::string, long long>> transfers_;
    std::set<std::string> protected_;
    long long records_ = 0;
};
}  // namespace ghn::ops
