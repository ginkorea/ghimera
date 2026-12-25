#include "corpus.hpp"

#include <sqlite3.h>
#include <sys/random.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>
#include <map>
#include <set>

#include "ai_client.hpp"
#include "private_store.hpp"
#include "scoring.hpp"
#include "util.hpp"

namespace ghn::corpus {

using json::Value;

namespace {

constexpr char kStore[] = "ghimera.corpus-store/1";

std::string new_id() {
    unsigned char bytes[16];
    if (getrandom(bytes, sizeof bytes, 0) != sizeof bytes) throw CorpusError("no random numbers for a new identity");
    return hex(bytes, sizeof bytes);
}

std::vector<double> unit(const std::vector<double>& vector) {
    double scale = 0;
    for (const auto v : vector) {
        if (!std::isfinite(v)) throw CorpusError("a vector holds a number that is not finite");
        scale = std::max(scale, std::fabs(v));
    }
    if (scale == 0) throw CorpusError("a vector of zeros has no direction");
    std::vector<double> squares;  // scaled first, so that large numbers cannot overflow
    for (const auto v : vector) squares.push_back((v / scale) * (v / scale));
    const auto norm = std::sqrt(ai::exact_sum(squares));
    auto out = vector;
    for (auto& v : out) v = v / scale / norm;
    return out;
}

// These scores are serialized into evidence bundles. Contracting the
// multiply and add on some CPUs changes the digest of the same search.
#if defined(__GNUC__) && !defined(__clang__)
__attribute__((optimize("fp-contract=off")))
#endif
double cosine(const std::vector<double>& a, const std::vector<double>& b) {
#ifdef __clang__
#pragma clang fp contract(off)
#endif
    double sum = 0;
    for (size_t i = 0; i < a.size(); ++i) sum += a[i] * b[i];
    return std::clamp(sum, -1.0, 1.0);
}

std::string pack(const std::vector<double>& vector) {
    std::string out(vector.size() * 8, '\0');
    std::memcpy(out.data(), vector.data(), out.size());  // little-endian, as every machine this runs on
    return out;
}

std::vector<double> unpack(const std::string& bytes) {
    std::vector<double> out(bytes.size() / 8);
    std::memcpy(out.data(), bytes.data(), out.size() * 8);
    return out;
}

const Value& field(const Value& record, const char* key) {
    const auto* value = record.is_object() ? record.find(key) : nullptr;
    if (!value) throw CorpusError(std::string("a stored record has no ") + key);
    return *value;
}

Value text_or_null(Sql& row, int i) { return row.null(i) ? Value() : Value(row.bytes(i)); }

std::vector<std::string> strings(const Value& list) {
    std::vector<std::string> out;
    for (const auto& one : list.as_array()) out.push_back(one.as_string());
    return out;
}

bool same_space(const EmbeddingService& ours, const Value& service) {
    return service.str("model_id") == ours.model_id && service.str("revision") == ours.revision &&
           service.integer("dimensions") == ours.dimensions && service.str("text_prefix") == ours.text_prefix;
}

std::string config_identity(Value record) {
    record.erase("directory");
    return record_digest(record);
}

class Clock {
public:
    explicit Clock(double seconds) : limit_(seconds) {}
    double passed() const { return std::chrono::duration<double>(std::chrono::steady_clock::now() - start_).count(); }
    void check() const { if (passed() > limit_) throw CorpusError("operation_timeout_seconds has passed"); }

private:
    std::chrono::steady_clock::time_point start_ = std::chrono::steady_clock::now();
    double limit_;
};

}  // namespace

struct Corpus::File : PrivateDatabase {
    File(const CorpusConfig& config, bool create) : PrivateDatabase(place(config.directory, create), "corpus.sqlite", config.database_timeout_seconds, create) {}
    static const std::string& place(const std::string& directory, bool create) {
        if (create && exists(directory, "")) throw CorpusError("there is something at " + directory + " already");
        if (!create && !exists(directory, "corpus.sqlite")) throw CorpusError("there is no store at " + directory);
        return directory;
    }

    // One program at a time adds pages or pays for vectors.
    class Writer {
    public:
        explicit Writer(File& file) : file_(file) {
            if (!file.take_writer()) throw CorpusError("another program is adding to this store now");
        }
        ~Writer() { file_.release_writer(); }
        Writer(const Writer&) = delete;
        Writer& operator=(const Writer&) = delete;

    private:
        File& file_;
    };

    template <class Work>
    auto within(Work&& work) {
        std::optional<decltype(work())> result;
        transaction([&] { result.emplace(work()); });
        return std::move(*result);
    }
};

struct Corpus::Snapshot {
    long long generation = 0;
    std::vector<long long> ids;
    std::vector<float> units;  // one row for each passage; the exact cosine is taken from the file again
};

struct Corpus::Encoded {
    std::vector<std::vector<double>> vectors;
    Value call, recovery;
    long long call_id = 0;
};

struct Corpus::Contact {
    std::string invocation;
    std::optional<Encoded> done;  // answered before: nothing is asked again
};

Corpus::Corpus(CorpusConfig config, bool create) : config_(std::move(config)), file_(std::make_unique<File>(config_, create)) {
    if (create) create_tables();
    Sql row(file_->db(), "SELECT schema,policy FROM state WHERE id=1");
    if (!row.step() || row.bytes(0) != kStore) throw CorpusError("this file is not a store of kept pages");
    if (row.bytes(1) != config_.recipe_identity())
        throw CorpusError("this store was made with another encoder model, prefix or passage length, and its vectors cannot be mixed");
    id();
    if (number("SELECT count(*) FROM documents") > config_.max_documents || number("SELECT count(*) FROM chunks") > config_.max_chunks ||
        number("SELECT coalesce(sum(length(payload)),0) FROM documents") > config_.max_stored_document_bytes ||
        number("SELECT coalesce(sum(length(vector)),0) FROM chunks") > config_.max_vector_bytes)
        throw CorpusError("the store already holds more than the limits of this file allow");
    open_recovery();
}

Corpus::~Corpus() = default;

void Corpus::create_tables() {
    file_->transaction([&] {
        file_->script(
            "CREATE TABLE state(id INTEGER PRIMARY KEY CHECK(id=1), schema TEXT NOT NULL, policy TEXT NOT NULL,"
            " generation INTEGER NOT NULL, recipe BLOB NOT NULL, corpus_id TEXT NOT NULL);"
            "CREATE TABLE documents(id TEXT PRIMARY KEY, payload BLOB NOT NULL);"
            "CREATE TABLE chunks(id INTEGER PRIMARY KEY, document_id TEXT NOT NULL REFERENCES documents(id), payload BLOB NOT NULL,"
            " vector BLOB NOT NULL, vector_sha TEXT NOT NULL, encoding_id INTEGER NOT NULL REFERENCES calls(id), batch_index INTEGER NOT NULL);"
            "CREATE TABLE operations(id TEXT PRIMARY KEY, kind TEXT NOT NULL, input_sha TEXT NOT NULL, status TEXT NOT NULL,"
            " reserved_entries INTEGER NOT NULL, reserved_bytes INTEGER NOT NULL);"
            "CREATE TABLE calls(id INTEGER PRIMARY KEY, operation TEXT NOT NULL REFERENCES operations(id), purpose TEXT NOT NULL, payload BLOB NOT NULL)");
        Sql(file_->db(), "INSERT INTO state VALUES(1,?,?,0,?,?)").text(kStore).text(config_.recipe_identity()).blob(record_json(config_.record)).text(new_id()).step();
    });
    file_->seal_directory();
}

void Corpus::open_recovery() {
    const bool there = number("SELECT count(*) FROM sqlite_master WHERE type='table' AND name='encoding_invocations'");
    if (!config_.recovery) {
        if (there) throw CorpusError("this store records each encoder call before it is made, so its file keeps encoding_recovery");
        return;
    }
    if (!there)
        file_->transaction([&] {
            file_->script(
                "CREATE TABLE encoding_invocations(id TEXT PRIMARY KEY, intent BLOB NOT NULL, input_chars INTEGER NOT NULL, status TEXT NOT NULL,"
                " reserved_bytes INTEGER NOT NULL, result BLOB, result_sha TEXT, call_id INTEGER REFERENCES calls(id));"
                "CREATE TABLE encoding_admissions(invocation TEXT PRIMARY KEY REFERENCES encoding_invocations(id),"
                " payload BLOB NOT NULL, payload_sha TEXT NOT NULL);"
                "CREATE TABLE encoding_decisions(id TEXT PRIMARY KEY, original_invocation TEXT NOT NULL UNIQUE REFERENCES encoding_invocations(id),"
                " attempt TEXT NOT NULL UNIQUE REFERENCES encoding_invocations(id), payload BLOB NOT NULL, consumed INTEGER NOT NULL CHECK(consumed IN (0,1)))");
        });
    recovery_state();
}

long long Corpus::number(const char* sql) const {
    Sql row(file_->db(), sql);
    return row.step() ? row.number(0) : 0;
}

std::string Corpus::id() const {
    Sql row(file_->db(), "SELECT corpus_id FROM state WHERE id=1");
    const auto value = row.step() ? row.bytes(0) : "";
    if (value.size() != 32 || value.find_first_not_of("0123456789abcdef") != std::string::npos) throw CorpusError("the store has lost its identity");
    return value;
}

long long Corpus::generation() const { return number("SELECT generation FROM state WHERE id=1"); }

void Corpus::check_ready() const { file_->check(); }

// ── what each call to the encoder may use, and what became of it ─────────────────────────────

Value Corpus::recovery_state() const {
    Sql row(file_->db(), "SELECT count(*),coalesce(sum(input_chars),0),coalesce(sum(reserved_bytes),0),coalesce(sum(status='acknowledged'),0),"
                       "coalesce(sum(status='unknown'),0) FROM encoding_invocations");
    row.step();
    const auto calls = row.number(0), chars = row.number(1);
    const auto bytes = row.number(2) + number("SELECT (SELECT coalesce(sum(length(payload)),0) FROM encoding_admissions)"
                                                  "+(SELECT coalesce(sum(length(payload)),0) FROM encoding_decisions)");
    if (calls > config_.recovery->max_calls || chars > config_.recovery->max_input_chars || bytes > config_.recovery->max_stored_bytes)
        throw CorpusError("the store's encoder calls so far are over the limits in encoding_recovery");
    return object({{"schema", "ghimera.encoding-recovery-state/1"}, {"reserved_calls", calls}, {"reserved_input_chars", chars},
                   {"stored_bytes", bytes}, {"acknowledged", row.number(3)}, {"unresolved", row.number(4)}});
}

void Corpus::check_audit_room(long long entries, long long bytes) const {
    Sql calls(file_->db(), "SELECT count(*),coalesce(sum(length(payload)),0) FROM calls");
    Sql operations(file_->db(), "SELECT count(*),coalesce(sum(reserved_entries),0),coalesce(sum(reserved_bytes),0) FROM operations");
    calls.step();
    operations.step();
    entries += calls.number(0) + operations.number(0) + operations.number(1);
    bytes += calls.number(1) + operations.number(2);
    if (config_.recovery) {
        entries += number("SELECT count(*) FROM encoding_decisions");
        bytes += number("SELECT coalesce(sum(length(payload)),0) FROM encoding_decisions");
    }
    if (entries > config_.max_audit_entries || bytes > config_.max_audit_bytes)
        throw CorpusError("the store's record of its own work has no room left: max_audit_entries or max_audit_bytes");
}

// Goes on with a reserved operation that was cut off. One that is over gets a new id: only its record was lost.
std::string Corpus::start(const std::string& wanted, const std::string& kind, const std::string& input_sha, long long calls) {
    auto operation = wanted;
    const auto room = [](const EmbeddingService& s, long long more) {
        return static_cast<long long>(record_json(s.record).size()) + more + s.http.max_response_bytes;
    };
    const auto each = std::max(room(config_.encoder, 1024 + 70 * config_.encoder.max_batch_texts), room(config_.query_encoder, 1094));
    file_->transaction([&] {
        Sql held(file_->db(), "SELECT kind,input_sha,status FROM operations WHERE id=?");
        if (held.text(operation).step()) {
            if (held.bytes(0) == kind && held.bytes(1) == input_sha && held.bytes(2) == "pending") return;
            operation = new_id();
        }
        check_audit_room(calls + 1, calls * each);
        Sql(file_->db(), "INSERT INTO operations VALUES(?,?,?,'pending',?,?)").text(operation).text(kind).text(input_sha).integer(calls).integer(calls * each).step();
    });
    return operation;
}

void Corpus::finish(const std::string& operation, const std::string& status) {
    Sql(file_->db(), "UPDATE operations SET status=?,reserved_entries=0,reserved_bytes=0 WHERE id=?").text(status).text(operation).step();
}

long long Corpus::record_call(const std::string& operation, const std::string& purpose, const Value& call) {
    const auto data = record_json(call);
    Sql held(file_->db(), "SELECT 1 FROM operations WHERE id=? AND status='pending' AND reserved_entries>0 AND reserved_bytes>=?");
    if (!held.text(operation).integer(static_cast<long long>(data.size())).step()) throw CorpusError("an encoder call has no room set aside for its record");
    Sql(file_->db(), "INSERT INTO calls(operation,purpose,payload) VALUES(?,?,?)").text(operation).text(purpose).blob(data).step();
    const auto id = sqlite3_last_insert_rowid(file_->db());
    Sql(file_->db(), "UPDATE operations SET reserved_entries=reserved_entries-1,reserved_bytes=reserved_bytes-? WHERE id=?")
        .integer(static_cast<long long>(data.size())).text(operation).step();
    return id;
}

Value Corpus::intent(const std::string& purpose, const EmbeddingService& service, const std::vector<std::string>& texts, long long generation) const {
    auto list = Value::array();
    for (const auto& text : texts) list.push(text);
    return object({{"schema", "ghimera.encoding-intent/1"}, {"corpus_id", id()}, {"generation", generation}, {"purpose", purpose},
                   {"service", service.record}, {"texts", std::move(list)}, {"request_sha256", sha256_hex(ai::encoding_request(service, texts))}});
}

Value Corpus::binding(const std::string& text) const {
    if (!config_.recovery) throw CorpusError("a question that is written down before it is asked needs the store's encoding_recovery");
    const auto at = generation();
    return object({{"configuration", config_.record}, {"corpus_id", id()}, {"generation", at},
                   {"encoding_invocation_sha256", record_digest(intent("query", config_.query_encoder, {text}, at))}});
}

// Room for the whole answer is set aside before the encoder is asked.
void Corpus::reserve(const Value& intent, const std::string& invocation, const Value& admission, long long decision_bytes) {
    const auto& admitted = *field(admission, "configuration").find("encoding_recovery");
    const auto state = recovery_state();
    const auto payload = record_json(intent), admitted_as = record_json(admission);
    const auto service = ai::read_embedding_service(field(intent, "service"), "service");
    const auto texts = strings(field(intent, "texts"));
    const auto chars = ai::encoding_chars(service, texts);
    const auto bytes = static_cast<long long>(payload.size()) +
                       std::max(service.http.max_response_bytes, service.dimensions * static_cast<long long>(texts.size()) * 32) +
                       static_cast<long long>(record_json(service.record).size()) + 2048 + 70 * service.max_batch_texts;
    if (state.integer("reserved_calls") + 1 > admitted.integer("max_calls") ||
        state.integer("reserved_input_chars") + chars > admitted.integer("max_input_chars") ||
        state.integer("stored_bytes") + bytes + static_cast<long long>(admitted_as.size()) + decision_bytes > admitted.integer("max_stored_bytes"))
        throw CorpusError("the store may make no more encoder calls: max_calls, max_input_chars or max_stored_bytes of encoding_recovery");
    Sql(file_->db(), "INSERT INTO encoding_invocations VALUES(?,?,?,'unknown',?,NULL,NULL,NULL)").text(invocation).blob(payload).integer(chars).integer(bytes).step();
    Sql(file_->db(), "INSERT INTO encoding_admissions VALUES(?,?,?)").text(invocation).blob(admitted_as).text(sha256_hex(admitted_as)).step();
}

// Under which record these texts may be sent now, or what came back when they were sent before. A call
// that got no answer is not made again until a person has decided on it.
Corpus::Contact Corpus::claim(const Value& intent) {
    return file_->within([&]() -> Contact {
        const auto payload = record_json(intent), first = sha256_hex(payload);
        for (auto invocation = first;;) {
            Sql row(file_->db(), "SELECT intent,status,result,result_sha,call_id FROM encoding_invocations WHERE id=?");
            if (!row.text(invocation).step()) {
                if (invocation != first) throw CorpusError("a recorded decision names an encoder call that is not recorded");
                reserve(intent, invocation, object({{"schema", "ghimera.encoding-admission/1"}, {"configuration", config_.record}}), 0);
                return {invocation, {}};
            }
            if (row.bytes(0) != payload) throw CorpusError("the record of an encoder call has changed");
            if (row.bytes(1) == "acknowledged") {
                auto done = acknowledged(intent, row.bytes(2), row.bytes(3), row.number(4));
                done.recovery = object({{"schema", "ghimera.encoding-recovery-evidence/1"}, {"invocation_sha256", invocation},
                                        {"original_call_id", done.call_id}, {"generation", intent.integer("generation")}, {"reused", true}});
                return {invocation, std::move(done)};
            }
            Sql decided(file_->db(), "SELECT id,attempt,payload,consumed FROM encoding_decisions WHERE original_invocation=?");
            if (!decided.text(invocation).step())
                throw CorpusError("an earlier encoder call for the same texts " + std::string(row.bytes(1) == "unknown" ? "has no known outcome" : "failed") +
                                  ", and it is not repeated by itself: decide on call " + invocation);
            const auto decision = decided.bytes(2);
            if (sha256_hex(decision) != decided.bytes(0)) throw CorpusError("a recorded decision has changed");
            if (config_identity(field(field(field(json::parse(decision), "observed"), "admission"), "configuration")) != config_.identity())
                throw CorpusError("the decision on an encoder call was made under other settings of this store");
            invocation = decided.bytes(1);
            if (!decided.number(3)) {
                Sql(file_->db(), "UPDATE encoding_decisions SET consumed=1 WHERE id=?").text(decided.bytes(0)).step();
                return {invocation, {}};
            }
        }
    });
}

Corpus::Encoded Corpus::acknowledged(const Value& intent, const std::string& result, const std::string& sha, long long call_id) const {
    if (sha256_hex(result) != sha) throw CorpusError("a kept answer of the encoder has changed");
    const auto batch = json::parse(result);
    Encoded out;
    out.call = field(batch, "call");
    out.call_id = call_id;
    for (const auto& row : field(batch, "vectors").as_array()) {
        auto& vector = out.vectors.emplace_back();
        for (const auto& v : row.as_array()) vector.push_back(v.as_number());
    }
    const auto service = ai::read_embedding_service(field(intent, "service"), "service");
    const auto texts = strings(field(intent, "texts"));
    Sql row(file_->db(), "SELECT payload FROM calls WHERE id=?");
    if (out.vectors.size() != texts.size() || !(field(out.call, "service") == service.record) || out.call.str("request_sha256") != intent.str("request_sha256") ||
        !(field(out.call, "input_sha256") == *ai::encoding_record(service, texts, "").find("input_sha256")) || !row.integer(call_id).step() || !(json::parse(row.bytes(0)) == out.call))
        throw CorpusError("a kept answer of the encoder is not the one to its recorded call");
    return out;
}

Corpus::Encoded Corpus::encode(const std::vector<std::string>& texts, const EmbeddingService& service, Encoder& encoder, const std::string& operation,
                               const std::string& purpose, long long generation, const std::function<void(const Value&)>& observe) {
    const auto body = ai::encoding_request(service, texts);
    const auto chars = ai::encoding_chars(service, texts);
    if (static_cast<long long>(texts.size()) > service.max_batch_texts || chars > service.max_input_chars || static_cast<long long>(body.size()) > service.http.max_request_bytes)
        throw CorpusError("one encoder call would be over max_batch_texts, max_input_chars or max_request_bytes");
    Value asked;
    std::string invocation;
    if (config_.recovery) {
        asked = intent(purpose, service, texts, generation);
        auto contact = claim(asked);
        if (contact.done) return std::move(*contact.done);
        invocation = contact.invocation;
    }
    const auto began = clock_();
    Encoded out;
    const auto call = [&](bool answered, const char* outcome) {
        const auto seen = encoder.last_call();
        auto out = ai::encoding_record(service, texts, answered ? body : "");
        if (answered && seen.is_object())
            for (const auto* key : {"response_sha256", "response_bytes", "status", "usage"}) if (const auto* v = seen.find(key)) out.set(key, *v);
        out.set("latency_seconds", std::max(0.0, clock_() - began));
        out.set("outcome", outcome);
        out.set("telemetry", answered ? "observed" : "unavailable");
        return out;
    };
    try {
        for (const auto& row : encoder.encode(texts, purpose == "query")) out.vectors.emplace_back(row.begin(), row.end());
        if (out.vectors.size() != texts.size()) throw AiError("model_output_invalid", "the encoder did not answer each text with one vector");
        for (const auto& vector : out.vectors) {
            if (static_cast<long long>(vector.size()) != service.dimensions) throw AiError("model_output_invalid", "the encoder's vectors do not have the declared dimensions");
            unit(vector);
        }
    } catch (...) {
        const auto seen = encoder.last_call();
        const bool answered = seen.is_object() && seen.find("status") && seen.find("status")->is_int();
        const auto refused = call(answered, "refused");
        file_->transaction([&] {
            record_call(operation, purpose, refused);
            // An answer that was seen and is no use is a failure; anything else may still have been paid for.
            if (!invocation.empty() && answered) Sql(file_->db(), "UPDATE encoding_invocations SET status='refused' WHERE id=? AND status='unknown'").text(invocation).step();
        });
        if (observe) observe(refused);
        throw;
    }
    out.call = call(true, "success");
    file_->transaction([&] {
        out.call_id = record_call(operation, purpose, out.call);
        if (invocation.empty()) return;
        auto rows = Value::array();
        for (const auto& vector : out.vectors) rows.push(json::Array(vector.begin(), vector.end()));
        const auto result = record_json(object({{"vectors", std::move(rows)}, {"call", out.call}}));
        const auto bytes = static_cast<long long>(record_json(asked).size() + result.size());
        Sql row(file_->db(), "UPDATE encoding_invocations SET status='acknowledged',reserved_bytes=?1,result=?2,result_sha=?3,call_id=?4"
                           " WHERE id=?5 AND status='unknown' AND reserved_bytes>=?1");
        row.integer(bytes).blob(result).text(sha256_hex(result)).integer(out.call_id).text(invocation).step();
        if (sqlite3_changes(file_->db()) != 1) throw CorpusError("the encoder's answer does not fit the room set aside for it");
        out.recovery = object({{"schema", "ghimera.encoding-recovery-evidence/1"}, {"invocation_sha256", invocation}, {"original_call_id", out.call_id},
                               {"generation", generation}, {"reused", false}});
    });
    if (observe) observe(out.call);
    return out;
}

// ── keeping pages ──────────────────────────────────────────────────────────────────────────

Value Corpus::append(const Value& harvest, Encoder& encoder, const std::function<bool()>& cancelled) {
    const auto schema = harvest.str("schema");
    const auto* documents = harvest.find("documents");
    if ((schema != "chimera.harvest/1" && schema != "chimera.harvest/2") || !documents || !documents->is_array())
        throw CorpusError("this is not a harvest (chimera.harvest/1 or /2)");
    file_->check();
    const File::Writer writer(*file_);
    const auto had_documents = number("SELECT count(*) FROM documents"), had_passages = number("SELECT count(*) FROM chunks");
    auto bytes = number("SELECT coalesce(sum(length(payload)),0) FROM documents");
    std::vector<Original> added;
    std::vector<Passage> passages;
    std::set<std::string> seen;
    for (const auto& one : documents->as_array()) {
        auto page = read_original(one);
        if (!seen.insert(page.id).second) continue;
        if (Sql(file_->db(), "SELECT 1 FROM documents WHERE id=?").text(page.id).step()) {
            document(page.id);
            continue;
        }
        if (static_cast<long long>(page.bytes.size()) > config_.max_document_bytes) throw CorpusError(page.url + " is over max_document_bytes");
        bytes += static_cast<long long>(page.bytes.size());
        auto cuts = document_passages(page, config_);
        std::move(cuts.begin(), cuts.end(), std::back_inserter(passages));
        added.push_back(std::move(page));
    }
    if (had_documents + static_cast<long long>(added.size()) > config_.max_documents || bytes > config_.max_stored_document_bytes ||
        had_passages + static_cast<long long>(passages.size()) > config_.max_chunks ||
        number("SELECT coalesce(sum(length(vector)),0) FROM chunks") + static_cast<long long>(passages.size()) * config_.encoder.dimensions * 8 > config_.max_vector_bytes)
        throw CorpusError("the store has no room for these pages: max_documents, max_stored_document_bytes, max_chunks or max_vector_bytes");

    std::vector<std::vector<std::string>> batches;
    const auto prefix = static_cast<long long>(py_len(config_.encoder.text_prefix));
    long long size = 0, total = 0;
    for (const auto& p : passages) {
        const auto chars = prefix + static_cast<long long>(py_len(p.text));
        if (chars > config_.encoder.max_input_chars) throw CorpusError("one passage is over encoder.max_input_chars");
        if (batches.empty() || static_cast<long long>(batches.back().size()) == config_.encoder.max_batch_texts || size + chars > config_.encoder.max_input_chars) {
            batches.emplace_back();
            size = 0;
        }
        batches.back().push_back(p.text);
        size += chars;
        total += chars;
    }
    if (static_cast<long long>(batches.size()) > config_.max_encoding_calls || total > config_.max_encoding_chars)
        throw CorpusError("these pages need more encoder calls than max_encoding_calls_per_append or max_encoding_chars_per_append allows");

    const auto operation = new_id(), harvest_sha = record_digest(harvest);
    const auto generation = this->generation();
    start(operation, "append", harvest_sha, static_cast<long long>(batches.size()));
    auto calls = Value::array(), recovery = Value::array();
    try {
        const Clock clock(config_.operation_timeout_seconds);
        struct Made { std::vector<double> vector; long long call, position; };
        std::vector<Made> made;
        for (const auto& texts : batches) {
            clock.check();
            if (cancelled && cancelled()) throw CorpusError("stopped; what was paid for is kept and is used again");
            auto got = encode(texts, config_.encoder, encoder, operation, "passage", generation, {});
            calls.push(got.call);
            if (!got.recovery.is_null()) recovery.push(got.recovery);
            for (size_t i = 0; i < got.vectors.size(); ++i) made.push_back({std::move(got.vectors[i]), got.call_id, static_cast<long long>(i)});
        }
        file_->transaction([&] {
            for (const auto& page : added) Sql(file_->db(), "INSERT INTO documents VALUES(?,?)").text(page.id).blob(page.bytes).step();
            for (size_t i = 0; i < passages.size(); ++i) {
                const auto vector = pack(made[i].vector);
                Sql(file_->db(), "INSERT INTO chunks(document_id,payload,vector,vector_sha,encoding_id,batch_index) VALUES(?,?,?,?,?,?)")
                    .text(passages[i].document_id).blob(record_json(passages[i].record)).blob(vector).text(sha256_hex(vector)).integer(made[i].call).integer(made[i].position).step();
            }
            if (!added.empty()) file_->script("UPDATE state SET generation=generation+1 WHERE id=1");
            finish(operation, "committed");
        });
    } catch (...) {
        finish(operation, cancelled && cancelled() ? "cancelled" : "refused");
        throw;
    }
    snapshot_.reset();
    auto receipt = object({{"schema", "ghimera.corpus-receipt/1"}, {"corpus_id", id()}, {"harvest_sha256", harvest_sha}, {"config_sha256", config_.identity()},
                           {"generation", this->generation()}, {"added_documents", added.size()}, {"added_passages", passages.size()},
                           {"total_documents", had_documents + static_cast<long long>(added.size())},
                           {"total_passages", had_passages + static_cast<long long>(passages.size())}, {"encoding_calls", std::move(calls)}});
    if (recovery.size()) receipt.set("encoding_recovery", std::move(recovery));
    return receipt;
}

// ── reading back ───────────────────────────────────────────────────────────────────────────

Original Corpus::document(const std::string& id) const {
    file_->check();
    Sql row(file_->db(), "SELECT payload FROM documents WHERE id=? AND length(payload)<=?");
    if (!row.text(id).integer(config_.max_document_bytes).step()) throw CorpusError("no kept page " + id + " within max_document_bytes");
    const auto bytes = row.bytes(0);
    if (sha256_hex(bytes) != id) throw CorpusError("a kept page has changed: " + id);
    return read_original(json::parse(bytes));
}

Passage Corpus::passage(long long id) const {
    Sql row(file_->db(), "SELECT payload FROM chunks WHERE id=? AND length(payload)<=?");
    if (!row.integer(id).integer(config_.max_document_bytes).step()) throw CorpusError("no kept passage " + std::to_string(id));
    Passage p;
    p.record = json::parse(row.bytes(0));
    p.document_id = p.record.str("document_id");
    p.url = p.record.str("source_url");
    p.language = p.record.str("language");
    p.kind = p.record.str("kind");
    p.text = p.record.str("text");
    check_passage(p.record, document(p.document_id));
    return p;
}

std::vector<double> Corpus::vector_of(long long passage) const {
    Sql row(file_->db(), "SELECT vector,vector_sha FROM chunks WHERE id=?");
    if (!row.integer(passage).step() || sha256_hex(row.bytes(0)) != row.bytes(1)) throw CorpusError("a kept vector has changed");
    return unit(unpack(row.bytes(0)));
}

// Every passage against its page, its vector and the encoder call that made it, in one reading of the
// file. `problem` may throw, to stop at the first.
void Corpus::walk(Snapshot* into, const Problem& problem) const {
    const auto attempt = [&](const std::string& what, const auto& work) {
        std::string wrong;
        try { work(); } catch (const std::exception& e) { wrong = what + ": " + e.what(); }
        if (!wrong.empty()) problem(wrong);
    };
    file_->check();
    file_->script("BEGIN");
    struct End { File& file; ~End() { sqlite3_exec(file.db(), "ROLLBACK", nullptr, nullptr, nullptr); } } end{*file_};
    if (into) into->generation = generation();
    if (number("SELECT count(*) FROM chunks") > config_.max_chunks || number("SELECT coalesce(sum(length(vector)),0) FROM chunks") > config_.max_vector_bytes)
        problem("the store holds more passages than max_chunks or max_vector_bytes");
    std::map<long long, std::string> answers;  // by call: the file has no index for it, and each look would read every answer
    if (config_.recovery)
        for (Sql row(file_->db(), "SELECT call_id,id FROM encoding_invocations WHERE status='acknowledged'"); row.step();) answers[row.number(0)] = row.bytes(1);
    std::string page_id;
    std::set<std::string> cuts;
    long long call_id = 0;
    Value call;
    std::optional<Encoded> kept;
    Sql row(file_->db(), "SELECT id,document_id,payload,vector,vector_sha,encoding_id,batch_index FROM chunks ORDER BY id");
    while (row.step()) {
        const auto id = row.number(0);
        attempt("passage " + std::to_string(id), [&] {
            const auto payload = row.bytes(2), bytes = row.bytes(3);
            if (sha256_hex(bytes) != row.bytes(4)) throw CorpusError("its vector has changed");
            const auto vector = unpack(bytes);
            if (static_cast<long long>(bytes.size()) != config_.encoder.dimensions * 8) throw CorpusError("its vector does not have the encoder's dimensions");
            const auto direction = unit(vector);
            if (row.bytes(1) != page_id) {
                page_id.clear();
                cuts.clear();
                for (const auto& cut : document_passages(document(row.bytes(1)), config_)) cuts.insert(record_json(cut.record));
                page_id = row.bytes(1);
            }
            if (!cuts.count(payload)) throw CorpusError("it does not stand in the page it names");
            if (row.number(5) != call_id) {
                call_id = 0;
                kept.reset();
                Sql made(file_->db(), "SELECT payload FROM calls WHERE id=?");
                if (!made.integer(row.number(5)).step()) throw CorpusError("there is no record of the call that made its vector");
                call = json::parse(made.bytes(0));
                if (const auto found = answers.find(row.number(5)); found != answers.end()) {
                    Sql answer(file_->db(), "SELECT intent,result,result_sha FROM encoding_invocations WHERE id=?");
                    answer.text(found->second).step();
                    kept = acknowledged(json::parse(answer.bytes(0)), answer.bytes(1), answer.bytes(2), row.number(5));
                }
                call_id = row.number(5);
            }
            const auto& inputs = field(call, "input_sha256").as_array();
            const auto position = static_cast<size_t>(row.number(6));
            if (call.str("outcome") != "success" || !same_space(config_.encoder, field(call, "service")) || position >= inputs.size() ||
                inputs[position].as_string() != sha256_hex(config_.encoder.text_prefix + json::parse(payload).str("text")))
                throw CorpusError("its vector was made from another text or by another model");
            if (kept && kept->vectors.at(position) != vector) throw CorpusError("its vector is not the one the encoder answered");
            if (!into) return;
            into->ids.push_back(id);
            into->units.insert(into->units.end(), direction.begin(), direction.end());
        });
    }
}

const Corpus::Snapshot& Corpus::snapshot() {
    if (snapshot_ && snapshot_->generation == generation()) return *snapshot_;
    auto built = std::make_unique<Snapshot>();
    walk(built.get(), [](const std::string& what) { throw CorpusError("the store is not sound: " + what); });
    snapshot_ = std::move(built);
    return *snapshot_;
}

// Passages are only ever added, so the last one says which are meant.
const LexicalIndex& Corpus::lexical(const HybridPolicy& policy, long long last_passage) {
    if (words_ && words_to_ == last_passage && words_->policy() == policy) return *words_;
    std::vector<std::pair<long long, std::string>> texts;
    Sql row(file_->db(), "SELECT id,payload FROM chunks WHERE id<=? ORDER BY id LIMIT ?");
    row.integer(last_passage).integer(policy.max_passages + 1);
    while (row.step()) texts.emplace_back(row.number(0), json::parse(row.bytes(1)).str("text"));
    words_to_ = last_passage;
    return words_.emplace(policy, texts);
}

Value Corpus::search(const Question& q, Encoder& encoder) {
    if (py_strip(q.text).empty() || static_cast<long long>(py_len(q.text)) > config_.max_query_chars) throw CorpusError("the question is empty or over max_query_chars");
    if (q.top_k < 1 || q.top_k > config_.max_top_k) throw CorpusError("ask for 1 to max_top_k passages");
    if (q.retrieval && q.retrieval->vector_candidates > config_.search_candidates) throw CorpusError("retrieval.vector_candidates is over search_candidates of the store");
    std::unique_ptr<PassageReranker> own;
    auto* reranker = q.reranker;
    if (config_.reranking) {
        if (!q.retrieval) throw CorpusError("re-ranking needs the merged ranking by words and meaning");
        if (!reranker) reranker = (own = make_reranker(*config_.reranking)).get();
        if (!(reranker->policy() == *config_.reranking)) throw CorpusError("the reranker is not the one this store declares");
    } else if (reranker) throw CorpusError("this store declares no re-ranking");
    file_->check();
    if (q.invoker) q.invoker->admit(config_, id(), q.text, *q.retrieval, {});
    const auto question_sha = sha256_hex(q.text);
    const auto operation = start(q.reserved.is_null() ? new_id() : q.reserved.str("operation_id"), "query", question_sha, 1);
    try {
        const Clock clock(config_.operation_timeout_seconds);
        // Everything that can be refused is refused before the question's vector is paid for.
        const auto& held = snapshot();
        const auto generation = held.generation;
        if (!q.reserved.is_null() && field(q.reserved, "corpus").integer("generation") != generation) throw CorpusError("the store has grown since the question was written down");
        if (q.invoker) q.invoker->admit(config_, id(), q.text, *q.retrieval, generation);
        const auto* words = q.retrieval ? &lexical(*q.retrieval, held.ids.empty() ? 0 : held.ids.back()) : nullptr;
        if (words) words->admit_query(q.text);
        if (reranker && !(q.invoker && q.invoker->replaying())) {
            reranker->prepare();
            if (!(reranker->policy() == *config_.reranking)) throw CorpusError("the reranker is not the one this store declares");
        }
        clock.check();
        Encoded encoded;
        {
            std::optional<File::Writer> writer;
            if (config_.recovery) writer.emplace(*file_);
            encoded = encode({q.text}, config_.query_encoder, encoder, operation, "query", generation, q.observe);
        }
        const auto direction = unit(encoded.vectors.front());
        const auto width = direction.size();
        std::vector<std::pair<double, long long>> near;
        for (size_t i = 0; i < held.ids.size(); ++i) {
            double score = 0;
            for (size_t k = 0; k < width; ++k) score += direction[k] * static_cast<double>(held.units[i * width + k]);
            near.emplace_back(-score, held.ids[i]);
        }
        const auto wanted = std::min(near.size(), static_cast<size_t>(q.retrieval ? q.retrieval->vector_candidates : config_.search_candidates));
        std::partial_sort(near.begin(), near.begin() + static_cast<long>(wanted), near.end());
        near.resize(wanted);
        std::vector<std::pair<long long, double>> found;  // in the order they are offered
        for (auto& [score, id] : near) score = -cosine(direction, vector_of(id));
        std::sort(near.begin(), near.end());
        for (const auto& [score, id] : near) found.emplace_back(id, -score);
        Value ranking;
        if (words) {
            std::vector<long long> order;
            for (const auto& [id, _] : found) order.push_back(id);
            const auto merged = words->merge(q.text, order);
            ranking = merged.record();
            found.clear();
            for (const auto& row : merged.rows) found.emplace_back(row.passage, cosine(direction, vector_of(row.passage)));
        }
        clock.check();
        auto hits = Value::array();
        const auto hit = [&](long long id, double score, const Passage& p) { return object({{"passage_id", id}, {"cosine", score}, {"passage", p.record}}); };
        Value learned, proof;
        if (reranker) {
            std::map<long long, Value> all;
            std::vector<RerankCandidate> candidates;
            for (const auto& [id, score] : found) {
                const auto p = passage(id);
                all[id] = hit(id, score, p);
                candidates.push_back({id, p.document_id, record_digest(p.record), p.text, p.language, score});
            }
            const auto request = rerank_request(*config_.reranking, id(), config_.identity(), generation, q.text, std::move(candidates));
            Value scores;
            if (q.invoker) {
                auto scored = q.invoker->score(request, *reranker, config_, ranking);
                scores = std::move(scored.scores);
                proof = std::move(scored.evidence);
            } else scores = reranker->score(request);
            const auto chosen = choose_reranked(request, scores, q.top_k, config_.minimum_cosine, q.languages);
            learned = chosen.record;
            for (const auto id : chosen.selected) hits.push(all.at(id));
        } else
            for (const auto& [id, score] : found) {
                if (static_cast<long long>(hits.size()) == q.top_k) break;
                if (score < config_.minimum_cosine) continue;
                const auto p = passage(id);
                if (q.languages.empty() || std::count(q.languages.begin(), q.languages.end(), p.language)) hits.push(hit(id, score, p));
            }
        auto result = object({{"schema", reranker ? "ghimera.corpus-query/2" : "ghimera.corpus-query/1"}, {"corpus_id", id()}, {"config_sha256", config_.identity()},
                              {"generation", generation}, {"query_sha256", question_sha}, {"encoding_call", encoded.call}});
        if (!encoded.recovery.is_null()) result.set("encoding_recovery", encoded.recovery);
        result.set("hits", std::move(hits));
        result.set("approximate", true);  // the record type knows no other value
        if (!ranking.is_null()) result.set("retrieval", std::move(ranking));
        if (!learned.is_null()) result.set("reranking", std::move(learned));
        if (!proof.is_null()) result.set("reranking_run", std::move(proof));
        finish(operation, "committed");
        return result;
    } catch (...) {
        finish(operation, "refused");
        throw;
    }
}

Value Corpus::find_words(const std::string& text, long long top_k, const std::vector<std::string>& languages, const HybridPolicy& policy) {
    if (py_strip(text).empty() || static_cast<long long>(py_len(text)) > config_.max_query_chars) throw CorpusError("the question is empty or over max_query_chars");
    if (top_k < 1 || top_k > config_.max_top_k) throw CorpusError("ask for 1 to max_top_k passages");
    file_->check();
    const auto now = generation();
    auto hits = Value::array();
    for (const auto& [id, score] : lexical(policy, number("SELECT coalesce(max(id),0) FROM chunks")).search(text)) {
        if (static_cast<long long>(hits.size()) == top_k) break;
        const auto p = passage(id);
        if (languages.empty() || std::count(languages.begin(), languages.end(), p.language))
            hits.push(object({{"passage_id", id}, {"lexical_score", score}, {"passage", p.record}}));
    }
    return object({{"schema", "ghimera.corpus-words/1"}, {"corpus_id", id()}, {"config_sha256", config_.identity()}, {"generation", now},
                   {"query_sha256", sha256_hex(text)}, {"policy", policy.record}, {"hits", std::move(hits)}});
}

// ── what a person asks about the store ─────────────────────────────────────────────────────

Value Corpus::status() const {
    file_->check();
    const auto grouped = [&](const char* sql) {
        auto out = Value::object();
        for (Sql row(file_->db(), sql); row.step();) out.set(row.bytes(0), row.number(1));
        return out;
    };
    auto out = object({{"schema", "ghimera.corpus-status/1"}, {"corpus_id", id()}, {"config_sha256", config_.identity()}, {"generation", generation()},
                       {"documents", number("SELECT count(*) FROM documents")}, {"passages", number("SELECT count(*) FROM chunks")},
                       {"document_bytes", number("SELECT coalesce(sum(length(payload)),0) FROM documents")},
                       {"vector_bytes", number("SELECT coalesce(sum(length(vector)),0) FROM chunks")},
                       {"limits", object({{"documents", config_.max_documents}, {"passages", config_.max_chunks},
                                          {"document_bytes", config_.max_stored_document_bytes}, {"vector_bytes", config_.max_vector_bytes}})},
                       {"passages_by_language", grouped("SELECT json_extract(CAST(payload AS TEXT),'$.language') AS l,count(*) FROM chunks GROUP BY l ORDER BY 2 DESC,1")},
                       {"passages_by_kind", grouped("SELECT json_extract(CAST(payload AS TEXT),'$.kind') AS k,count(*) FROM chunks GROUP BY k ORDER BY 2 DESC,1")},
                       {"operations", grouped("SELECT kind||' '||status AS o,count(*) FROM operations GROUP BY o ORDER BY 1")},
                       {"encoder_calls", number("SELECT count(*) FROM calls")}});
    if (config_.recovery) {
        out.set("encoding_recovery", recovery_state());
        out.set("calls_to_decide_on", lost_calls().size());
    }
    return out;
}

std::vector<std::string> Corpus::problems() const {
    struct Enough {};
    std::vector<std::string> found;
    const auto note = [&](const std::string& what) {
        if (found.size() == 100) throw Enough{};
        found.push_back(what);
    };
    try {
        for (Sql row(file_->db(), "PRAGMA integrity_check(20)"); row.step();)
            if (const auto line = row.bytes(0); line != "ok") note("database: " + line);
        for (Sql row(file_->db(), "PRAGMA foreign_key_check"); row.step();) note("database: a row of " + row.bytes(0) + " names something that is not there");
        for (Sql row(file_->db(), "SELECT id,(SELECT count(*) FROM chunks WHERE document_id=documents.id) FROM documents ORDER BY rowid"); row.step();) try {
            const auto expected = document_passages(document(row.bytes(0)), config_).size();
            if (static_cast<long long>(expected) != row.number(1))
                note("page " + row.bytes(0) + ": it has " + std::to_string(expected) + " passages and " + std::to_string(row.number(1)) + " are kept");
        } catch (const std::exception& e) { note("page " + row.bytes(0) + ": " + e.what()); }
        walk(nullptr, note);
        if (config_.recovery)
            for (Sql row(file_->db(), "SELECT id FROM encoding_invocations ORDER BY rowid"); row.step();) try {
                observe_call(row.bytes(0));
            } catch (const std::exception& e) { note("encoder call " + row.bytes(0) + ": " + e.what()); }
        if (config_.reranking)
            if (const auto what = artifact_problem(*config_.reranking); !what.empty()) note("re-ranking model: " + what);
    } catch (const Enough&) {}
    return found;
}

// ghimera.encoding-observation/1: all that is known of one recorded call, checked against its records.
Value Corpus::observe_call(const std::string& invocation) const {
    Sql row(file_->db(), "SELECT intent,status,reserved_bytes,result,result_sha,call_id,input_chars FROM encoding_invocations WHERE id=?");
    if (!row.text(invocation).step()) throw CorpusError("no encoder call " + invocation + " is recorded");
    const auto intent = json::parse(row.bytes(0));
    const auto status = row.bytes(1);
    const auto service = ai::read_embedding_service(field(intent, "service"), "service");
    const auto texts = strings(field(intent, "texts"));
    if (intent.str("corpus_id") != id() || ai::encoding_chars(service, texts) != row.number(6) || intent.str("request_sha256") != sha256_hex(ai::encoding_request(service, texts)))
        throw CorpusError("its record is about another store or other texts");
    if (status == "acknowledged") acknowledged(intent, row.bytes(3), row.bytes(4), row.number(5));
    else if (!row.null(3) || !row.null(4) || !row.null(5)) throw CorpusError("it has an answer and is not marked as answered");
    Value admission;
    Sql admitted(file_->db(), "SELECT payload,payload_sha FROM encoding_admissions WHERE invocation=?");
    if (admitted.text(invocation).step()) {
        if (sha256_hex(admitted.bytes(0)) != admitted.bytes(1)) throw CorpusError("the limits it was made under have changed");
        admission = json::parse(admitted.bytes(0));
    }
    Sql outgoing(file_->db(), "SELECT id FROM encoding_decisions WHERE original_invocation=?"), incoming(file_->db(), "SELECT id,payload,consumed FROM encoding_decisions WHERE attempt=?");
    const bool decided = outgoing.text(invocation).step(), attempt = incoming.text(invocation).step();
    auto identity = sha256_hex(row.bytes(0));
    if (attempt) {
        const auto decision = json::parse(incoming.bytes(1));
        const auto& observed = field(decision, "observed");
        if (sha256_hex(incoming.bytes(1)) != incoming.bytes(0) || !(field(observed, "intent") == intent) || !(field(observed, "admission") == admission))
            throw CorpusError("the decision that allowed it has changed");
        identity = record_digest(object({{"schema", "ghimera.encoding-attempt/1"}, {"original_invocation_sha256", field(observed, "invocation_sha256")},
                                         {"decision_sha256", incoming.bytes(0)}, {"admission_sha256", record_digest(admission)}, {"intent", intent}}));
    }
    if (identity != invocation) throw CorpusError("its name is not that of its record");
    return object({{"schema", "ghimera.encoding-observation/1"}, {"invocation_sha256", invocation}, {"intent", intent}, {"status", status},
                   {"reserved_bytes", row.number(2)}, {"result_sha256", text_or_null(row, 4)}, {"original_call_id", row.null(5) ? Value() : Value(row.number(5))},
                   {"admission", admission}, {"outgoing_decision_sha256", decided ? Value(outgoing.bytes(0)) : Value()},
                   {"attempt_consumed", attempt ? Value(incoming.number(2) != 0) : Value()}, {"current_generation", generation()}, {"reservations", recovery_state()}});
}

Value Corpus::lost_calls() const {
    auto out = Value::array();
    if (!config_.recovery) return out;
    const auto now = generation();
    Sql row(file_->db(), "SELECT id,intent,status,input_chars FROM encoding_invocations WHERE status<>'acknowledged'"
                       " AND id NOT IN (SELECT original_invocation FROM encoding_decisions) AND id NOT IN (SELECT attempt FROM encoding_decisions WHERE consumed=0) ORDER BY rowid");
    while (row.step()) {
        const auto intent = json::parse(row.bytes(1));
        // Once other pages were added, the same texts are asked for anew and the old call is history.
        if (intent.integer("generation") != now) continue;
        out.push(object({{"call", row.bytes(0)}, {"outcome", row.bytes(2) == "unknown" ? "unknown" : "failed"}, {"for", intent.str("purpose")},
                         {"texts", field(intent, "texts").size()}, {"characters", row.number(3)}, {"begins", py_prefix(field(intent, "texts").as_array().front().as_string(), 60)}}));
    }
    return out;
}

Value Corpus::decide(const std::string& invocation, const std::string& caller, const std::string& reason) {
    if (!config_.recovery) throw CorpusError("this store has no encoding_recovery, so it records no calls to decide on");
    if (py_strip(caller).empty() || py_strip(reason).empty()) throw CorpusError("a decision names who made it and why");
    const File::Writer writer(*file_);
    return file_->within([&] {
        const auto observed = observe_call(invocation);
        const auto& intent = field(observed, "intent");
        const auto& admission = field(observed, "admission");
        if (observed.str("status") == "acknowledged") throw CorpusError("that call was answered; there is nothing to decide");
        if (!field(observed, "outgoing_decision_sha256").is_null()) throw CorpusError("that call was decided on already");
        if (field(observed, "attempt_consumed") == Value(false)) throw CorpusError("that call was allowed and has not been made yet");
        if (admission.is_null()) throw CorpusError("the limits that call was made under were not recorded, so no new one can be allowed");
        if (config_identity(field(admission, "configuration")) != config_.identity()) throw CorpusError("the store's settings changed since that call");
        if (intent.integer("generation") != generation()) throw CorpusError("pages were added since that call, so it needs no decision: the texts are asked for anew");
        auto decision = object({{"schema", "ghimera.encoding-reconciliation/1"}, {"action", "abandon_and_authorize_new_attempt"}, {"caller", caller},
                                {"reason", reason}, {"observed", observed}, {"observed_sha256", record_digest(observed)}});
        const auto payload = record_json(decision), sha = sha256_hex(payload);
        const auto attempt = record_digest(object({{"schema", "ghimera.encoding-attempt/1"}, {"original_invocation_sha256", invocation}, {"decision_sha256", sha},
                                                   {"admission_sha256", record_digest(admission)}, {"intent", intent}}));
        check_audit_room(1, static_cast<long long>(payload.size()));
        reserve(intent, attempt, admission, static_cast<long long>(payload.size()));
        Sql(file_->db(), "INSERT INTO encoding_decisions VALUES(?,?,?,?,0)").text(sha).text(invocation).text(attempt).blob(payload).step();
        return decision;
    });
}

}  // namespace ghn::corpus
