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

Pacer::HostLine& Pacer::host_line(const std::string& host) {
    std::lock_guard<std::mutex> g(map_mu_);
    auto& line = host_lines_[host];
    if (!line) line = std::make_unique<HostLine>();
    return *line;
}

double Pacer::random(double low, double high) {
    if (high <= low) return low;
    std::lock_guard<std::mutex> g(rng_mu_);
    return std::uniform_real_distribution<double>(low, high)(rng_);
}

void Pacer::push_back(const std::string& host, double at) {
    std::lock_guard<std::mutex> g(map_mu_);
    next_[host] = std::max(next_[host], at);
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

Pacer::Slot::Turn::Turn(HostLine& l, int places) : line(l) {
    std::unique_lock<std::mutex> g(line.mu);
    line.free.wait(g, [&] { return line.inside < places; });
    ++line.inside;
}

Pacer::Slot::Turn::~Turn() {
    {
        std::lock_guard<std::mutex> g(line.mu);
        --line.inside;
    }
    line.free.notify_all();
}

Pacer::Slot::Slot(Pacer& p, const std::string& host, const Pace& pace, const std::function<bool()>& cancelled,
                 const std::function<void()>& authorize)
    : p_(p), host_(host), pace_(pace), turn_(p.host_line(host), pace.host_requests) {
    std::lock_guard<std::mutex> starting(turn_.line.start);
    const auto wait_until = [&](double at) {
        while (at > p_.clock_()) {
            if (cancelled && cancelled()) throw HostUnavailable(host_, "acquisition_stopped");
            const auto wait = at - p_.clock_();
            if (wait > 0) p_.sleep_(cancelled ? std::min(wait, 0.25) : wait);
        }
    };
    const auto ready_at = [&] {
        std::lock_guard<std::mutex> g(p_.map_mu_);
        return std::max(p_.state_.host(host_).cooldown_until, p_.next_.count(host_) ? p_.next_[host_] : 0.0);
    };
    while (true) {
        if (cancelled && cancelled()) throw HostUnavailable(host_, "acquisition_stopped");
        HostState held = p_.state_.host(host_);
        double now = p_.clock_();
        if (!held.blocked_reason.empty() && held.cooldown_until > now) throw HostUnavailable(host_, held.blocked_reason);
        if (!held.blocked_reason.empty()) p_.state_.unblock(host_);
        if (p_.state_.requests_since(host_, now - 3600.0) >= pace_.hourly_cap) throw HostUnavailable(host_, "hourly_cap");
        const double ready = ready_at();
        if (ready > now) {
            if (ready - now > p_.max_wait_)
                throw HostUnavailable(host_, "deferred: cooled until " + utc_iso(ready));
            wait_until(ready);
            continue;
        }
        p_.acquire_global();
        try {
            if (p_.rate_ > 0) {
                std::lock_guard<std::mutex> g(p_.rate_mu_);
                wait_until(p_.rate_next_);
                // Another answer may have cooled this host while this request waited for the overall rate.
                if (pace_.host_requests > 1 && ready_at() > p_.clock_()) {
                    p_.release_global();
                    continue;
                }
                p_.rate_next_ = p_.clock_() + 1.0 / p_.rate_;
            }
            // A host start and the local debits authorizing it share one durable boundary.
            p_.state_.grouped_write([&] {
                if (authorize) authorize();
                p_.state_.record_request(host_, p_.clock_());
            });
            if (pace_.host_requests > 1) p_.push_back(host_, p_.clock_() + p_.random(pace_.min_delay, pace_.max_delay));
        } catch (...) {
            p_.release_global();
            throw;
        }
        return;
    }
}

Pacer::Slot::~Slot() {
    p_.release_global();
    if (pace_.host_requests > 1) return;  // several at once are spaced by their starts
    const double gap = p_.random(pace_.min_delay, pace_.max_delay);
    std::lock_guard<std::mutex> g(p_.map_mu_);
    p_.next_[host_] = p_.clock_() + gap;
}

void Pacer::failed(const std::string& host, const Pace& pace, int attempt) {
    if (pace.retry_backoff <= 0 && pace.retry_jitter <= 0) return;
    push_back(host, clock_() + pace.retry_backoff * std::pow(2.0, attempt) + random(0, pace.retry_jitter));
}

double Pacer::throttled(const std::string& host, const Pace& pace, int attempt, const std::string& retry_after) {
    double now = clock_();
    double wait = std::min(pace.backoff * std::pow(pace.backoff_multiplier, attempt), pace.backoff_max);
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
