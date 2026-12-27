// `ghimera-native delivery ...`, and the collector's own files as queue entries.
#include <openssl/evp.h>

#include <filesystem>
#include <ostream>

#include "delivery.hpp"
#include "rx.hpp"
#include "util.hpp"
#include "worker.hpp"

namespace ghn {

namespace {

constexpr const char* kUsage =
    "usage: ghimera-native delivery VERB --config FILE [--max-config-bytes N]\n"
    "  create               make the queue and the local results store the file names, where they do not exist yet\n"
    "  run                  deliver what is queued until SIGTERM or SIGINT, one status line every status_seconds\n"
    "  enqueue RESULT...    put finished results (JSON files) in the queue\n"
    "  reconcile ID         confirm a receiver receipt without sending again\n"
    "  status [ID]          the queue's counts, or one delivery's state\n"
    "  result ID            print one result from the local results store, or from the queue\n"
    "  unpack --out DIR     write the collector's files out of the local results store, each under its own name\n";

std::string base64_bytes(const std::string& text) {
    if (text.size() % 4) throw DeliveryRefused("a feed object's body is not base64");
    std::string out(text.size() / 4 * 3 + 1, '\0');
    const int n = EVP_DecodeBlock(reinterpret_cast<unsigned char*>(out.data()), reinterpret_cast<const unsigned char*>(text.data()), static_cast<int>(text.size()));
    if (n < 0) throw DeliveryRefused("a feed object's body is not base64");
    out.resize(static_cast<size_t>(n) - (ends_with(text, "==") ? 2 : ends_with(text, "=") ? 1 : 0));
    return out;
}

struct FeedObject {
    std::string key, body;
};

// The file inside a ghimera.feed-object/1 result; nothing for another kind of result.
std::optional<FeedObject> feed_object(const std::string& payload) {
    const auto object = json::parse(payload);
    if (object.str("schema") != "ghimera.feed-object/1") return std::nullopt;
    FeedObject file{object.str("key"), base64_bytes(object.str("body_base64"))};
    static const Regex name(R"(\A(?:(?!\.{1,2}/)[A-Za-z0-9._~=-]+/)*(?!\.{1,2}\z)[A-Za-z0-9._~=-]+\z)");
    if (!name.search(file.key)) throw DeliveryRefused("a feed object's name is not a plain relative path");
    if (sha256_hex(file.body) != object.str("sha256")) throw DeliveryRefused("a feed object's body does not match its digest");
    return file;
}

int unpack(DirectoryDeliverySink& store, const std::string& directory, const std::function<void(const json::Value&)>& say) {
    DirectoryStore out(directory);
    long long written = 0, held = 0, skipped = 0, conflicts = 0, refused = 0;
    store.each([&](const DeliveryItem& item) {
        std::optional<FeedObject> file;
        try { file = feed_object(item.payload); } catch (const DeliveryRefused&) { ++refused; return; }
        if (!file) ++skipped;
        else if (out.put_new(file->key, file->body, "")) ++written;
        else if (sha256_hex(out.read(file->key)) == sha256_hex(file->body)) ++held;
        else ++conflicts;
    });
    auto v = json::Value::object();
    v.set("written", written);
    v.set("already_there", held);
    v.set("not_files", skipped);
    v.set("conflicts", conflicts);
    v.set("refused", refused);
    say(v);
    return conflicts || refused ? 1 : 0;
}

int deliver_until_stopped(const DeliveryCommandConfig& config, DeliveryOutbox& outbox, DeliverySink& sink, const std::atomic<bool>& stop,
                          const std::function<void(const json::Value&)>& say) {
    DeliveryWorker worker(config.worker, outbox, sink);
    worker.start();
    for (auto next = std::chrono::steady_clock::now(); worker.running() && !stop;) {
        if (std::chrono::steady_clock::now() >= next) {
            say(worker.status());
            next += std::chrono::duration_cast<std::chrono::steady_clock::duration>(std::chrono::duration<double>(std::min(config.status_seconds, 1e8)));
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    worker.stop();
    const auto last = worker.status();
    say(last);
    return last.str("phase") == "failed" ? 2 : 0;
}

}  // namespace

DeliveryCommandConfig load_delivery_file(const std::string& path, long long max_bytes) {
    std::error_code error;
    const auto size = std::filesystem::file_size(path, error);
    if (error) throw DeliveryUnavailable("cannot read " + path);
    if (max_bytes < 1 || size > static_cast<uintmax_t>(max_bytes)) throw DeliveryRefused(path + " is over " + std::to_string(max_bytes) + " bytes");
    return read_delivery_command(toml_to_json(read_file(path)));
}

int delivery_command(const std::vector<std::string>& arguments, const std::atomic<bool>& stop, std::ostream& out) {
    const auto say = [&](const json::Value& v) { out << json::dump(v) << std::endl; };
    const auto refused = [&](const std::string& what, const std::string& detail) {
        auto v = json::Value::object();
        v.set("event", "error");
        v.set("what", what);
        v.set("detail", detail);
        say(v);
        return 2;
    };
    std::string verb, path, directory;
    long long max_bytes = 65536;
    std::vector<std::string> names;
    for (size_t i = 0; i < arguments.size(); ++i) {
        const auto& a = arguments[i];
        if (a == "--config" || a == "--max-config-bytes" || a == "--out") {
            if (++i >= arguments.size()) return refused("delivery_arguments_invalid", a + " needs a value");
            if (a == "--config") path = arguments[i];
            else if (a == "--out") directory = arguments[i];
            else max_bytes = std::atoll(arguments[i].c_str());
        } else if (starts_with(a, "--")) return refused("delivery_arguments_invalid", "unknown option");
        else if (verb.empty()) verb = a;
        else names.push_back(a);
    }
    if (verb.empty() || path.empty()) {
        out << kUsage;
        return 2;
    }
    try {
        const auto config = load_delivery_file(path, max_bytes);
        if (verb == "create") {
            if (!PrivateDatabase::exists(config.outbox.directory, "outbox.sqlite")) DeliveryOutbox(config.outbox, true);
            if (config.directory && !PrivateDatabase::exists(config.directory->directory, "results.sqlite")) DirectoryDeliverySink(*config.directory, true);
        }
        if (verb == "unpack") {
            if (!config.directory || directory.empty()) return refused("delivery_arguments_invalid", "unpack needs --out DIR and a local results store");
            DirectoryDeliverySink store(*config.directory);
            return unpack(store, directory, say);
        }
        DeliveryOutbox outbox(config.outbox);
        if (verb == "create" || (verb == "status" && names.empty())) {
            say(outbox.summary().value());
        } else if (verb == "status" && names.size() == 1) {
            say(outbox.state(names.front()).value());
        } else if (verb == "result" && names.size() == 1) {
            const DeliveryLimit limit(config.outbox.delivery_timeout_seconds);
            std::optional<DirectoryDeliverySink> store;
            if (config.directory) store.emplace(*config.directory);
            out << (store && store->lookup(names.front(), limit) ? store->result(names.front()) : outbox.result(names.front())) << std::endl;
        } else if (verb == "enqueue" && !names.empty()) {
            for (const auto& name : names) say(outbox.enqueue(read_file(name)).value());
        } else if ((verb == "run" && names.empty()) || (verb == "reconcile" && names.size() == 1)) {
            CurlServiceWire wire;
            std::unique_ptr<DeliverySink> sink;
            if (config.remote) sink = std::make_unique<RemoteDeliverySink>(*config.remote, wire);
            else sink = std::make_unique<DirectoryDeliverySink>(*config.directory);
            if (verb == "reconcile") say(outbox.reconcile(names.front(), *sink).value());
            else return deliver_until_stopped(config, outbox, *sink, stop, say);
        } else {
            return refused("delivery_arguments_invalid", "see ghimera-native delivery");
        }
        return 0;
    } catch (const DeliveryUnavailable& e) {
        return refused("delivery_io_failed", e.what());
    } catch (const DatabaseError& e) {
        return refused("delivery_io_failed", e.what());
    } catch (const std::exception& e) {
        return refused("delivery_input_invalid", e.what());
    }
}

// ── the collector's own files ──

QueueStore::QueueStore(DeliveryOutboxConfig config, bool leaves_machine) : outbox_(std::move(config)), leaves_machine_(leaves_machine) {}

json::Value QueueStore::status() {
    // Admission is advisory. The insert transaction enforces the limit even
    // when a separate sender or another producer changes the queue in between.
    const auto limit = limit_ ? limit_() : 0;
    std::lock_guard lock(mu_);
    const auto now = std::chrono::steady_clock::now();
    if (now >= refresh_) {
        try { queue_ = outbox_.summary(); }
        catch (const std::exception&) {
            auto error = json::Value::object();
            error.set("reason", "delivery_unavailable");
            return error;
        }
        refresh_ = now + std::chrono::milliseconds(250);
    }
    auto report = queue_.value();
    report.set("max_items", outbox_.config().max_items);
    report.set("dispatch_concurrency", outbox_.config().dispatch_concurrency);
    report.set("max_backlog", limit);
    if (limit && queue_.delivering + queue_.pending >= limit) report.set("reason", "delivery_backpressure");
    else if (queue_.items >= outbox_.config().max_items) report.set("reason", "delivery_capacity");
    return report;
}

std::string QueueStore::describe() const { return "queue:" + outbox_.config().target.id + "@" + outbox_.config().target.revision; }

bool QueueStore::put_new(const std::string& key, const std::string& payload, const std::string& content_type) {
    auto object = json::Value::object();
    object.set("schema", "ghimera.feed-object/1");
    object.set("key", key);
    object.set("content_type", content_type);
    object.set("sha256", sha256_hex(payload));
    object.set("body_base64", base64_encode(payload));
    DeliveryState state;
    try { state = outbox_.enqueue(json::dump(object), limit_ ? limit_() : 0); }
    catch (const DeliveryRefused& e) { throw SinkRefused("store_failed", e.what()); }
    std::lock_guard lock(mu_);
    refresh_ = {};
    // Reading back proves the queue holds it; one delivered and dropped before is proved by its record.
    auto& entry = entries_[key];
    entry = {state.delivery_id, state.payload_retained ? "" : payload, entry.unread + 1};
    return state.attempts == 0 && state.status == "pending";
}

std::string QueueStore::read(const std::string& key) {
    Entry entry;
    {
        std::lock_guard lock(mu_);
        const auto found = entries_.find(key);
        if (found == entries_.end()) throw SinkRefused("readback_failed", key + " was not put in the queue by this program");
        entry = found->second;
        if (--found->second.unread == 0) entries_.erase(found);
    }
    if (!entry.dropped_payload.empty()) return entry.dropped_payload;
    try { return feed_object(outbox_.result(entry.delivery_id))->body; }
    catch (const DeliveryRefused& e) { throw SinkRefused("readback_failed", e.what()); }
}

bool QueueStore::put_new_file(const std::string& key, std::FILE* data, uint64_t bytes, const std::string& digest, const std::string& content_type) {
    if (bytes > static_cast<uint64_t>(outbox_.config().max_item_bytes)) throw SinkRefused("store_failed", key + " is over the queue's max_item_bytes");
    const auto body = read_file_at(data, 0, bytes);
    if (body.size() != bytes || sha256_hex(body) != digest) throw SinkRefused("store_failed", key + " changed while it was put in the queue");
    return put_new(key, body, content_type);
}

std::string QueueStore::read_sha256(const std::string& key, uint64_t) { return sha256_hex(read(key)); }

}  // namespace ghn
