#include "comments.hpp"

#include "run_context.hpp"

namespace ghn {

void Comments::Batch::keep(const std::string& key, const std::optional<SeenItem>& known, bool revisit,
                           const std::string& url, Extracted content, const EventRecord& event,
                           const std::string& charset, const std::function<void()>& commit,
                           const std::function<bool()>& reserve) {
    if (!engine.emit_extracted(run, site, key, known, revisit, url, "", got, std::move(content), raw,
                               charset, &event, nullptr, nullptr, commit, false, reserve)) return;
    changed = true;
    --remaining;
    if (emitted && ++*emitted % 2000 == 0 && engine.options_.on_items && engine.options_.stage_items)
        engine.flush(run);
}

void Comments::Batch::finish(bool flush_page) {
    if (!changed) return;
    if (!engine.options_.stage_items) {
        std::lock_guard<std::mutex> guard(run.mu);
        run.raw.push_back(raw);
    } else if (flush_page && engine.options_.on_items) engine.flush(run);
}

}  // namespace ghn
