#include "delivery.hpp"

#include <openssl/rand.h>
#include <sys/statvfs.h>

#include <algorithm>
#include <cmath>
#include <future>
#include <string_view>

#include "rx.hpp"
#include "util.hpp"

namespace ghn {

using strict::Model;
using strict::refuse;

namespace {

// Spacing outside strings goes; every number and string keeps its spelling, so a digest keeps its value.
std::string without_spacing(const std::string& text) {
    std::string out;
    out.reserve(text.size());
    bool quoted = false;
    for (size_t i = 0; i < text.size(); ++i) {
        const char c = text[i];
        if (quoted && c == '\\' && i + 1 < text.size()) {
            out += c;
            out += text[++i];
            continue;
        }
        if (c == '"') quoted = !quoted;
        if (quoted || (c != ' ' && c != '\n' && c != '\r' && c != '\t')) out += c;
    }
    return out;
}

// One member of a compact JSON object, exactly as it is written there.
std::string member_bytes(const std::string& object, const std::string& name) {
    const auto wanted = json::quote(name) + ":";
    int depth = 0;
    bool quoted = false, at_name = false;
    size_t begin = std::string::npos;
    for (size_t i = 0; i < object.size(); ++i) {
        const char c = object[i];
        if (at_name && begin == std::string::npos && object.compare(i, wanted.size(), wanted) == 0) begin = i + wanted.size();
        at_name = false;
        if (quoted) {
            if (c == '\\') ++i;
            else if (c == '"') quoted = false;
            continue;
        }
        if (c == '"') quoted = true;
        else if (c == '{' || c == '[') at_name = ++depth == 1;
        else if (c == '}' || c == ']') {
            if (--depth == 0 && begin != std::string::npos) return object.substr(begin, i - begin);
        } else if (c == ',' && depth == 1) {
            if (begin != std::string::npos) return object.substr(begin, i - begin);
            at_name = true;
        }
    }
    return {};
}

json::Value parsed(const std::string& bytes, const char* what) {
    try {
        auto value = json::parse(bytes);
        if (value.is_object()) return value;
    } catch (const std::exception&) {
    }
    throw DeliveryRefused(std::string(what) + " is not a JSON object");
}

bool digest(const std::string& text) {
    return text.size() == 64 && text.find_first_not_of("0123456789abcdef") == std::string::npos;
}

std::string token() {
    unsigned char bytes[16];
    if (RAND_bytes(bytes, sizeof bytes) != 1) throw std::runtime_error("no randomness for a claim");
    return hex(bytes, sizeof bytes);
}

DeliveryTarget read_target(const json::Value& raw, const std::string& where) {
    Model m(raw, where);
    m.literal("schema", "", {"ghimera.delivery-target/1"}, true);
    DeliveryTarget target{m.str("id", "", true), m.str("revision", "", true)};
    m.finish();
    static const Regex id(R"(\A[A-Za-z][A-Za-z0-9_-]{0,119}\z)");
    if (!id.search(target.id)) refuse(where + ".id", "is up to 120 letters, digits, _ and -, and starts with a letter");
    if (py_strip(target.revision).empty() || py_len(target.revision) > 240 ||
        std::any_of(target.revision.begin(), target.revision.end(), [](unsigned char c) { return c < 32; }))
        refuse(where + ".revision", "is one line of up to 240 characters that names this version of the destination, never a secret");
    return target;
}

const json::Value& required(Model& m, std::string_view field) {
    const std::string key(field);
    const auto* value = m.get(key);
    if (!value) refuse(m.where() + "." + key, "is required");
    return *value;
}
long long count(Model& m, const std::string& key) {
    required(m, key);
    return m.integer(key, 1, 1);
}
double seconds(Model& m, const std::string& key, bool zero_too = false) {
    const auto& value = required(m, key);
    if (value.is_number() && !std::isfinite(value.as_number())) refuse(m.where() + "." + key, "is a finite number");
    return m.flt(key, 1, 0, zero_too);
}

void read_store(Model& m, DeliveryStoreConfig& store) {
    store.directory = m.str("directory", "", true);
    if (store.directory.size() < 2 || store.directory.front() != '/') refuse(m.where() + ".directory", "is an absolute path of its own");
    store.target = read_target(required(m, "target"), m.where() + ".target");
    m.put("target", json::parse(store.target.bytes()));
    store.max_items = count(m, "max_items");
    store.max_item_bytes = count(m, "max_item_bytes");
    store.max_total_item_bytes = count(m, "max_total_item_bytes");
    store.database_timeout_seconds = seconds(m, "database_timeout_seconds");
    if (store.max_item_bytes > store.max_total_item_bytes) refuse(m.where() + ".max_item_bytes", "is above max_total_item_bytes");
}

// What a queue carries, and what each kind has at least.
void check_result(const json::Value& object, const std::string& compact) {
    using Names = std::vector<const char*>;
    static const Names harvest{"goal", "documents", "ledger", "receipt"}, research{"status", "stop_reason", "harvest", "questions", "rounds"};
    static const std::map<std::string, Names> kinds{
        {"chimera.harvest/1", harvest}, {"chimera.harvest/2", harvest}, {"chimera.research-result/1", research},
        {"chimera.research-result/2", research}, {"chimera.research-result/3", research},
        {"ghimera.persistent-collection/1", {"result", "corpus"}}, {"ghimera.feed-object/1", {"key", "content_type", "sha256", "body_base64"}}};
    const auto* schema = object.find("schema");
    const auto kind = schema && schema->is_string() ? kinds.find(schema->as_string()) : kinds.end();
    if (kind == kinds.end())
        throw DeliveryRefused("not a result a queue carries: a harvest, a research result, a collection kept in the library, or a feed object");
    for (const auto* name : kind->second)
        if (!object.has(name)) throw DeliveryRefused("the result has no \"" + std::string(name) + "\"");
    if (kind->first != "ghimera.persistent-collection/1") return;
    auto collected = member_bytes(compact, "result");
    if (!starts_with(parsed(collected, "the result").str("schema"), "chimera.harvest/")) collected = member_bytes(collected, "harvest");
    const auto* corpus = object.find("corpus");
    if (!corpus->is_object() || corpus->str("harvest_sha256") != sha256_hex(collected)) throw DeliveryRefused("the library's receipt is for another harvest");
}

}  // namespace

// ── records ──

std::string DeliveryTarget::bytes() const {
    return "{\"schema\":\"ghimera.delivery-target/1\",\"id\":" + json::quote(id) + ",\"revision\":" + json::quote(revision) + "}";
}

std::string DeliveryItem::bytes() const {
    return "{\"schema\":\"ghimera.delivery-item/1\",\"target\":" + target.bytes() + ",\"result\":" + payload + "}";
}

std::string DeliveryItem::identity() const { return sha256_hex(bytes()); }

std::string delivery_payload(const std::string& text) {
    const auto compact = without_spacing(text);
    check_result(parsed(compact, "the result"), compact);
    return compact;
}

DeliveryItem DeliveryItem::parse(const std::string& bytes) {
    const auto object = parsed(bytes, "the delivery");
    DeliveryItem item;
    const auto* target = object.find("target");
    if (object.str("schema") != "ghimera.delivery-item/1" || !target || !object.has("result")) throw DeliveryRefused("not a ghimera.delivery-item/1");
    try { item.target = read_target(*target, "target"); }
    catch (const SpecError& e) { throw DeliveryRefused(e.what()); }
    item.payload = delivery_payload(member_bytes(bytes, "result"));
    if (item.bytes() != bytes) throw DeliveryRefused("the delivery is not in its one exact form");
    return item;
}

std::string DeliveryAck::bytes() const {
    return "{\"schema\":\"ghimera.delivery-ack/1\",\"delivery_id\":" + json::quote(delivery_id) + ",\"payload_sha256\":" + json::quote(payload_sha256) +
           ",\"target\":" + target.bytes() + ",\"payload_bytes\":" + std::to_string(payload_bytes) + ",\"reference\":" + json::quote(reference) + "}";
}

DeliveryAck DeliveryAck::of(const DeliveryItem& item) {
    const auto id = item.identity();
    return {id, sha256_hex(item.payload), item.target, static_cast<long long>(item.payload.size()), id};
}

DeliveryAck DeliveryAck::parse(const std::string& bytes) {
    try {
        const auto object = json::parse(bytes);
        Model m(object, "acknowledgement");
        m.literal("schema", "", {"ghimera.delivery-ack/1"}, true);
        DeliveryAck ack;
        ack.delivery_id = m.str("delivery_id", "", true);
        ack.payload_sha256 = m.str("payload_sha256", "", true);
        ack.target = read_target(required(m, "target"), "acknowledgement.target");
        ack.payload_bytes = count(m, "payload_bytes");
        ack.reference = m.str("reference", "", true);
        m.finish();
        if (digest(ack.delivery_id) && digest(ack.payload_sha256) && !ack.reference.empty() && py_len(ack.reference) <= 1024) return ack;
    } catch (const std::exception&) {
    }
    throw DeliveryRefused("the destination's answer is not a delivery acknowledgement");
}

void DeliveryAck::binds(const DeliveryItem& item) const {
    auto expected = of(item);
    expected.reference = reference;
    if (*this != expected) throw DeliveryRefused("the acknowledgement is for another result or destination");
}

json::Value DeliveryState::value() const {
    auto v = json::Value::object();
    v.set("schema", "ghimera.delivery-state/1");
    v.set("delivery_id", delivery_id);
    v.set("status", status);
    v.set("attempts", attempts);
    v.set("exhausted", exhausted);
    v.set("payload_retained", payload_retained);
    v.set("last_failure", last_failure.empty() ? json::Value() : json::Value(last_failure));
    v.set("acknowledged", acknowledged ? json::parse(acknowledged->bytes()) : json::Value());
    return v;
}

json::Value DeliveryQueue::value() const {
    auto v = json::Value::object();
    v.set("schema", "ghimera.delivery-queue/1");
    v.set("items", items);
    v.set("pending", pending);
    v.set("delivering", delivering);
    v.set("acknowledged", acknowledged);
    v.set("exhausted", exhausted);
    v.set("retained_payload_bytes", retained_payload_bytes);
    return v;
}

// ── settings; the tables are written out in the Python version's order, for the same policy digest ──

DeliveryOutboxConfig read_outbox(const json::Value& raw, const std::string& where) {
    Model m(raw, where);
    DeliveryOutboxConfig c;
    read_store(m, c);
    m.literal("schema", "", {"ghimera.delivery-outbox/1"}, true);
    c.max_ack_bytes = count(m, "max_ack_bytes");
    c.max_attempt_records = count(m, "max_attempt_records");
    c.max_attempts = count(m, "max_attempts");
    c.max_claims_per_dispatch = count(m, "max_claims_per_dispatch");
    c.dispatch_concurrency = count(m, "dispatch_concurrency");
    c.delivery_timeout_seconds = seconds(m, "delivery_timeout_seconds");
    c.claim_seconds = seconds(m, "claim_seconds");
    c.retry_delay_seconds = seconds(m, "retry_delay_seconds", true);
    m.finish();
    if (c.max_item_bytes + c.max_ack_bytes > c.max_total_item_bytes) refuse(where + ".max_total_item_bytes", "does not hold one item with its acknowledgement");
    if (c.claim_seconds <= c.delivery_timeout_seconds) refuse(where + ".claim_seconds", "is above delivery_timeout_seconds");
    if (c.max_claims_per_dispatch > c.max_items) refuse(where + ".max_claims_per_dispatch", "is above max_items");
    if (c.dispatch_concurrency > c.max_claims_per_dispatch) refuse(where + ".dispatch_concurrency", "is above max_claims_per_dispatch");
    c.digest = sha256_hex(json::dump(m.out()));
    return c;
}

DirectoryDeliveryConfig read_directory_delivery(const json::Value& raw, const std::string& where) {
    Model m(raw, where);
    DirectoryDeliveryConfig c;
    read_store(m, c);
    m.literal("schema", "", {"ghimera.directory-delivery/1"}, true);
    m.finish();
    c.canonical = m.out();
    return c;
}

RemoteDeliveryConfig read_remote_delivery(const json::Value& raw, const std::string& where) {
    Model m(raw, where);
    RemoteDeliveryConfig c;
    auto& s = c.service;
    m.literal("schema", "", {"ghimera.remote-delivery/1"}, true);
    c.target = read_target(required(m, "target"), where + ".target");
    s.endpoint = m.str("endpoint", "", true);
    required(m, "approved_addresses");
    s.approved_addresses = m.strs("approved_addresses");
    s.gateway_shared = m.boolean("allow_shared_addresses", false);
    for (const auto* key : {"allow_plaintext", "allow_plaintext_credentials"}) required(m, key);
    s.allow_plaintext = m.boolean("allow_plaintext", false);
    s.allow_plaintext_credentials = m.boolean("allow_plaintext_credentials", false);
    s.authorization = m.literal("authorization", "", {"none", "bearer", "api_key"}, true);
    s.timeout_seconds = seconds(m, "timeout_seconds");
    s.max_request_bytes = count(m, "max_request_bytes");
    s.max_response_bytes = count(m, "max_response_bytes");
    s.max_header_bytes = count(m, "max_header_bytes");
    if (m.get("credential_environment_variable")) {
        s.credential_env = {m.str("credential_environment_variable", "")};
        static const Regex name(R"(\A[A-Za-z_][A-Za-z0-9_]*\z)");
        if (!name.search(s.credential_env.front()))
            refuse(where + ".credential_environment_variable", "names the environment variable that holds the value, never the value");
    }
    m.finish();
    if ((s.authorization == "none") != s.credential_env.empty())
        refuse(where + ".credential_environment_variable", "is given with authorization bearer or api_key, and only then");
    try { s.check(); } catch (const std::invalid_argument& e) { refuse(where, e.what()); }
    return c;
}

DeliveryWorkerConfig read_delivery_worker(const json::Value& raw, const std::string& where) {
    Model m(raw, where);
    DeliveryWorkerConfig c;
    const bool aged = m.literal("schema", "", {"ghimera.delivery-worker/1", "ghimera.delivery-worker/2"}, true) == "ghimera.delivery-worker/2";
    c.poll_seconds = seconds(m, "poll_seconds");
    c.shutdown_grace_seconds = seconds(m, "shutdown_grace_seconds");
    c.prune = m.literal("retention", "", {"keep", "prune_acknowledged"}, true) == "prune_acknowledged";
    c.max_prunes_per_cycle = count(m, "max_prunes_per_cycle");
    if (m.get("acknowledged_age_seconds")) c.acknowledged_age_seconds = seconds(m, "acknowledged_age_seconds", true);
    if (const auto* rotate = m.get("rotate_acknowledged_attempts")) {
        if (!rotate->is_bool()) refuse(where + ".rotate_acknowledged_attempts", "is true or false");
        if (rotate->as_bool()) c.rotate_attempts = m.boolean("rotate_acknowledged_attempts", true);  // false is left out of the digest
    }
    if (m.get("compact_after_pruned_items")) c.compact_after = count(m, "compact_after_pruned_items");
    if (m.get("compaction_minimum_free_bytes")) c.compact_free_bytes = count(m, "compaction_minimum_free_bytes");
    m.finish();
    if (!aged && (c.acknowledged_age_seconds || c.rotate_attempts || c.compact_after)) refuse(where + ".schema", "is ghimera.delivery-worker/2 for removal by age, rotation and compaction");
    if (aged && !c.acknowledged_age_seconds) refuse(where + ".acknowledged_age_seconds", "is required with ghimera.delivery-worker/2");
    if (!c.compact_after != !c.compact_free_bytes) refuse(where + ".compact_after_pruned_items", "and compaction_minimum_free_bytes go together");
    c.digest = sha256_hex(json::dump(m.out()));
    return c;
}

DeliveryCommandConfig read_delivery_command(const json::Value& raw) {
    Model m(raw, "delivery");
    DeliveryCommandConfig c;
    const bool remote = m.literal("schema", "", {"ghimera.delivery-command/1", "ghimera.delivery-command/2"}, true) == "ghimera.delivery-command/2";
    c.outbox = read_outbox(required(m, "outbox"), "outbox");
    const auto& destination = required(m, "destination");
    if (destination.is_object() && destination.str("schema") == "ghimera.remote-delivery/1") {
        if (!remote) refuse("delivery.schema", "is ghimera.delivery-command/2 to deliver to another machine");
        c.remote = read_remote_delivery(destination, "destination");
    } else {
        c.directory = read_directory_delivery(destination, "destination");
        if (c.directory->directory == c.outbox.directory) refuse("destination.directory", "is another directory than the queue's");
    }
    if ((c.remote ? c.remote->target : c.directory->target) != c.outbox.target) refuse("destination.target", "is the queue's own target");
    c.worker = read_delivery_worker(required(m, "worker"), "worker");
    if (c.worker.max_prunes_per_cycle > c.outbox.max_items) refuse("worker.max_prunes_per_cycle", "is above outbox.max_items");
    c.status_seconds = seconds(m, "status_seconds");
    m.finish();
    return c;
}

// ── the queue ──

DeliveryOutbox::DeliveryOutbox(DeliveryOutboxConfig config, bool create, std::function<double()> clock)
    : config_(std::move(config)), clock_(std::move(clock)) {
    auto db = open(create);
    if (create) {
        db->script("CREATE TABLE metadata(id INTEGER PRIMARY KEY CHECK(id=1),"
                 " schema TEXT NOT NULL,target BLOB NOT NULL,identity TEXT NOT NULL);"
                 "CREATE TABLE items(id TEXT PRIMARY KEY,payload BLOB,"
                 " payload_sha TEXT NOT NULL,payload_bytes INTEGER NOT NULL,"
                 " state TEXT NOT NULL,attempts INTEGER NOT NULL,next_attempt REAL NOT NULL,"
                 " claim TEXT,lease_until REAL NOT NULL,ack BLOB,failure TEXT);"
                 "CREATE TABLE attempts(claim TEXT PRIMARY KEY,item TEXT NOT NULL"
                 " REFERENCES items(id),started REAL NOT NULL,policy TEXT NOT NULL,"
                 " outcome TEXT NOT NULL);"
                 "CREATE INDEX eligible_items ON items(state,next_attempt,lease_until);");
        db->transaction([&] {
            db->query("INSERT INTO metadata VALUES(1,?,?,?)").text("ghimera.delivery-store/1").blob(config_.target.bytes()).text(token()).step();
        });
        db->seal_directory();
    }
    identity_ = identity(*db);
    auto held = db->query("SELECT COUNT(*),COALESCE(SUM(length(payload)),0),COALESCE(MAX(length(payload)),0),COALESCE(MAX(length(ack)),0),"
                          "(SELECT COUNT(*) FROM attempts) FROM items");
    held.step();
    if (held.number(0) > config_.max_items || held.number(1) + held.number(0) * config_.max_ack_bytes > config_.max_total_item_bytes ||
        held.number(2) > config_.max_item_bytes || held.number(3) > config_.max_ack_bytes || held.number(4) > config_.max_attempt_records)
        throw DeliveryRefused("the queue already holds more than its settings allow");
}

std::unique_ptr<PrivateDatabase> DeliveryOutbox::open(bool create) const {
    auto db = std::make_unique<PrivateDatabase>(config_.directory, "outbox.sqlite", config_.database_timeout_seconds, create);
    if (!create && !identity_.empty() && identity(*db) != identity_) throw DeliveryRefused("another queue has taken this one's place");
    return db;
}

std::string DeliveryOutbox::identity(PrivateDatabase& db) const {
    db.check();
    auto row = db.query("SELECT schema,target,identity FROM metadata WHERE id=1");
    if (!row.step() || row.bytes(0) != "ghimera.delivery-store/1" || row.bytes(1) != config_.target.bytes() || row.bytes(2).size() != 32)
        throw DeliveryRefused("the queue in " + config_.directory + " was made for another destination or format");
    return row.bytes(2);
}

double DeliveryOutbox::now() const {
    const auto at = clock_();
    if (!std::isfinite(at) || at < 0) throw DeliveryRefused("the clock gives no usable time");
    return at;
}

void DeliveryOutbox::accepts(const DeliverySink& sink) const {
    if (sink.target() != config_.target) throw DeliveryRefused("the destination is not the one this queue was made for");
    const auto* directory = dynamic_cast<const DirectoryDeliverySink*>(&sink);
    if (directory && directory->config().directory == config_.directory) throw DeliveryRefused("the queue and its destination need separate directories");
}

DeliveryState DeliveryOutbox::enqueue(const std::string& payload, long long max_backlog) {
    const DeliveryItem item{config_.target, delivery_payload(payload)};
    const auto bytes = item.bytes(), id = item.identity();
    if (static_cast<long long>(bytes.size()) > config_.max_item_bytes)
        throw DeliveryRefused("the result is " + std::to_string(bytes.size()) + " bytes, over max_item_bytes=" + std::to_string(config_.max_item_bytes));
    const auto at = now();
    auto db = open();
    db->transaction([&] {
        if (db->query("SELECT 1 FROM items WHERE id=?").text(id).step()) return;
        if (max_backlog) {
            auto pending = db->query("SELECT COUNT(*) FROM items WHERE state IN ('pending','delivering')");
            pending.step();
            if (pending.number(0) >= max_backlog) throw DeliveryRefused("delivery backlog at service limit");
        }
        auto held = db->query("SELECT COUNT(*),COALESCE(SUM(length(payload)),0) FROM items");
        held.step();
        if (held.number(0) >= config_.max_items || held.number(1) + static_cast<long long>(bytes.size()) +
                (held.number(0) + 1) * config_.max_ack_bytes > config_.max_total_item_bytes)
            throw DeliveryRefused("the queue is full");
        db->query("INSERT INTO items VALUES(?,?,?,?,'pending',0,?,NULL,0,NULL,NULL)").text(id).blob(bytes)
            .text(sha256_hex(item.payload)).integer(static_cast<long long>(item.payload.size())).real(at).step();
    });
    return state(*db, id);
}

DeliveryItem DeliveryOutbox::item(PrivateDatabase& db, const std::string& delivery_id) const {
    auto row = db.query("SELECT payload FROM items WHERE id=? AND length(payload)<=?");
    if (!row.text(delivery_id).integer(config_.max_item_bytes).step()) throw DeliveryRefused("the result is not in the queue, or was dropped after delivery");
    const auto bytes = row.bytes(0);
    if (sha256_hex(bytes) != delivery_id) throw DeliveryRefused("the stored result has changed");
    auto found = DeliveryItem::parse(bytes);
    if (found.target != config_.target) throw DeliveryRefused("the stored result is for another destination");
    return found;
}

std::string DeliveryOutbox::result(const std::string& delivery_id) { return item(*open(), delivery_id).payload; }
DeliveryState DeliveryOutbox::state(const std::string& delivery_id) { return state(*open(), delivery_id); }

DeliveryState DeliveryOutbox::state(PrivateDatabase& db, const std::string& delivery_id) const {
    auto row = db.query("SELECT state,attempts,ack,failure,payload IS NOT NULL,payload_sha,payload_bytes"
                        " FROM items WHERE id=? AND (ack IS NULL OR length(ack)<=?)");
    if (!row.text(delivery_id).integer(config_.max_ack_bytes).step()) throw DeliveryRefused("the queue has no such delivery");
    DeliveryState state;
    state.delivery_id = delivery_id;
    state.status = row.bytes(0);
    state.attempts = row.number(1);
    state.last_failure = row.bytes(3);
    state.payload_retained = row.number(4) != 0;
    if (!row.null(2)) {
        state.acknowledged = DeliveryAck::parse(row.bytes(2));
        const auto& ack = *state.acknowledged;
        if (ack.delivery_id != delivery_id || ack.target != config_.target || ack.payload_sha256 != row.bytes(5) || ack.payload_bytes != row.number(6))
            throw DeliveryRefused("the stored acknowledgement is for another result");
    }
    const bool done = state.status == "acknowledged";
    if (done != state.acknowledged.has_value() || (!done && !state.payload_retained)) throw DeliveryRefused("the queue's record of this delivery contradicts itself");
    state.exhausted = !done && state.attempts >= config_.max_attempts;
    return state;
}

// Operator reconciliation reads the receiver ledger even if the attempt
// budget is exhausted. Never write to a destination to discover its state.
DeliveryState DeliveryOutbox::reconcile(const std::string& id, DeliverySink& sink) {
    accepts(sink);
    auto db = open();
    auto before = state(*db, id);
    if (before.acknowledged) return before;
    if (!before.attempts) throw DeliveryRefused("no delivery attempt to reconcile");
    auto ack = sink.lookup(id, DeliveryLimit(config_.delivery_timeout_seconds));
    if (!ack) throw DeliveryRefused("no matching receiver receipt, delivery unchanged");
    ack->binds(item(*db, id));
    const auto bytes = ack->bytes();
    if (static_cast<long long>(bytes.size()) > config_.max_ack_bytes)
        throw DeliveryRefused("the acknowledgement is over max_ack_bytes");
    db->transaction([&] {
        db->query("UPDATE items SET state='acknowledged',claim=NULL,lease_until=0,ack=?,failure=NULL "
                  "WHERE id=? AND attempts=? AND state!='acknowledged' AND lease_until<=?")
            .blob(bytes).text(id).integer(before.attempts).real(now()).step();
        if (db->changes() != 1) throw DeliveryRefused("delivery active or changed, inspect again");
        db->query("UPDATE attempts SET outcome='acknowledged' WHERE rowid=(SELECT MAX(rowid) FROM attempts WHERE item=?)")
            .text(id).step();
        if (db->changes() != 1) throw DeliveryRefused("delivery attempt history missing");
    });
    return state(*db, id);
}

DeliveryQueue DeliveryOutbox::summary() {
    const auto db = open();
    auto row = db->query("SELECT COUNT(*),COALESCE(SUM(state='pending'),0),COALESCE(SUM(state='delivering'),0),COALESCE(SUM(state='acknowledged'),0),"
                         "COALESCE(SUM(state!='acknowledged' AND attempts>=?),0),COALESCE(SUM(length(payload)),0) FROM items");
    row.integer(config_.max_attempts).step();
    return {row.number(0), row.number(1), row.number(2), row.number(3), row.number(4), row.number(5)};
}

std::optional<std::pair<DeliveryItem, std::string>> DeliveryOutbox::claim() {
    const auto at = now();
    auto db = open();
    std::optional<std::pair<DeliveryItem, std::string>> claimed;
    db->transaction([&] {
        // Serialize this check with the claim, including across native dispatch
        // processes sharing the queue. A crashed lease holds capacity until expiry.
        auto live = db->query("SELECT COUNT(*) FROM items WHERE state='delivering' AND lease_until>?");
        live.real(at).step();
        if (live.number(0) >= config_.dispatch_concurrency) return;
        auto next = db->query("SELECT id,attempts FROM items WHERE payload IS NOT NULL AND attempts<?"
                              " AND ((state='pending' AND next_attempt<=?) OR (state='delivering' AND lease_until<=?)) ORDER BY rowid LIMIT 1");
        if (!next.integer(config_.max_attempts).real(at).real(at).step()) return;
        const auto id = next.bytes(0);
        auto tries = db->query("SELECT COUNT(*) FROM attempts");
        tries.step();
        if (tries.number(0) >= config_.max_attempt_records) throw DeliveryRefused("the log of tries is full (max_attempt_records)");
        claimed.emplace(item(*db, id), token());
        db->query("UPDATE items SET state='delivering',attempts=?,claim=?,lease_until=?,failure='uncertain' WHERE id=?")
            .integer(next.number(1) + 1).text(claimed->second).real(at + config_.claim_seconds).text(id).step();
        db->query("INSERT INTO attempts VALUES(?,?,?,?,'uncertain')").text(claimed->second).text(id).real(at).text(config_.digest).step();
    });
    return claimed;
}

DeliveryState DeliveryOutbox::finish(const std::string& delivery_id, const std::string& token, const DeliveryAck* ack, const std::string& failure) {
    const auto at = now();
    auto db = open();
    if (ack) ack->binds(item(*db, delivery_id));
    const auto bytes = ack ? ack->bytes() : "";
    if (static_cast<long long>(bytes.size()) > config_.max_ack_bytes) throw DeliveryRefused("the acknowledgement is over max_ack_bytes");
    db->transaction([&] {
        {
            auto held = db->query("SELECT claim,state FROM items WHERE id=?");
            if (!held.text(delivery_id).step() || held.bytes(0) != token || held.bytes(1) != "delivering")
                throw DeliveryRefused("another try has taken over this delivery");
        }
        auto row = db->query("UPDATE items SET state=?,next_attempt=?,claim=NULL,lease_until=0,ack=?,failure=? WHERE id=?");
        row.text(ack ? "acknowledged" : "pending").real(at + config_.retry_delay_seconds);
        if (ack) row.blob(bytes).null();
        else row.null().text(failure);
        row.text(delivery_id).step();
        db->query("UPDATE attempts SET outcome=? WHERE claim=?").text(ack ? "acknowledged" : failure).text(token).step();
    });
    return state(*db, delivery_id);
}

std::vector<DeliveryState> DeliveryOutbox::dispatch(DeliverySink& sink, const std::atomic<bool>* stopped) {
    accepts(sink);
    std::vector<DeliveryState> completed;
    std::mutex mu;
    long long claims = 0;
    const auto work = [&] {
        for (;;) {
            {
                std::lock_guard lock(mu);
                if (claims >= config_.max_claims_per_dispatch || (stopped && stopped->load())) return;
                ++claims;
            }
            const auto claimed = claim();
            if (!claimed) return;
            const auto& [item, token] = *claimed;
            const auto id = item.identity();
            std::optional<DeliveryAck> ack;
            std::string failure;
            try { ack = sink.deliver(item, DeliveryLimit(config_.delivery_timeout_seconds, stopped)); }
            catch (const DeliveryUnavailable&) { failure = "unavailable"; }
            catch (const DatabaseError&) { failure = "unavailable"; }
            catch (const DeliveryRefused&) { failure = "refused"; }
            catch (const PrivateStoreError&) { failure = "refused"; }
            catch (const std::invalid_argument&) { failure = "refused"; }
            catch (const DeliveryStopped&) { return; }  // the claim stays uncertain until it expires
            auto state = finish(id, token, ack ? &*ack : nullptr, failure);
            std::lock_guard lock(mu);
            completed.push_back(std::move(state));
        }
    };
    std::vector<std::future<void>> workers;
    for (long long i = 0; i < config_.dispatch_concurrency; ++i) workers.push_back(std::async(std::launch::async, work));
    for (auto& worker : workers) worker.wait();
    for (auto& worker : workers) worker.get();
    return completed;
}

std::vector<std::string> DeliveryOutbox::acknowledged(long long limit, const std::string& after, std::optional<double> minimum_age_seconds) {
    if (limit < 1 || limit > config_.max_items || (minimum_age_seconds && !(*minimum_age_seconds >= 0))) throw DeliveryRefused("invalid retention limits");
    const auto db = open();
    long long cursor = 0;
    if (!after.empty()) {
        auto row = db->query("SELECT rowid FROM items WHERE id=?");
        if (!row.text(after).step()) throw DeliveryRefused("the queue has no such delivery");
        cursor = row.number(0);
    }
    // next_attempt was set to the acknowledgement's time plus the retry delay.
    auto rows = db->query("SELECT id FROM items WHERE state='acknowledged' AND payload IS NOT NULL AND rowid>?"
                          " AND (?=0 OR next_attempt-?<=?) ORDER BY rowid LIMIT ?");
    rows.integer(cursor).integer(minimum_age_seconds.has_value()).real(config_.retry_delay_seconds).real(now() - minimum_age_seconds.value_or(0)).integer(limit);
    std::vector<std::string> ids;
    while (rows.step()) ids.push_back(rows.bytes(0));
    return ids;
}

DeliveryState DeliveryOutbox::prune(const std::string& delivery_id, DeliverySink& sink, const std::atomic<bool>* stopped) {
    accepts(sink);
    const auto held = state(delivery_id);
    if (!held.acknowledged) throw DeliveryRefused("an unacknowledged result is not dropped");
    const auto there = sink.lookup(delivery_id, DeliveryLimit(config_.delivery_timeout_seconds, stopped));
    if (!there || *there != *held.acknowledged) throw DeliveryRefused("the destination no longer holds this result as acknowledged");
    auto db = open();
    db->transaction([&] {
        if (state(*db, delivery_id).acknowledged != there) throw DeliveryRefused("only the exact acknowledged result is dropped");
        db->query("UPDATE items SET payload=NULL WHERE id=?").text(delivery_id).step();
    });
    return state(*db, delivery_id);
}

int DeliveryOutbox::rotate_attempts(const std::string& delivery_id) {
    auto db = open();
    int removed = 0;
    db->transaction([&] {
        const auto held = state(*db, delivery_id);
        if (!held.acknowledged || held.payload_retained) throw DeliveryRefused("tries are dropped only after the payload is");
        db->query("DELETE FROM attempts WHERE item=? AND rowid NOT IN (SELECT MAX(rowid) FROM attempts WHERE item=?)").text(delivery_id).text(delivery_id).step();
        removed = db->changes();
    });
    return removed;
}

void DeliveryOutbox::compact(long long minimum_free_bytes) {
    if (minimum_free_bytes < 1) throw DeliveryRefused("compaction needs an allowance of free disk space");
    struct statvfs disk{};
    if (::statvfs(config_.directory.c_str(), &disk) != 0 ||
        static_cast<double>(disk.f_bavail) * static_cast<double>(disk.f_frsize) < static_cast<double>(minimum_free_bytes))
        throw DeliveryUnavailable("too little free disk space to compact the queue");
    auto db = open();
    db->alone([&] { db->script("VACUUM"); });
    db->check();
}

}  // namespace ghn
