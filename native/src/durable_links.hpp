#pragma once
#include "private_store.hpp"

#include <functional>
#include <string>

namespace ghn {

// Each immutable member is synced before linking. A reference to any of
// them can be published only after seal() syncs their common directory.
class DurableLinks {
public:
    bool stage(const std::string& path, const std::function<std::string()>& encode);
    void seal();

private:
    std::string parent_;
    Descriptor directory_;
};

}  // namespace ghn
