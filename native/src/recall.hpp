// Using what the store holds: answering from pages kept in earlier runs before looking for new ones,
// and suggesting pages to fetch again. A kept page's age is unknown, and an earlier acceptance is not
// one for a new question, so every record here says both.
#pragma once
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

#include "corpus.hpp"
#include "rerank_run.hpp"
#include "search.hpp"

namespace ghn::corpus {

// How one store is read, and exactly which store in which state of its settings.
struct ReaderPolicy {
    json::Value record;
    std::string corpus_id, config_sha256;
    EmbeddingService query_encoder;
    long long max_query_chars = 0, max_passage_hits = 0, max_original_bytes = 0, max_response_bytes = 0;
    long long max_pages = 0;  // max_documents of a reader, max_results of a search service
    long long max_title_chars = 0, max_snippet_chars = 0;
    double minimum_cosine = 0, timeout_seconds = 0;
    std::vector<std::string> languages;
    std::optional<HybridPolicy> retrieval;
};
ReaderPolicy read_reader_policy(const json::Value& raw, const std::string& where);  // ghimera.corpus-evidence-config/1
ReaderPolicy read_leads_policy(const json::Value& raw, const std::string& where);   // ghimera.corpus-search/1

class RetainedReader {
public:
    RetainedReader(ReaderPolicy policy, Corpus& corpus, Encoder& query_encoder, PassageReranker* reranker = nullptr);
    // ghimera.corpus-evidence/1: the passages found, their whole pages, and why any was left out.
    json::Value read(const std::string& question, RerankInvoker* invoker = nullptr, const std::function<void(const json::Value&)>& observe = {}, const json::Value& reserved = {}) const;
    const ReaderPolicy& policy() const { return policy_; }
    json::Value binding(const std::string& question) const { return corpus_.binding(question); }
    bool reranks() const { return corpus_.config().reranking.has_value(); }

private:
    ReaderPolicy policy_;
    Corpus& corpus_;
    Encoder& encoder_;
    PassageReranker* reranker_;
};

// research.retained_evidence
struct ReusePolicy {
    json::Value record;
    ReaderPolicy reader;
    long long max_queries = 0, max_input_chars = 0, max_snapshot_bytes = 0, max_source_documents = 0;
    bool assess_before_discovery = false;  // for the research loop: judge what was found before any search
};
ReusePolicy read_reuse_policy(const json::Value& raw, const std::string& where);

// Writes each question to the store down in the run's log before it is asked, and what came back.
class QuestionLog {
public:
    struct Turn {
        json::Value kept;      // the answer that is on record, else null
        json::Value reserved;  // the QueryReservation it is asked under
        std::optional<RerankDecision> reranking;
    };
    virtual ~QuestionLog() = default;
    virtual Turn before(const RetainedReader& reader, const std::string& question) = 0;
    virtual void after(const json::Value& bundle) = 0;  // null: the store did not answer
};

// One research question's use of the store: its own allowance of questions, and a report that a later
// run can go on from without asking again.
class Recall {
public:
    Recall(ReusePolicy policy, const RetainedReader& reader, std::string intent, RunReranking* reranking = nullptr, const json::Value& earlier = {});
    // Only checks and reads such a report, without the store.
    Recall(ReusePolicy policy, std::string intent, RunReranking* reranking, const json::Value& report);
    void ask(const std::string& question, std::optional<RerankDecision> decision = {}, QuestionLog* log = nullptr);
    json::Value report() const;     // ghimera.research-retrieval/1, or /2 with re-ranking
    json::Value originals() const;  // each page once, tied to the question that found it, for the research graph
    json::Value notices() const;    // what an answer has to say about each page: kept, of unknown age

private:
    void take_up(const json::Value& earlier);
    void admit(const json::Value& bundle) const;

    ReusePolicy policy_;
    const RetainedReader* reader_;
    std::string intent_;
    RunReranking* reranking_;
    json::Array observations_, bundles_;
};

struct Leads {
    json::Value record;  // ghimera.corpus-leads/1
    std::vector<SearchHit> hits;
};
Leads find_leads(const ReaderPolicy& policy, Corpus& corpus, Encoder& query_encoder, const std::string& question, long long limit, long long max_bytes,
                 PassageReranker* reranker = nullptr, RerankInvoker* invoker = nullptr, const json::Value& reserved = {});

// An open store and the encoder for questions to it, for the search engines of a run (--store).
struct Library {
    Library(CorpusConfig config, const EncoderMaker& make) : corpus(std::move(config)), query_encoder(make(corpus.config().query_encoder)) {}
    Corpus corpus;
    std::shared_ptr<Encoder> query_encoder;
    std::mutex mu;
};
std::shared_ptr<const SearchEngine> store_engine(const json::Value& raw, const std::string& where, std::shared_ptr<Library> library);

}  // namespace ghn::corpus
