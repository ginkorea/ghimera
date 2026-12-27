#pragma once
#include <set>
#include "reader.hpp"
#include "records.hpp"
#include "artifact_policy.hpp"

namespace ghn::artifacts {
using json::Value;
struct Reader final : SiteReader {
    void read(Visit&, const Seed&) override;
};
struct Failure {
    const char* reason;
};
inline void ensure(bool valid, const char* reason) {
    if (!valid) throw Failure{reason};
}

struct PinnedInput;
struct File {
    std::string url;
    Got got;
    RawBody raw;
    std::string validated_from;
};
struct Range {
    long long start, size;
};
struct Row {
    std::string locator, text, identity;
    Value info;
};
class Session {
public:
    Session(Visit&, const Seed&);
    Visit& visit;
    const Seed& seed;
    const Value& settings;
    long long expanded;
    File fetch(const std::string& name = {}, std::optional<Range> range = {}, const PinnedInput* prior = nullptr);
    void emit(const File& file, std::string locator, std::string text, Value info, std::string stable = {});
    bool isolated_batch() const;
    void emit_rows(const File& file, std::vector<Row> rows, const std::function<void()>& checkpoint = {});
    void progress();

private:
    void local_read(File&, const Value& pins, std::optional<Range>, long long cap);
    std::string pinned_name, pinned_bytes;
    bool dedicated, batching = false;
    int emitted = 0, requests = 0;
    long long left;
    std::set<std::string> saved;
};
void archive(Session&);
void bulk(Session&);
void structured(Session&);
void media(Session&);
void download(Session&);
json::Value parse_json(std::string_view text);

std::string inflate_member(std::string_view input, long long& left, size_t& used);
}  // namespace ghn::artifacts
