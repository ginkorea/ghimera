#pragma once

#include "fetch.hpp"
#include "spec.hpp"

namespace ghn {

class PageviewBody final : public ResponseBodySink {
public:
    explicit PageviewBody(const FirstAlertRecipe::Pageviews& recipe, std::function<bool()> cancelled = {});
    ~PageviewBody() override;
    void reset() override;
    bool write(std::string_view bytes) override;
    // Finish only after successful HTTP completion. Returns the received file's digest.
    std::string finish();
    const std::vector<long long>& counts() const;

private:
    struct Reader;
    std::unique_ptr<Reader> reader_;
};

std::optional<long long> pageview_hour(const std::string& value);
std::string pageview_hour_iso(long long hour);
std::string pageview_dump_url(const std::string& endpoint, long long hour);
std::string pageview_article_url(const std::string& pattern, const std::string& language, const std::string& title);

}  // namespace ghn
