// Sites that publish rows: a JSON or CSV document, or an API answered page by page. A config says
// where each field is ([sites.seeds.records]).
#pragma once
#include "reader.hpp"

namespace ghn {

class RowsReader : public SiteReader {
protected:
    // A row as an item: nothing when it does not match the mapping, which is refused under `url`.
    static std::optional<EventRecord> row(Visit& visit, const Seed& seed, const json::Value& value,
                                          const std::string& url, const std::string& why = "");
    static Extracted content(const Visit& visit, EventRecord& event, const char* method);
};

class DocumentReader final : public RowsReader {
public:
    void read(Visit& visit, const Seed& seed) override;
};

class ApiReader final : public RowsReader {
public:
    void read(Visit& visit, const Seed& seed) override;

private:
    int kept_ = 0, pages_ = 0;  // the site's allowance, shared by its API seeds
};

}  // namespace ghn
