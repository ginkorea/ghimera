#pragma once
#include <memory>

#include "publication_queue.hpp"

namespace ghn::publication {

// Check that the export is reproducible from the independently sealed result.
void verify_study_source(const Policy&, const Manifest&, bool retiring);

// A private admission pin never travels with the evidence. Jobs admitted
// before export was enabled remain local, including on recovery.
class Research {
public:
    Research(Policy, const std::string& directory);
    ~Research();
    void reserve(const json::Value& job, const json::Value& request, bool profile);
    void handoff(const json::Value& job, const json::Value& request, const json::Value& result);
    bool settled(const std::string& run_id) const;

private:
    Policy policy_;
    std::unique_ptr<State> state_;
    std::filesystem::path pin(const std::string& id) const;
};

}  // namespace ghn::publication
