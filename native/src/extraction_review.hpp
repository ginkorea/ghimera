#pragma once

#include "profiles.hpp"

namespace ghn::profiles {

Value review_extraction(const Value& catalog, const std::string& site_id, const Value& samples,
                        const std::string& selector = {});

}  // namespace ghn::profiles
