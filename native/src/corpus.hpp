// The store of kept evidence: accepted pages as they were read, their passages and the passages'
// vectors, in one private SQLite file that outlives runs. The Python Ghimera (ghimera.corpus) reads
// and writes the same file.
#pragma once
#include <chrono>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "ai.hpp"
#include "model_config.hpp"
#include "json.hpp"
#include "rerank.hpp"
#include "retrieval.hpp"
#include "service.hpp"

struct sqlite3;

namespace ghn::corpus {

using ai::EmbeddingService;
using EncoderMaker = std::function<std::shared_ptr<Encoder>(const EmbeddingService& service)>;

struct EncodingRecovery {
    long long max_calls = 0, max_input_chars = 0, max_stored_bytes = 0;
};

struct CorpusConfig {
    json::Value record;
    std::string directory;
    EmbeddingService encoder, query_encoder;
    long long chunk_chars = 0, overlap_chars = 0, max_documents = 0, max_chunks = 0, max_document_bytes = 0, max_stored_document_bytes = 0;
    long long max_vector_bytes = 0, max_audit_entries = 0, max_audit_bytes = 0, max_encoding_calls = 0, max_encoding_chars = 0;
    long long max_query_chars = 0, max_top_k = 0, search_candidates = 0;
    double minimum_cosine = 0, database_timeout_seconds = 0, operation_timeout_seconds = 0;
    std::optional<EncodingRecovery> recovery;
    std::optional<RerankPolicy> reranking;
    std::string identity() const;         // everything but where the store lies
    std::string recipe_identity() const;  // only what the stored vectors depend on
};
CorpusConfig read_corpus_config(const json::Value& raw);
CorpusConfig load_corpus_config(const std::string& path);

std::string from_base64(const std::string& text);  // either alphabet, padded

// One accepted page, whole, as it was kept.
struct Original {
    json::Value record;
    std::string bytes, id, url, sha256, language, title, text;
};
Original read_original(const json::Value& document);

struct Passage {
    json::Value record;
    std::string document_id, url, language, kind, text;
};
std::vector<Passage> document_passages(const Original& document, const CorpusConfig& config);
// Throws unless the passage stands in this page at the place it names.
void check_passage(const json::Value& passage, const Original& document);

struct Question {
    std::string text;
    long long top_k = 0;
    std::vector<std::string> languages;
    std::optional<HybridPolicy> retrieval;
    PassageReranker* reranker = nullptr;
    RerankInvoker* invoker = nullptr;
    std::function<void(const json::Value& call)> observe;  // told of each new call to the encoder
    json::Value reserved;  // its QueryReservation, when a run wrote it down before asking (query_control)
};

class Corpus {
public:
    explicit Corpus(CorpusConfig config, bool create = false);
    ~Corpus();
    Corpus(const Corpus&) = delete;
    Corpus& operator=(const Corpus&) = delete;

    const CorpusConfig& config() const { return config_; }
    void time_by(std::function<double()> clock) { clock_ = std::move(clock); }  // in seconds, for how long calls took
    std::string id() const;
    long long generation() const;
    void check_ready() const;

    // Keeps the accepted pages of a harvest that are not kept yet. All of them, or none.
    json::Value append(const json::Value& harvest, Encoder& encoder, const std::function<bool()>& cancelled = {});
    // ghimera.corpus-query/1, or /2 when re-ranked. `encoder` is the one for [query_encoder].
    json::Value search(const Question& question, Encoder& encoder);
    // A QueryCorpusBinding: which store in which state a question goes to, and the encoder call it takes.
    json::Value binding(const std::string& text) const;
    // By words alone: no encoder is asked and nothing is written.
    json::Value find_words(const std::string& text, long long top_k, const std::vector<std::string>& languages, const HybridPolicy& policy);
    Original document(const std::string& id) const;

    json::Value status() const;
    std::vector<std::string> problems() const;  // what is not sound, up to 100
    json::Value lost_calls() const;             // encoder calls whose outcome a person must decide on
    // Gives up on one lost call and allows one new one in its place. Returns the recorded decision.
    json::Value decide(const std::string& invocation, const std::string& caller, const std::string& reason);

private:
    struct File;
    struct Snapshot;
    struct Encoded;
    struct Contact;
    using Problem = std::function<void(const std::string&)>;

    void create_tables();
    void open_recovery();
    json::Value recovery_state() const;
    void check_audit_room(long long entries, long long bytes) const;
    std::string start(const std::string& operation, const std::string& kind, const std::string& input_sha, long long calls);
    void finish(const std::string& operation, const std::string& status);
    long long record_call(const std::string& operation, const std::string& purpose, const json::Value& call);
    json::Value intent(const std::string& purpose, const EmbeddingService& service, const std::vector<std::string>& texts, long long generation) const;
    void reserve(const json::Value& intent, const std::string& invocation, const json::Value& admission, long long decision_bytes);
    Contact claim(const json::Value& intent);
    json::Value observe_call(const std::string& invocation) const;
    Encoded acknowledged(const json::Value& intent, const std::string& result, const std::string& sha, long long call_id) const;
    Encoded encode(const std::vector<std::string>& texts, const EmbeddingService& service, Encoder& encoder, const std::string& operation,
                   const std::string& purpose, long long generation, const std::function<void(const json::Value&)>& observe);
    std::vector<double> vector_of(long long passage) const;
    Passage passage(long long id) const;
    const Snapshot& snapshot();
    const LexicalIndex& lexical(const HybridPolicy& policy, long long last_passage);
    void walk(Snapshot* into, const Problem& problem) const;
    long long number(const char* sql) const;

    CorpusConfig config_;
    std::function<double()> clock_ = [] { return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count(); };
    std::unique_ptr<File> file_;
    std::unique_ptr<Snapshot> snapshot_;
    std::optional<LexicalIndex> words_;  // over the passages up to words_to_
    long long words_to_ = 0;
};

}  // namespace ghn::corpus
