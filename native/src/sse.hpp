#pragma once

#include "fetch.hpp"
#include "util.hpp"

namespace ghn {

// Incremental SSE framing. Complete data frames go to the route's decoder.
class EventStreamBody final : public ResponseBodySink {
public:
    EventStreamBody(EventStreamWindow window, std::function<void(double)> start,
                    std::function<void(const std::string&)> frame);
    void reset() override;
    void begin(double started) override;
    bool write(std::string_view bytes) override;
    std::optional<EventStreamWindow> window() const override { return window_; }
    std::string digest();

private:
    bool accept_line(std::string_view line);
    EventStreamWindow window_;
    std::function<void(double)> start_;
    std::function<void(const std::string&)> frame_;
    std::unique_ptr<Sha256> sha_;
    std::string line_, data_;
    bool has_data_ = false;
};

}  // namespace ghn
