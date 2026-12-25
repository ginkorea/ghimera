#include "delivery.hpp"

#include <future>

namespace ghn {

namespace {

// Failures that say something about one delivery. Anything else is the worker's own, and ends it.
template <class Work>
std::string failure_of(Work&& work) {
    try { work(); }
    catch (const DeliveryUnavailable&) { return "unavailable"; }
    catch (const DatabaseError&) { return "unavailable"; }
    catch (const DeliveryRefused&) { return "refused"; }
    catch (const PrivateStoreError&) { return "refused"; }
    catch (const std::invalid_argument&) { return "refused"; }
    return "";
}

}  // namespace

DeliveryWorker::DeliveryWorker(DeliveryWorkerConfig config, DeliveryOutbox& outbox, DeliverySink& sink)
    : config_(std::move(config)), outbox_(outbox), sink_(sink) {
    if (config_.max_prunes_per_cycle > outbox_.config().max_items) throw DeliveryRefused("max_prunes_per_cycle is above the queue's max_items");
}

DeliveryWorker::~DeliveryWorker() { stop(); }

void DeliveryWorker::start() {
    std::lock_guard lock(mu_);
    if (thread_.joinable() || phase_ != "stopped") throw std::logic_error("the delivery worker is already started, or failed");
    try {
        outbox_.accepts(sink_);
        queue_ = outbox_.summary();
    } catch (...) {
        phase_ = "failed";
        last_failure_ = "worker_failed";
        throw;
    }
    stop_ = wake_ = false;
    abandon_ = false;
    phase_ = "running";
    thread_ = std::thread([this] { run(); });
}

void DeliveryWorker::wake() {
    std::lock_guard lock(mu_);
    wake_ = true;
    changed_.notify_all();
}

void DeliveryWorker::request_stop() {
    std::lock_guard lock(mu_);
    stop_ = true;
    if (phase_ == "running") phase_ = "stopping";
    changed_.notify_all();
}

void DeliveryWorker::stop() {
    request_stop();
    {
        std::unique_lock lock(mu_);
        const auto grace = std::chrono::duration<double>(std::min(config_.shutdown_grace_seconds, 1e8));
        if (!changed_.wait_for(lock, grace, [&] { return phase_ == "stopped" || phase_ == "failed"; })) abandon_ = true;
    }
    if (thread_.joinable()) thread_.join();
}

bool DeliveryWorker::running() const {
    std::lock_guard lock(mu_);
    return phase_ == "running" || phase_ == "stopping";
}

json::Value DeliveryWorker::status() const {
    std::lock_guard lock(mu_);
    auto v = json::Value::object();
    v.set("schema", "ghimera.delivery-worker-status/1");
    v.set("policy_sha256", config_.digest);
    v.set("phase", phase_);
    v.set("cycles", cycles_);
    v.set("acknowledged_items", acknowledged_);
    v.set("failed_attempts", failed_);
    v.set("pruned_items", pruned_);
    v.set("prune_refusals", refused_);
    v.set("last_failure", last_failure_.empty() ? json::Value() : json::Value(last_failure_));
    v.set("queue", queue_ ? queue_->value() : json::Value());
    return v;
}

void DeliveryWorker::deliver() {
    for (const auto& state : outbox_.dispatch(sink_, &abandon_)) {
        std::lock_guard lock(mu_);
        if (state.acknowledged) ++acknowledged_;
        else {
            ++failed_;
            last_failure_ = state.last_failure;
        }
    }
}

void DeliveryWorker::prune() {
    if (!config_.prune) return;
    const auto refused = [&](const std::string& failure) {
        std::lock_guard lock(mu_);
        ++refused_;
        last_failure_ = failure;
    };
    const auto candidates = outbox_.acknowledged(config_.max_prunes_per_cycle, cursor_, config_.acknowledged_age_seconds);
    if (candidates.empty()) cursor_.clear();
    for (const auto& id : candidates) {
        cursor_ = id;  // one lost copy at the destination does not hold up the ones behind it
        if (const auto failure = failure_of([&] { outbox_.prune(id, sink_, &abandon_); }); !failure.empty()) {
            refused(failure);
            continue;
        }
        ++since_compaction_;
        if (config_.rotate_attempts) outbox_.rotate_attempts(id);
        std::lock_guard lock(mu_);
        ++pruned_;
    }
    if (!config_.compact_after || since_compaction_ < config_.compact_after) return;
    if (const auto failure = failure_of([&] { outbox_.compact(config_.compact_free_bytes); }); !failure.empty()) refused(failure);
    else since_compaction_ = 0;
}

void DeliveryWorker::run() {
    std::string phase = "stopped";
    try {
        std::unique_lock lock(mu_);
        while (!stop_) {
            wake_ = false;
            lock.unlock();
            auto retention = std::async(std::launch::async, [this] { prune(); });  // never holds up a delivery
            deliver();
            retention.get();
            const auto queue = outbox_.summary();
            lock.lock();
            queue_ = queue;
            ++cycles_;
            changed_.wait_for(lock, std::chrono::duration<double>(std::min(config_.poll_seconds, 1e8)), [&] { return stop_ || wake_; });
        }
    } catch (const DeliveryStopped&) {
    } catch (const std::exception&) {
        phase = "failed";
    }
    std::lock_guard lock(mu_);
    phase_ = phase;
    if (phase == "failed") last_failure_ = "worker_failed";
    changed_.notify_all();
}

}  // namespace ghn
