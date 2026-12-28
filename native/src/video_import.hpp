#pragma once

#include "spec.hpp"
#include "state.hpp"

namespace ghn {

// A null state validates the stopped-writer snapshot without opening native storage.
json::Value import_video_state(const Spec& spec, const std::string& writer, const std::string& video_state,
                               const std::string& comment_state, const std::string& quota_state, State* state,
                               double now);

struct VideoRollback {
    json::Value videos, comments, quota;
};

VideoRollback export_video_state(const Spec& spec, const std::string& writer, const std::string& video_state,
                                 const std::string& comment_state, const std::string& quota_state, State& state,
                                 double now);

}  // namespace ghn
