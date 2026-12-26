// A page's scripts, run in a Chromium that this program starts and that has no network of its own:
// bubblewrap gives it an empty network and process namespace, and every script, style and data file it
// asks for is fetched here, under the site's own rules, or refused. Chromium is a separate program;
// it is spoken to over a pipe. It is not disguised: it says that it is headless and automated.
#pragma once
#include <functional>
#include <memory>
#include <optional>
#include <semaphore>
#include <string>
#include <mutex>

#include "fetch.hpp"
#include "json.hpp"

namespace ghn {

struct DynamicCapture;

class SealedBrowser {
public:
    // A file of the page as the site sent it, or nothing when it may not be had.
    using Fetch = std::function<std::optional<Response>(const std::string& url, long long most)>;
    using Scope = std::function<bool(const std::string&)>;

    explicit SealedBrowser(const json::Value& policy);  // [browser], engine = "devtools"
    const json::Value& policy() const { return policy_; }

    // The page once its scripts have run, as a checked chimera.browser-render/1 record.
    // Throws GhimeraRefused, or DevtoolsCancelled.
    json::Value render(const Response& page, const Scope& scope, const Fetch& fetch, int max_redirects, double seconds,
                       const std::function<bool()>& cancelled = {}, DynamicCapture* capture = nullptr);

private:
    void check_programs();
    json::Value policy_;
    std::counting_semaphore<> slots_;
    std::mutex mu_;
    std::string checked_;  // the executable's identity when its digest was last taken
};

// A file that holds one [browser] table.
std::unique_ptr<SealedBrowser> open_sealed_browser(const std::string& path);

}  // namespace ghn
