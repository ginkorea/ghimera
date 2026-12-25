// The sites, ports, kinds of file and number of links that one collection may go to.
#pragma once
#include <string>
#include <vector>

#include "json.hpp"

namespace ghn::ai {

struct Scope {
    std::vector<std::string> allowed_hosts, content_types;
    std::vector<int> allowed_ports{80, 443};
    long long max_depth = 0;

    void check() const;  // throws std::invalid_argument
    bool permits(const std::string& url) const;
    json::Value json() const;
    static Scope from(const json::Value& record);
};

}  // namespace ghn::ai
