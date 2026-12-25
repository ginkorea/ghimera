// A small test harness: TEST(name) registers a case; CHECK/CHECK_EQ record failures and continue.
#pragma once
#include <functional>
#include <iostream>
#include <sstream>
#include <string>
#include <vector>

namespace ghn_test {
struct Case { std::string name; std::function<void()> fn; };
inline std::vector<Case>& cases() { static std::vector<Case> c; return c; }
inline int& failures() { static int f = 0; return f; }
struct Reg { Reg(const char* n, std::function<void()> f) { cases().push_back({n, std::move(f)}); } };
inline int run_all(const std::string& filter) {
    int ran = 0;
    for (auto& c : cases()) {
        if (!filter.empty() && c.name.find(filter) == std::string::npos) continue;
        int before = failures();
        try { c.fn(); } catch (const std::exception& e) { ++failures(); std::cerr << "  exception: " << e.what() << "\n"; }
        std::cerr << (failures() == before ? "ok   " : "FAIL ") << c.name << "\n";
        ++ran;
    }
    std::cerr << ran << " tests, " << failures() << " failures\n";
    return failures() ? 1 : 0;
}
}  // namespace ghn_test

#define GHN_CAT2(a, b) a##b
#define GHN_CAT(a, b) GHN_CAT2(a, b)
#define TEST(name) \
    static void name(); \
    static ghn_test::Reg GHN_CAT(reg_, name)(#name, name); \
    static void name()
#define CHECK(cond) do { if (!(cond)) { ++ghn_test::failures(); std::cerr << "  " << __FILE__ << ":" << __LINE__ << ": CHECK(" #cond ")\n"; } } while (0)
#define CHECK_EQ(a, b) do { auto _a = (a); auto _b = (b); if (!(_a == _b)) { ++ghn_test::failures(); std::ostringstream _s; _s << "  " << __FILE__ << ":" << __LINE__ << ": " #a " == " #b "\n    got: " << _a << "\n    want: " << _b << "\n"; std::cerr << _s.str(); } } while (0)
#define CHECK_THROWS(expr) do { bool _t = false; try { expr; } catch (...) { _t = true; } if (!_t) { ++ghn_test::failures(); std::cerr << "  " << __FILE__ << ":" << __LINE__ << ": expected a throw: " #expr "\n"; } } while (0)
