#include "pace.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <ctime>
#include <thread>

#include "rx.hpp"
#include "util.hpp"

namespace ghn {

double retry_after_seconds(const std::string& value, double now) {
    std::string text = py_strip(value);
    if (text.empty()) return -1;
    bool digits = true;
    for (char c : text) digits &= c >= '0' && c <= '9';
    if (digits) return std::stod(text);
    // IMF-fixdate: "Wed, 09 Dec 2026 09:50:30 GMT"
    static const Regex http("\\A(?:[A-Za-z]{3}),\\s+(\\d{1,2})\\s+([A-Za-z]{3})\\s+(\\d{4})\\s+(\\d{2}):(\\d{2}):(\\d{2})");
    auto m = http.search(text);
    if (!m) return -1;
    static const char* months[] = {"jan", "feb", "mar", "apr", "may", "jun", "jul", "aug", "sep", "oct", "nov", "dec"};
    int mon = -1;
    for (int k = 0; k < 12; ++k)
        if (ascii_lower(m->group(2)) == months[k]) mon = k;
    if (mon < 0) return -1;
    struct tm tm{};
    tm.tm_year = std::stoi(m->group(3)) - 1900;
    tm.tm_mon = mon;
    tm.tm_mday = std::stoi(m->group(1));
    tm.tm_hour = std::stoi(m->group(4));
    tm.tm_min = std::stoi(m->group(5));
    tm.tm_sec = std::stoi(m->group(6));
    double at = static_cast<double>(timegm(&tm));
    return std::max(0.0, at - now);
}

Pacer::Pacer(State& state, int global_concurrency, Clock clock, Sleep sleep, uint64_t seed, double max_wait)
    : state_(state),
      clock_(clock ? std::move(clock) : Clock(now_seconds)),
      sleep_(sleep ? std::move(sleep) : Sleep([](double s) { std::this_thread::sleep_for(std::chrono::duration<double>(s)); })),
      rng_(seed ? seed : std::random_device{}()),
      max_wait_(max_wait),
      global_free_(global_concurrency) {}

std::mutex& Pacer::host_mutex(const std::string& host) {
    std::lock_guard<std::mutex> g(map_mu_);
    auto& slot = host_locks_[host];
    if (!slot) slot = std::make_unique<std::mutex>();
    return *slot;
}

std::string Pacer::available(const std::string& host) {
    HostState held = state_.host(host);
    if (!held.blocked_reason.empty() && held.cooldown_until > clock_()) return held.blocked_reason;
    return "";
}

void Pacer::acquire_global() {
    std::unique_lock<std::mutex> g(global_mu_);
    global_cv_.wait(g, [&] { return global_free_ > 0; });
    --global_free_;
}

void Pacer::release_global() {
    {
        std::lock_guard<std::mutex> g(global_mu_);
        ++global_free_;
    }
    global_cv_.notify_one();
}

Pacer::Slot::Slot(Pacer& p, const std::string& host, const Pace& pace)
    : p_(p), host_(host), pace_(pace), host_lock_(p.host_mutex(host)) {
    while (true) {
        HostState held = p_.state_.host(host_);
        double now = p_.clock_();
        if (!held.blocked_reason.empty() && held.cooldown_until > now) throw HostUnavailable(host_, held.blocked_reason);
        if (!held.blocked_reason.empty()) p_.state_.unblock(host_);
        if (p_.state_.requests_since(host_, now - 3600.0) >= pace_.hourly_cap) throw HostUnavailable(host_, "hourly_cap");
        double next;
        {
            std::lock_guard<std::mutex> g(p_.map_mu_);
            next = p_.next_.count(host_) ? p_.next_[host_] : 0.0;
        }
        double ready = std::max(held.cooldown_until, next);
        if (ready <= now) break;
        if (ready - now > p_.max_wait_)
            throw HostUnavailable(host_, "deferred: cooled until " + utc_iso(ready));
        p_.sleep_(ready - now);
    }
    p_.acquire_global();
    p_.state_.record_request(host_, p_.clock_());
}

Pacer::Slot::~Slot() {
    p_.release_global();
    double gap;
    {
        std::lock_guard<std::mutex> g(p_.rng_mu_);
        std::uniform_real_distribution<double> d(pace_.min_delay, pace_.max_delay);
        gap = pace_.max_delay > pace_.min_delay ? d(p_.rng_) : pace_.min_delay;
    }
    std::lock_guard<std::mutex> g(p_.map_mu_);
    p_.next_[host_] = p_.clock_() + gap;
}

double Pacer::throttled(const std::string& host, const Pace& pace, int attempt, const std::string& retry_after) {
    double now = clock_();
    double wait = std::min(pace.backoff * std::pow(2.0, attempt), pace.backoff_max);
    if (pace.respect_retry_after) {
        double declared = retry_after_seconds(retry_after, now);
        if (declared >= 0) wait = std::max(wait, declared);
    }
    state_.cool(host, now + wait);  // persisted: a restart does not forget a Retry-After
    return wait;
}

void Pacer::blocked(const std::string& host, const Pace& pace, const std::string& reason, int status) {
    double now = clock_();
    state_.block(host, reason, status, now, now + pace.blocked_retry);
}

}  // namespace ghn
