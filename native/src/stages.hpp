// How many of each expensive step run side by side in one run ([execution]). Steps wait for a place
// of their own kind only, so a slow judge never stops pages from being read.
#pragma once
#include <memory>
#include <semaphore>
#include <vector>

#include "strict.hpp"

namespace ghn {

enum class Stage { sources, extraction, scoring, judge, semantic, visual };

class StageSlots {
public:
    StageSlots() = default;  // no [execution] table: nothing waits
    explicit StageSlots(const json::Value& raw, const std::string& where = "execution") {
        strict::Model m(raw, where);
        m.literal("schema", "", {"ghimera.execution/1"}, true);
        for (const auto* key : {"active_sources", "extraction_workers", "scoring_workers", "judge_workers", "semantic_workers", "visual_workers"}) {
            if (!m.get(key)) strict::refuse(where + "." + key, "is required");
            slots_.push_back(std::make_unique<std::counting_semaphore<>>(m.integer(key, 1, 1, 4096)));
        }
        m.finish();
    }

    class Place {
    public:
        explicit Place(std::counting_semaphore<>* slot) : slot_(slot) { if (slot_) slot_->acquire(); }
        ~Place() { if (slot_) slot_->release(); }
        Place(const Place&) = delete;
        Place& operator=(const Place&) = delete;

    private:
        std::counting_semaphore<>* slot_;
    };
    [[nodiscard]] Place enter(Stage stage) { return Place(slots_.empty() ? nullptr : slots_[static_cast<size_t>(stage)].get()); }

private:
    std::vector<std::unique_ptr<std::counting_semaphore<>>> slots_;
};

}  // namespace ghn
