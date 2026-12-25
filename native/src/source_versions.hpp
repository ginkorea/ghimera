// Every version of chosen addresses, as the site sent it, in one owner-only file on this machine: a
// chain in which each version names the one before it. Nothing here deletes; a full store refuses the
// next version, and with it the page. The file is the Python version's (ghimera.source-refresh/1).
#pragma once
#include <functional>
#include <iosfwd>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <vector>

#include "fetch.hpp"
#include "json.hpp"

namespace ghn {

class PrivateDatabase;

class SourceVersions {
public:
    // A file with a [source_refresh] table, as in a Python recipe.
    explicit SourceVersions(const std::string& path, std::function<double()> now = {});
    explicit SourceVersions(const json::Value& table, std::function<double()> now = {});
    ~SourceVersions();

    bool wants(const std::string& url) const;
    // Whether the newest answer to `asked_as` is kept, so that asking only for changes loses nothing.
    bool holds(const std::string& url, const std::string& route, const std::string& asked_as) const;
    // The newest version of `asked_as` (a SourceRefreshRecord) that may be asked about with its ETag or date, or null.
    json::Value latest(const std::string& url, const std::string& route, const std::string& asked_as) const;
    json::Value use_of(const json::Value& record) const;  // SourceRefreshUse: the site said just now that this version still holds
    // Keeps what the address answered to `asked_as` when it differs from the version before. An answer that is
    // not to be reused leaves a mark without content. Throws when it can't be kept.
    void keep(const std::string& url, const std::string& route, const std::string& asked_as, const Response& response);
    // Checks the whole chain, every original included, and gives its records.
    std::vector<json::Value> versions() const;

private:
    struct Head {
        long long count = 0, bytes = 0;
        std::string id;
        double captured = 0;
    };
    Head check(PrivateDatabase& db) const;
    json::Value newest(const std::string& url, const std::string& route, const std::string& asked_as) const;
    std::unique_ptr<PrivateDatabase> open(bool create) const;
    json::Value policy_;
    std::string identity_;
    std::function<double()> now_;
    mutable std::mutex mu_;
};

std::string source_refresh_identity(json::Value policy);  // the digest of a SourceRefreshConfig without its place on this machine
const std::set<std::string>& kept_header_names();  // the headers that are kept with a page

// `ghimera-native source-versions --config FILE [--url URL] [--save DIR]`
int source_versions_command(const std::vector<std::string>& arguments, std::ostream& out);

}  // namespace ghn
