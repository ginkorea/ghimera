#include "reader.hpp"

#include <map>

#include "rows_reader.hpp"

namespace ghn {

namespace {
template <class Reader>
std::unique_ptr<SiteReader> make() { return std::make_unique<Reader>(); }
}  // namespace

std::unique_ptr<SiteReader> make_reader(const std::string& kind) {
    static const std::map<std::string, std::unique_ptr<SiteReader> (*)()> readers{
        {"records", make<DocumentReader>},
        {"api", make<ApiReader>},
    };
    const auto found = readers.find(kind);
    return found == readers.end() ? nullptr : found->second();
}

}  // namespace ghn
