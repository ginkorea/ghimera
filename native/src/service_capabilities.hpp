#pragma once

#include <map>
#include <string>
#include <vector>

#include "json.hpp"
#include "names.hpp"
#include "record_contract.hpp"

namespace ghn {
class Worker;
namespace docs {
class Documents;
}

struct CollectionOptions {
    std::string state, out, s3_bucket, s3_region, s3_endpoint, prefix = names().prefix, egress, specs_dir;
    std::string person_ruling, worker, record, replay, socket, media_admissions, tor_proxy, search, store, records;
    std::string preflight_state, run_id, requests_dir, watch_out, publication_file, prior_out;
    std::string service, delivery_queue, credentials, worker_pool, sealed_pages, source_versions, browser,
        attended_browser, documents, gateway;
    std::vector<std::string> decisions, specs, allow_sources, watch_request_sources;
    std::map<std::string, std::string> source_prefixes;
    int max_requests = 6;
    double requests_per_second = 0;
    std::vector<std::string> test_servers;
    int daily_cap = 20000, workers = 4, video_comment_daily_cap = 50000;
    bool native_only = false, raw_store = false, once = false, requests_under_decision = false,
         reload_decisions = false, detect_languages = false;
    bool parallel_standing = false, parallel_standing_sources = false;
    bool parallel_board_standing = false;
    bool checkpoint_standing_on_stop = false;
    int standing_slots = 2;
    bool mission_media_admissions = false;
    bool board_origin_spool = false;

    bool standing_board_origin() const { return raw_store || board_origin_spool; }
    bool local_spool() const { return !out.empty() && s3_bucket.empty(); }
    bool parallel_outlet_standing() const { return parallel_standing_sources && local_spool(); }
    const std::string& standing_prefix(const std::string& source) const {
        const auto found = source_prefixes.find(source);
        return found == source_prefixes.end() ? prefix : found->second;
    }
};

json::Value collection_capabilities(const CollectionOptions&, bool text_streams, const Worker*, const docs::Documents*);
const char* parallel_setting(StandingQueue);

}  // namespace ghn
