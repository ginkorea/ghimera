#pragma once

#include <filesystem>
#include <functional>
#include <vector>

#include "json.hpp"
#include "private_store.hpp"

namespace ghn::ops {

// A private, independently retained handover directory. The point and its
// disposition are immutable. Holding this object excludes a simultaneous
// revocation, publication or release at the same location.
class RecoveryWitness {
public:
    using Path = std::filesystem::path;
    explicit RecoveryWitness(const Path& directory, const std::string& expected = {});

    void separate(const Path& root) const;
    void source(const Path& root);
    bool marker(const Path& file) const;
    void issue(json::Value& report, const std::string& review, const std::function<std::string()>& verify);
    json::Value status() const;
    json::Value revoke(bool apply);

    bool matches(const std::string& snapshot) const;
    bool claimed() const { return !decision_.is_null(); }
    Path resume(const Path& target, const std::string& token) const;
    void publish(const Path& stage, const Path& target, const std::string& token);

private:
    void check_location() const;
    void save();
    void check_markers() const;
    void decide(const json::Value& decision);

    Path directory_, root_;
    Descriptor lock_;
    std::vector<Path> markers_;
    json::Value point_, decision_;
    std::string id_, wire_;
    bool sealed_ = false, confirmed_ = false;
};

}  // namespace ghn::ops
