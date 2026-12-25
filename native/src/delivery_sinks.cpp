#include "delivery.hpp"

#include <algorithm>

#include "util.hpp"

namespace ghn {

DeliveryLimit::DeliveryLimit(double seconds, const std::atomic<bool>* stopped)
    : end_(std::chrono::steady_clock::now() + std::chrono::duration_cast<std::chrono::steady_clock::duration>(std::chrono::duration<double>(std::min(seconds, 1e8)))),
      stopped_(stopped) {}

double DeliveryLimit::left() const {
    if (stopped()) throw DeliveryStopped();
    const auto left = std::chrono::duration<double>(end_ - std::chrono::steady_clock::now()).count();
    if (left <= 0) throw DeliveryUnavailable("the delivery took longer than delivery_timeout_seconds");
    return left;
}

DeliveryAck DeliverySink::deliver(const DeliveryItem& item, const DeliveryLimit& limit) {
    if (target() != item.target) throw DeliveryRefused("the destination is not the one the item names");
    const auto id = item.identity();
    if (auto held = lookup(id, limit)) {
        held->binds(item);
        return *held;
    }
    limit.left();
    const auto written = write(item, limit);
    written.binds(item);
    limit.left();
    const auto there = lookup(id, limit);
    if (!there || *there != written) throw DeliveryRefused("the destination does not show the result it said it kept");
    return written;
}

// ── a private results store on this machine ──

DirectoryDeliverySink::DirectoryDeliverySink(DirectoryDeliveryConfig config, bool create) : config_(std::move(config)) {
    auto db = std::make_unique<PrivateDatabase>(config_.directory, "results.sqlite", config_.database_timeout_seconds, create);
    if (create) {
        db->script("CREATE TABLE metadata(id INTEGER PRIMARY KEY CHECK(id=1),target BLOB NOT NULL);"
                 "CREATE TABLE results(id TEXT PRIMARY KEY,payload BLOB NOT NULL);");
        db->transaction([&] { db->query("INSERT INTO metadata VALUES(1,?)").blob(config_.target.bytes()).step(); });
        db->seal_directory();
    }
    db.reset();
    open();
}

std::unique_ptr<PrivateDatabase> DirectoryDeliverySink::open(bool create) const {
    auto db = std::make_unique<PrivateDatabase>(config_.directory, "results.sqlite", config_.database_timeout_seconds, create);
    auto row = db->query("SELECT target FROM metadata WHERE id=1");
    if (!row.step() || row.bytes(0) != config_.target.bytes()) throw DeliveryRefused("the results store in " + config_.directory + " was made for another target");
    return db;
}

std::optional<DeliveryItem> DirectoryDeliverySink::read(PrivateDatabase& db, const std::string& delivery_id) const {
    auto row = db.query("SELECT payload,length(payload)<=? FROM results WHERE id=?");
    if (!row.integer(config_.max_item_bytes).text(delivery_id).step()) return std::nullopt;
    if (!row.number(1)) throw DeliveryRefused("the stored result is over max_item_bytes");
    const auto bytes = row.bytes(0);
    if (sha256_hex(bytes) != delivery_id) throw DeliveryRefused("the stored bytes are not the result this id names");
    auto item = DeliveryItem::parse(bytes);
    if (item.target != config_.target) throw DeliveryRefused("the stored result is for another target");
    return item;
}

std::optional<DeliveryAck> DirectoryDeliverySink::lookup(const std::string& delivery_id, const DeliveryLimit&) {
    const auto item = read(*open(), delivery_id);
    return item ? std::optional(DeliveryAck::of(*item)) : std::nullopt;
}

std::string DirectoryDeliverySink::result(const std::string& delivery_id) {
    auto item = read(*open(), delivery_id);
    if (!item) throw DeliveryRefused("the results store has no such delivery");
    return std::move(item->payload);
}

void DirectoryDeliverySink::each(const std::function<void(const DeliveryItem&)>& visit) {
    const auto db = open();
    std::vector<std::string> ids;
    for (auto rows = db->query("SELECT id FROM results ORDER BY rowid"); rows.step();) ids.push_back(rows.bytes(0));
    for (const auto& id : ids)
        if (const auto item = read(*db, id)) visit(*item);
}

DeliveryAck DirectoryDeliverySink::write(const DeliveryItem& item, const DeliveryLimit&) {
    const auto bytes = item.bytes(), id = item.identity();
    if (item.target != config_.target || static_cast<long long>(bytes.size()) > config_.max_item_bytes)
        throw DeliveryRefused("the result is for another target, or over max_item_bytes");
    auto db = open();
    db->transaction([&] {
        if (read(*db, id)) return;
        auto held = db->query("SELECT COUNT(*),COALESCE(SUM(length(payload)),0) FROM results");
        held.step();
        if (held.number(0) >= config_.max_items || held.number(1) + static_cast<long long>(bytes.size()) > config_.max_total_item_bytes)
            throw DeliveryRefused("the results store is full");
        db->query("INSERT INTO results VALUES(?,?)").text(id).blob(bytes).step();
    });
    return DeliveryAck::of(item);
}

// ── another machine over HTTP ──

ApiReply answer_delivery(DirectoryDeliverySink& store, const ApiRequest& request) {
    static const std::string route = "/deliveries/";
    const auto id = starts_with(request.target, route) ? request.target.substr(route.size()) : "";
    if (id.empty() || id.find('/') != std::string::npos || (request.method != "GET" && request.method != "PUT")) return {404, R"({"error":"unknown_route"})"};
    try {
        const DeliveryLimit limit(store.config().database_timeout_seconds);
        if (request.method == "GET") {
            const auto ack = store.lookup(id, limit);
            return ack ? ApiReply{200, ack->bytes()} : ApiReply{404, R"({"error":"absent"})"};
        }
        const auto item = DeliveryItem::parse(request.body);
        if (item.identity() != id) throw DeliveryRefused("the delivery's id is another");
        return {200, store.deliver(item, limit).bytes()};
    } catch (const DeliveryUnavailable&) {
    } catch (const DatabaseError&) {
    } catch (const std::exception&) {
        return {409, R"({"error":"operation_refused"})"};
    }
    return {503, R"({"error":"storage_unavailable"})"};
}

RemoteDeliverySink::RemoteDeliverySink(RemoteDeliveryConfig config, ServiceWire& wire) : config_(std::move(config)), wire_(wire) {
    config_.service.check();
    if (config_.service.credential_missing()) throw DeliveryRefused("no credential in $" + config_.service.credential_env.front());
}

std::optional<DeliveryAck> RemoteDeliverySink::call(const std::string& delivery_id, const std::string& body, const DeliveryLimit& limit) {
    if (delivery_id.size() != 64 || delivery_id.find_first_not_of("0123456789abcdef") != std::string::npos) throw DeliveryRefused("not a delivery id");
    auto policy = config_.service;
    while (ends_with(policy.endpoint, "/")) policy.endpoint.pop_back();
    policy.endpoint += "/" + delivery_id;
    ServiceRequest request;
    request.method = body.empty() ? "GET" : "PUT";
    request.body = body;
    request.timeout_seconds = limit.left();
    request.cancelled = [&limit] { return limit.stopped(); };
    ServiceResponse response;
    try {
        response = wire_.send(policy, request);
    } catch (const ServiceError& e) {
        limit.left();
        throw DeliveryUnavailable(e.what());
    }
    if (body.empty() && response.status == 404) return std::nullopt;
    if (response.status == 408 || response.status == 429 || response.status >= 500)
        throw DeliveryUnavailable("the destination answered " + std::to_string(response.status));
    if (response.status != 200 || response.content_type() != "application/json")
        throw DeliveryRefused("the destination answered " + std::to_string(response.status));
    const auto ack = DeliveryAck::parse(response.body);
    if (ack.delivery_id != delivery_id || ack.target != config_.target) throw DeliveryRefused("the destination acknowledged another delivery");
    return ack;
}

std::optional<DeliveryAck> RemoteDeliverySink::lookup(const std::string& delivery_id, const DeliveryLimit& limit) { return call(delivery_id, "", limit); }
DeliveryAck RemoteDeliverySink::write(const DeliveryItem& item, const DeliveryLimit& limit) { return *call(item.identity(), item.bytes(), limit); }

}  // namespace ghn
