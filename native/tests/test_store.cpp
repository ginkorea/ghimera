// The store of kept evidence, against a store and answers made by the Python Ghimera
// (tools/generate-store-fixture.py). Encoders and relevance models are stand-ins; nothing is contacted.
#include <sqlite3.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <deque>
#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <map>
#include <sstream>

#include "fake_service.hpp"
#ifdef GHN_ONNX
#include "page_inference.hpp"
#endif
#include "spec.hpp"
#include "recall.hpp"
#include "record_shapes.hpp"
#include "search_history.hpp"
#include "store_command.hpp"
#include "testing.hpp"
#include "util.hpp"

using namespace ghn;
using namespace ghn::corpus;
using json::Value;

namespace {

std::string fixture(const std::string& name) {
    const auto bytes = read_file(std::string(GHN_FIXTURES) + "/store/" + name);
    return ends_with(name, ".gz") ? gunzip(bytes) : bytes;
}
Value fixture_json(const std::string& name) { return json::parse(fixture(name)); }

std::string scratch() {
    char name[] = "/tmp/ghn-store-XXXXXX";
    return mkdtemp(name);
}

Value settings(const std::string& directory, const std::vector<std::pair<std::string, Value>>& changes = {}) {
    auto raw = fixture_json("config.json");
    raw.set("directory", directory);
    for (const auto& [key, value] : changes) raw.set(key, value);
    return raw;
}

void place(const std::string& directory, const std::string& name) {
    make_dirs(directory);
    write_file_atomic(directory + "/corpus.sqlite", fixture(name));
}

// The same stand-in as the fixture's: a vector is the start of its text's digest.
struct Digests : Encoder {
    explicit Digests(const EmbeddingService& service) : prefix(service.text_prefix), size(static_cast<size_t>(service.dimensions)) {}
    std::string prefix;
    size_t size;
    std::vector<std::vector<std::string>> asked;
    int fail_at = 0, status = 200;  // the call that fails; 0 as status: no answer was seen
    Value wire;
    std::vector<std::vector<float>> encode(const std::vector<std::string>& texts, bool) override {
        asked.push_back(texts);
        wire = {};
        if (static_cast<int>(asked.size()) == fail_at) {
            if (status) wire = object({{"status", status}, {"response_sha256", sha256_hex("busy")}, {"response_bytes", 4}, {"usage", Value()}});
            throw AiError("model_unavailable", "the encoder failed");
        }
        wire = object({{"status", 200}, {"response_sha256", sha256_hex("{}")}, {"response_bytes", 2}, {"usage", object({{"prompt_tokens", 4}, {"total_tokens", 4}, {"completion_tokens", 0}})}});
        std::vector<std::vector<float>> out;
        for (const auto& text : texts) {
            const auto digest = sha256_hex(prefix + text);
            auto& row = out.emplace_back();
            for (size_t i = 0; i < size; ++i) row.push_back((static_cast<float>(std::stoi(digest.substr(2 * i, 2), nullptr, 16)) - 127.5f) / 128);
        }
        return out;
    }
    size_t dimensions() const override { return size; }
    std::string identity() const override { return "stand-in"; }
    Value last_call() const override { return wire; }
};

struct Kept {  // the Python store, opened here
    std::string directory = scratch() + "/store";
    Corpus corpus;
    Digests passages, questions;
    explicit Kept(const std::string& name = "python.sqlite.gz", const std::vector<std::pair<std::string, Value>>& changes = {})
        : corpus((place(directory, name), read_corpus_config(settings(directory, changes)))), passages(corpus.config().encoder), questions(corpus.config().query_encoder) {}
};

HybridPolicy hybrid(long long vector_candidates, long long lexical_candidates) {
    auto raw = *fixture_json("expected.json").find("questions")->as_array().front().find("retrieval")->find("policy");
    raw.set("vector_candidates", vector_candidates);
    raw.set("lexical_candidates", lexical_candidates);
    return read_hybrid(raw, "retrieval");
}

bool near(const Value& a, const Value& b) {
    if (a.is_number() && b.is_number()) return std::fabs(a.as_number() - b.as_number()) <= 1e-12 * std::max(1.0, std::fabs(b.as_number()));
    if (a.kind() != b.kind() || a.size() != b.size()) return false;
    if (a.is_array()) {
        for (size_t i = 0; i < a.size(); ++i) if (!near(a.as_array()[i], b.as_array()[i])) return false;
        return true;
    }
    if (a.is_object()) {
        for (const auto& [key, value] : a.members()) if (const auto* other = b.find(key); !other || !near(value, *other)) return false;
        return true;
    }
    return a == b;
}

std::string failure(const std::function<void()>& work) {
    try { work(); } catch (const std::exception& e) { return e.what(); }
    return "";
}
bool says(const std::string& text, const std::string& part) {
    if (text.find(part) != std::string::npos) return true;
    std::cerr << "  said: " << text << "\n";
    return false;
}

std::vector<std::vector<std::string>> table(const std::string& directory, const std::string& sql) {
    sqlite3* db = nullptr;
    sqlite3_open((directory + "/corpus.sqlite").c_str(), &db);
    std::vector<std::vector<std::string>> rows;
    sqlite3_stmt* s = nullptr;
    if (sqlite3_prepare_v2(db, sql.c_str(), -1, &s, nullptr) != SQLITE_OK) throw std::runtime_error(sqlite3_errmsg(db));
    while (sqlite3_step(s) == SQLITE_ROW) {
        auto& row = rows.emplace_back();
        for (int i = 0; i < sqlite3_column_count(s); ++i) {
            const auto* data = static_cast<const char*>(sqlite3_column_blob(s, i));
            row.push_back(data ? std::string(data, static_cast<size_t>(sqlite3_column_bytes(s, i))) : "");
        }
    }
    sqlite3_finalize(s);
    sqlite3_close(db);
    return rows;
}

Question ask(const std::string& text, long long top_k = 5, std::optional<HybridPolicy> retrieval = {}) {
    Question q;
    q.text = text;
    q.top_k = top_k;
    q.retrieval = std::move(retrieval);
    return q;
}

}  // namespace

TEST(words_are_split_for_search_as_in_python) {
    const auto rows = fixture_json("words.json");
    for (const auto& row : rows.as_array()) {
        auto got = Value::array();
        for (const auto& word : native_tokens(row.as_array()[0].as_string())) got.push(word);
        CHECK_EQ(json::dump(got), json::dump(row.as_array()[1]));
    }
}

TEST(a_stores_settings_have_the_digests_python_gives_them) {
    const auto expected = fixture_json("expected.json");
    const auto config = read_corpus_config(fixture_json("config.json"));
    CHECK_EQ(record_json(config.record), json::dump(fixture_json("config.json")));
    CHECK_EQ(config.identity(), expected.str("identity"));
    CHECK_EQ(config.recipe_identity(), expected.str("recipe_identity"));
    CHECK_EQ(read_corpus_config(settings("/elsewhere")).identity(), expected.str("identity"));
    const auto refused = [](const std::string& key, Value value) { return failure([&] { read_corpus_config(settings("/x", {{key, std::move(value)}})); }); };
    CHECK(says(refused("overlap_chars", 40), "store.overlap_chars"));
    CHECK(says(refused("directory", "/"), "store.directory"));
    CHECK(says(refused("search_candidates", 1), "store.search_candidates"));
    CHECK(says(refused("chunk", 1), "store.chunk"));
    auto encoder = *fixture_json("config.json").find("encoder");
    encoder.set("revision", "another");
    CHECK(says(refused("encoder", encoder), "store.query_encoder"));
    encoder = *fixture_json("config.json").find("encoder");
    encoder.set("approved_addresses", json::Array{"8.8.8.8"});
    CHECK(says(refused("encoder", encoder), "not private"));
}

TEST(numbers_in_records_are_written_as_python_writes_them) {
    CHECK_EQ(record_json(json::Array{1e-5, 1.5e-5, -2.5e-5, 1e-6, 1e-10, 1e16, 1.0, 0.1, 5}), std::string("[0.00001,0.000015,-0.000025,1e-6,1e-10,1e+16,1.0,0.1,5]"));
}

TEST(a_store_made_in_python_gives_the_same_answers_here) {
    Kept kept;
    const auto expected = fixture_json("expected.json");
    CHECK_EQ(kept.corpus.id(), expected.str("corpus_id"));
    CHECK(kept.corpus.problems().empty());
    for (const auto& question : expected.find("questions")->as_array()) {
        const auto got = kept.corpus.search(ask(question.str("text"), 5, hybrid(20, 20)), kept.questions);
        CHECK(near(*got.find("retrieval"), *question.find("retrieval")));
        CHECK(near(*got.find("hits"), *question.find("hits")));
        const auto before = kept.questions.asked.size();
        const auto plain = kept.corpus.search(ask(question.str("text")), kept.questions);
        CHECK_EQ(kept.questions.asked.size(), before);  // the question's vector is paid for already
        CHECK(plain.find("encoding_recovery")->find("reused")->as_bool());
        auto pairs = Value::array();
        for (const auto& hit : plain.find("hits")->as_array()) pairs.push(json::Array{*hit.find("passage_id"), *hit.find("cosine")});
        CHECK(near(pairs, *question.find("plain")));
    }
    auto only = ask("port report", 5, hybrid(20, 20));
    only.languages = {"ko"};
    const auto got = kept.corpus.search(only, kept.questions);
    CHECK_EQ(got.find("hits")->as_array().front().find("passage")->str("language"), std::string("ko"));
    CHECK(got.find("hits")->size() < 5);
}

TEST(pages_are_kept_here_byte_for_byte_as_python_keeps_them) {
    const auto directory = scratch() + "/store", python = scratch() + "/python";
    place(python, "python.sqlite.gz");
    Corpus corpus(read_corpus_config(settings(directory)), true);
    Digests encoder(corpus.config().encoder);
    const auto harvest = fixture_json("harvest.json.gz"), expected = fixture_json("expected.json");
    const auto receipt = corpus.append(harvest, encoder);
    CHECK_EQ(receipt.integer("added_passages"), expected.integer("added_passages"));
    CHECK_EQ(receipt.integer("generation"), 1);
    CHECK_EQ(receipt.str("harvest_sha256"), sha256_hex(fixture("harvest.json.gz")));
    for (const auto* sql : {"SELECT id,payload FROM documents ORDER BY rowid", "SELECT id,document_id,payload,vector,vector_sha,batch_index FROM chunks ORDER BY id"})
        CHECK(table(directory, sql) == table(python, sql));
    CHECK_EQ(table(directory, "SELECT id FROM encoding_invocations").size(), table(python, "SELECT id FROM encoding_invocations").size());
    CHECK(corpus.problems().empty());
    const auto calls = encoder.asked.size();
    const auto again = corpus.append(harvest, encoder);
    CHECK_EQ(again.integer("added_documents") + again.integer("added_passages"), 0);
    CHECK_EQ(again.integer("generation"), 1);
    CHECK_EQ(encoder.asked.size(), calls);
    struct stat info{};
    ::stat((directory + "/corpus.sqlite").c_str(), &info);
    CHECK_EQ(info.st_mode & 0777, 0600u);
    CHECK_EQ(corpus.document(expected.find("documents")->as_array()[1].as_string()).language, std::string("ja"));
}

TEST(passages_come_from_pictures_and_reviewed_pdf_pages_too) {
    const auto config = read_corpus_config(fixture_json("config.json"));
    std::map<std::string, int> kinds;
    const auto rows = fixture_json("readings.json.gz");
    for (const auto& row : rows.as_array()) {
        const auto page = read_original(*row.find("document"));
        CHECK_EQ(page.id, row.str("sha256"));
        const auto passages = document_passages(page, config);
        CHECK_EQ(passages.size(), row.find("passages")->size());
        for (size_t i = 0; i < passages.size(); ++i) {
            CHECK_EQ(record_json(passages[i].record), row.find("passages")->as_array()[i].as_string());
            check_passage(passages[i].record, page);
            auto moved = passages[i].record;
            moved.set("kind", "native");
            if (passages[i].kind != "native") CHECK(says(failure([&] { check_passage(moved, page); }), "does not stand"));
            ++kinds[passages[i].kind];
        }
    }
    CHECK(kinds["native"] && kinds["image_ocr"] && kinds["visual_claim"] && kinds["reviewed_pdf_transcription"]);
    auto changed = *rows.as_array().front().find("document");
    changed.find("images")->as_array().front().set("raw", "AAAA");
    CHECK(says(failure([&] { read_original(changed); }), "picture"));
    changed = *rows.as_array().front().find("document");
    changed.find("verdict")->set("decision", "reject");
    CHECK(says(failure([&] { read_original(changed); }), "only accepted"));
    changed = *rows.as_array().front().find("document");
    changed.set("raw", "AAAA");
    CHECK(says(failure([&] { read_original(changed); }), "digest"));
    changed = *rows.as_array().front().find("document");
    changed.set("extra", 1);
    CHECK(says(failure([&] { read_original(changed); }), "extra"));
}

TEST(a_call_with_no_known_outcome_waits_for_a_persons_decision) {
    const auto harvest = fixture_json("short-harvest.json.gz");
    {
        Kept kept("unknown.sqlite.gz");  // Python lost its encoder here
        CHECK(says(failure([&] { kept.corpus.append(harvest, kept.passages); }), "no known outcome"));
        CHECK(kept.passages.asked.empty());
        const auto lost = kept.corpus.lost_calls();
        CHECK_EQ(lost.size(), size_t(1));
        const auto call = lost.as_array().front().str("call");
        CHECK(says(failure([&] { kept.corpus.decide(call, " ", "x"); }), "who made it"));
        const auto decision = kept.corpus.decide(call, "a person", "the server was restarted");
        CHECK_EQ(decision.str("schema"), std::string("ghimera.encoding-reconciliation/1"));
        CHECK(says(failure([&] { kept.corpus.decide(call, "a person", "again"); }), "decided on already"));
        CHECK_EQ(kept.corpus.lost_calls().size(), size_t(0));
        kept.passages.fail_at = 1;
        kept.passages.status = 0;
        CHECK(says(failure([&] { kept.corpus.append(harvest, kept.passages); }), "encoder failed"));
        CHECK(says(failure([&] { kept.corpus.append(harvest, kept.passages); }), "no known outcome"));  // one decision, one call
        CHECK_EQ(kept.passages.asked.size(), size_t(1));
        kept.corpus.decide(kept.corpus.lost_calls().as_array().front().str("call"), "a person", "once more");
        CHECK_EQ(kept.corpus.append(harvest, kept.passages).integer("added_documents"), 1);
        CHECK_EQ(kept.passages.asked.size(), size_t(2));
        CHECK(kept.corpus.problems().empty());
    }
    Kept decided("decided.sqlite.gz");  // the decision was recorded in Python
    CHECK_EQ(decided.corpus.append(harvest, decided.passages).integer("generation"), 1);
    CHECK_EQ(decided.passages.asked.size(), size_t(1));
}

TEST(what_was_paid_for_before_a_failure_is_not_paid_for_again) {
    const auto directory = scratch() + "/store";
    Corpus corpus(read_corpus_config(settings(directory)), true);
    Digests encoder(corpus.config().encoder);
    encoder.fail_at = 3;
    encoder.status = 503;
    const auto harvest = fixture_json("harvest.json.gz");
    CHECK(says(failure([&] { corpus.append(harvest, encoder); }), "encoder failed"));
    CHECK_EQ(corpus.status().integer("documents"), 0);
    CHECK_EQ(table(directory, "SELECT status FROM operations")[0][0], std::string("refused"));
    const auto failed = json::parse(table(directory, "SELECT payload FROM calls ORDER BY id DESC")[0][0]);
    CHECK_EQ(failed.str("outcome") + std::to_string(failed.integer("status")), std::string("refused503"));
    const auto lost = corpus.lost_calls();
    CHECK_EQ(lost.size(), size_t(1));
    CHECK_EQ(lost.as_array().front().str("outcome"), std::string("failed"));
    corpus.decide(lost.as_array().front().str("call"), "a person", "the server was busy");
    const auto third = encoder.asked[2];
    corpus.append(harvest, encoder);
    CHECK(encoder.asked[3] == third);  // the first two answers were kept
    std::set<std::vector<std::string>> once(encoder.asked.begin(), encoder.asked.end());
    CHECK_EQ(once.size(), encoder.asked.size() - 1);
    CHECK(corpus.problems().empty());
}

TEST(an_add_that_is_stopped_ends_between_two_calls_and_goes_on_later) {
    const auto directory = scratch() + "/store";
    Corpus corpus(read_corpus_config(settings(directory)), true);
    Digests encoder(corpus.config().encoder);
    const auto harvest = fixture_json("harvest.json.gz");
    CHECK(says(failure([&] { corpus.append(harvest, encoder, [&] { return encoder.asked.size() == 2; }); }), "stopped"));
    CHECK_EQ(table(directory, "SELECT status FROM operations")[0][0], std::string("cancelled"));
    CHECK_EQ(corpus.lost_calls().size(), size_t(0));
    CHECK_EQ(corpus.append(harvest, encoder).integer("added_documents"), 7);
    const std::set<std::vector<std::string>> once(encoder.asked.begin(), encoder.asked.end());
    CHECK_EQ(once.size(), encoder.asked.size());
}

TEST(a_store_without_call_records_still_keeps_failures_and_never_half_an_answer) {
    auto raw = settings(scratch() + "/store");
    raw.erase("encoding_recovery");
    Corpus corpus(read_corpus_config(raw), true);
    Digests encoder(corpus.config().encoder);
    encoder.fail_at = 2;
    const auto harvest = fixture_json("harvest.json.gz");
    CHECK(says(failure([&] { corpus.append(harvest, encoder); }), "encoder failed"));
    CHECK_EQ(corpus.status().integer("documents"), 0);
    CHECK_EQ(corpus.append(harvest, encoder).integer("generation"), 1);
    CHECK(!corpus.append(harvest, encoder).has("encoding_recovery"));
    CHECK(says(failure([&] { corpus.decide("x", "a", "b"); }), "no encoding_recovery"));
}

TEST(limits_and_other_recipes_are_refused_before_anything_is_paid) {
    const auto harvest = fixture_json("harvest.json.gz");
    for (const auto& [key, value, why] : std::vector<std::tuple<std::string, Value, std::string>>{
             {"max_documents", 2, "no room"}, {"max_chunks", 3, "no room"}, {"max_vector_bytes", 64, "no room"}, {"max_encoding_calls_per_append", 1, "max_encoding_calls"},
             {"max_audit_bytes", 100, "max_audit"}, {"max_document_bytes", 200, "max_document_bytes"},
             {"encoding_recovery", object({{"schema", "ghimera.encoding-recovery/1"}, {"max_calls", 9}, {"max_input_chars", 5}, {"max_stored_bytes", 1000000}}), "no more encoder calls"}}) {
        Corpus corpus(read_corpus_config(settings(scratch() + "/store", {{key, value}})), true);
        Digests encoder(corpus.config().encoder);
        CHECK(says(failure([&] { corpus.append(harvest, encoder); }), why));
        CHECK(encoder.asked.empty());
    }
    Kept kept;
    const auto reopened = [&](const std::string& key, Value value) { return failure([&] { Corpus(read_corpus_config(settings(kept.directory, {{key, std::move(value)}}))); }); };
    CHECK(says(reopened("chunk_chars", 41), "cannot be mixed"));
    CHECK(says(reopened("max_documents", 2), "already holds more"));
    CHECK_EQ(reopened("hnsw_search", 99), std::string());
    auto plain = settings(kept.directory);
    plain.erase("encoding_recovery");
    CHECK(says(failure([&] { Corpus(read_corpus_config(plain)); }), "keeps encoding_recovery"));
    CHECK(says(failure([&] { kept.corpus.search(ask("x", 11), kept.questions); }), "max_top_k"));
    CHECK(says(failure([&] { kept.corpus.search(ask(" "), kept.questions); }), "empty"));
}

TEST(a_changed_store_is_noticed_before_a_question_is_paid_for) {
    for (const auto& [sql, part] : std::vector<std::pair<std::string, std::string>>{
             {"UPDATE chunks SET vector=zeroblob(64) WHERE id=3", "passage 3"}, {"UPDATE documents SET payload=payload||' ' WHERE rowid=2", "has changed"},
             {"UPDATE chunks SET payload=replace(CAST(payload AS TEXT),'Naha','Nara') WHERE id=1", "passage 1"},
             {"UPDATE chunks SET batch_index=batch_index+1 WHERE id=1", "passage 1"}, {"DELETE FROM chunks WHERE id=2", "passages and"}}) {
        Kept kept;
        table(kept.directory, sql);
        const auto problems = kept.corpus.problems();
        CHECK(!problems.empty() && says(join(problems, "; "), part));
        if (!starts_with(sql, "DELETE")) CHECK(says(failure([&] { kept.corpus.search(ask("port"), kept.questions); }), "not sound"));
        if (!starts_with(sql, "DELETE")) CHECK(kept.questions.asked.empty());
    }
    Kept kept;
    table(kept.directory, "UPDATE state SET schema='another'");
    CHECK(says(failure([&] { Corpus(kept.corpus.config()); }), "not a store"));
}

TEST(only_its_owner_reads_a_store_and_one_program_writes_it) {
    Kept kept;
    ::chmod(kept.directory.c_str(), 0755);
    CHECK(says(failure([&] { Corpus(kept.corpus.config()); }), "mode 700"));
    CHECK(says(failure([&] { kept.corpus.check_ready(); }), "mode 700"));
    ::chmod(kept.directory.c_str(), 0700);
    const auto link = scratch() + "/link";
    std::filesystem::create_directory_symlink(kept.directory, link);
    CHECK(says(failure([&] { Corpus(read_corpus_config(settings(link))); }), "is a symlink"));
    CHECK(says(failure([&] { Corpus(kept.corpus.config(), true); }), "already"));
    CHECK(says(failure([&] { Corpus(read_corpus_config(settings("/tmp/ghn-no-such-store"))); }), "no store"));

    struct Meanwhile : Digests {
        using Digests::Digests;
        std::function<void()> work;
        std::vector<std::vector<float>> encode(const std::vector<std::string>& texts, bool query) override { work(); return Digests::encode(texts, query); }
    } slow(kept.corpus.config().encoder);
    Corpus other(kept.corpus.config());
    std::string second, found;
    slow.work = [&] {
        second = failure([&] { other.append(fixture_json("short-harvest.json.gz"), kept.passages); });
        found = json::dump(other.find_words("港口", 1, {}, hybrid(20, 20)));
    };
    kept.corpus.append(fixture_json("short-harvest.json.gz"), slow);
    CHECK(says(second, "another program"));
    CHECK(says(found, "\"generation\":1"));  // what is there can be read all the while
    CHECK_EQ(other.find_words("港口", 1, {}, hybrid(20, 20)).integer("generation"), 2);
}

TEST(words_alone_are_searched_without_an_encoder_or_a_trace) {
    Kept kept;
    const auto before = read_file(kept.directory + "/corpus.sqlite");
    const auto got = kept.corpus.find_words("那覇港", 3, {}, hybrid(20, 20));
    CHECK_EQ(got.find("hits")->as_array().front().find("passage")->str("source_url"), std::string("https://source.example/1"));
    CHECK(kept.corpus.find_words("ท่าเรือ", 3, {"zz"}, hybrid(20, 20)).find("hits")->as_array().empty());
    CHECK(kept.corpus.find_words("zzz", 3, {}, hybrid(20, 20)).find("hits")->as_array().empty());
    CHECK(read_file(kept.directory + "/corpus.sqlite") == before);
    auto small = hybrid(20, 20).record;
    small.set("max_tokens_per_passage", 1);
    CHECK(says(failure([&] { kept.corpus.search(ask("port", 1, read_hybrid(small, "retrieval")), kept.questions); }), "max_tokens_per_passage"));
    small = hybrid(20, 20).record;
    small.set("max_passages", 1);
    CHECK(says(failure([&] { kept.corpus.search(ask("port", 1, read_hybrid(small, "retrieval")), kept.questions); }), "max_passages"));
    CHECK(kept.questions.asked.empty());
}

// ── re-ranking ─────────────────────────────────────────────────────────────────────────────

namespace {

struct Backwards : PassageReranker {  // the later the passage, the less it matters
    explicit Backwards(RerankPolicy p) : policy_(std::move(p)) {}
    RerankPolicy policy_;
    int prepared = 0, asked = 0;
    std::function<Value(const RerankRequest&, Value)> spoil;
    const RerankPolicy& policy() const override { return policy_; }
    void prepare() override { ++prepared; }
    Value score(const RerankRequest& request) override {
        ++asked;
        auto rows = Value::array();
        for (const auto& c : request.candidates) rows.push(object({{"passage_id", c.passage}, {"logit", -static_cast<double>(c.passage)}, {"pair_tokens", 4}}));
        auto scores = object({{"schema", "ghimera.rerank-scores/1"}, {"request_sha256", request.sha256}, {"scores", std::move(rows)}});
        return spoil ? spoil(request, std::move(scores)) : scores;
    }
};

struct Log : ai::StepLog {
    std::deque<Value> held;
    ai::StepRows rows() const override {
        ai::StepRows out;
        for (const auto& row : held) out.push_back(&row);
        return out;
    }
    long long append(Value row) override {
        held.push_back(ai::whole_step(row, static_cast<long long>(held.size())));
        return static_cast<long long>(held.size()) - 1;
    }
};
const Value kModelWork = object({{"model_work", object({{"schema", "ghimera.model-work/1"}, {"uncertain_policy", "hold"},
    {"results", object({{"schema", "ghimera.model-results/1"}, {"max_result_bytes", 1000000}})}})}});

struct Ones : Encoder {  // as in the Python test this fixture comes from
    int asked = 0;
    std::vector<std::vector<float>> encode(const std::vector<std::string>& texts, bool) override { ++asked; return std::vector<std::vector<float>>(texts.size(), {1, 0}); }
    size_t dimensions() const override { return 2; }
    std::string identity() const override { return "ones"; }
};

struct Reranked {
    Value python = fixture_json("reranked.json.gz");
    std::string directory = scratch() + "/store";
    CorpusConfig config = [&] {
        place(directory, "reranked.sqlite.gz");
        auto raw = *python.find("config");
        raw.set("directory", directory);
        return read_corpus_config(raw);
    }();
    Corpus corpus{config};
    Backwards model{*config.reranking};
    Ones encoder;
    Log log;
    ReaderBinding binding{corpus.id(), config.identity(), config.query_encoder.record, *python.find("search")->find("retrieval")};
    ModelLog models{log, kModelWork};
    RunReranking run{read_research_reranking(*python.find("policy"), "research.reranking"), {binding}, models, log};
    Question question(const std::string& text = "ports") {
        auto q = ask(text, 2, read_hybrid(binding.retrieval, "retrieval"));
        q.reranker = &model;
        return q;
    }
    Value search(RerankDecision decision, const std::string& text = "ports") {
        const auto invoker = run.decide(std::move(decision));
        auto q = question(text);
        q.invoker = invoker.get();
        return corpus.search(q, encoder);
    }
};

}  // namespace

TEST(a_store_that_re_ranks_says_which_library_it_lacks_and_spends_nothing) {
    Reranked r;
    auto q = r.question();
    q.reranker = nullptr;
    CHECK(says(failure([&] { r.corpus.search(q, r.encoder); }), "transformers_sequence_classification/1 needs PyTorch"));
    CHECK_EQ(r.encoder.asked, 0);
    CHECK_EQ(r.corpus.find_words("ports", 1, {}, *q.retrieval).find("hits")->size(), size_t(1));
    auto onnx = r.config.reranking->record;
    onnx.set("schema", "ghimera.offline-reranking/2");
    onnx.set("runtime", "onnx_sequence_classification/1");
    CHECK(says(failure([&] { read_rerank_policy(onnx, "reranking"); }), "reranking"));
    auto policy = *r.config.reranking;
    policy.runtime = "onnx_sequence_classification/1";
    CHECK(says(failure([&] { make_reranker(policy); }), "needs ONNX Runtime"));
    q = r.question();
    q.retrieval.reset();
    CHECK(says(failure([&] { r.corpus.search(q, r.encoder); }), "merged ranking"));
}

TEST(re_ranked_passages_are_chosen_with_a_reason_for_each_one_left_out) {
    Reranked r;
    const auto got = r.corpus.search(r.question(), r.encoder);
    CHECK(near(*got.find("reranking"), *r.python.find("first")->find("reranking")));
    CHECK(near(*got.find("hits"), *r.python.find("first")->find("hits")));
    CHECK_EQ(r.model.prepared, 1);

    auto policy = *r.config.reranking;
    policy.max_passages_per_document = 1;
    policy.max_source_documents = 2;
    std::vector<RerankCandidate> candidates;
    const std::vector<std::tuple<std::string, std::string, double>> rows{{"a", "en", 1}, {"a", "en", 1}, {"b", "ja", 1}, {"b", "en", -0.5}, {"c", "en", 1}, {"d", "en", 1}};
    for (const auto& [page, language, cosine] : rows)
        candidates.push_back({static_cast<long long>(candidates.size()) + 1, sha256_hex(page), sha256_hex("p"), "text", language, cosine});
    const auto request = rerank_request(policy, r.corpus.id(), r.config.identity(), 1, "q", candidates);
    const auto choice = choose_reranked(request, Backwards(policy).score(request), 2, 0, {"en"});
    std::string reasons;
    for (const auto& one : choice.record.find("decisions")->as_array()) reasons += one.str("reason") + " ";
    CHECK_EQ(reasons, std::string("selected passages_per_document language minimum_cosine selected document_limit "));
    CHECK(choice.selected == (std::vector<long long>{1, 5}));

    const auto bad = [&](const std::function<void(Value&)>& change) {
        return failure([&] {
            auto scores = Backwards(policy).score(request);
            change(*scores.find("scores"));
            check_scores(scores, request);
        });
    };
    CHECK(says(bad([](Value& s) { s.as_array().pop_back(); }), "every passage"));
    CHECK(says(bad([](Value& s) { s.as_array()[1] = s.as_array()[0]; }), "every passage"));
    CHECK(says(bad([](Value& s) { s.as_array()[0].set("logit", std::nan("")); }), "every passage"));
    CHECK(says(bad([](Value& s) { s.as_array()[0].set("pair_tokens", 100); }), "every passage"));

    struct Lengths : PairModel {
        std::vector<size_t> batches;
        std::vector<long long> token_lengths(const std::string& query, const std::vector<std::string>& texts) override { return std::vector<long long>(texts.size(), static_cast<long long>(query.size())); }
        std::vector<double> predict(const std::string&, const std::vector<std::string>& texts) override { batches.push_back(texts.size()); return std::vector<double>(texts.size(), -0.25); }
    } model;
    CHECK_EQ(score_pairs(request, model).find("scores")->size(), size_t(6));
    CHECK(model.batches == (std::vector<size_t>{2, 2, 2}));
    CHECK(says(failure([&] { score_pairs(rerank_request(policy, r.corpus.id(), r.config.identity(), 1, std::string(17, 'q'), candidates), model); }), "max_pair_tokens"));
    CHECK_EQ(model.batches.size(), size_t(3));
}

TEST(model_files_are_all_there_and_unchanged) {
    Reranked r;
    const auto root = std::filesystem::path(scratch()) / "model";
    std::filesystem::create_directory(root);
    auto policy = *r.config.reranking;
    policy.model_directory = root;
    CHECK(says(artifact_problem(policy), "is missing"));
    for (auto& one : policy.artifacts) {
        write_file_atomic(root / one.path, one.path);
        one.sha256 = sha256_hex(one.path);
    }
    CHECK_EQ(artifact_problem(policy), std::string());
    write_file_atomic(root / "config.json", "changed");
    CHECK(says(artifact_problem(policy), "config.json has changed"));
    write_file_atomic(root / "config.json", "config.json");
    write_file_atomic(root / "model.py", "");
    CHECK(says(artifact_problem(policy), "model.py is not among"));
    std::filesystem::remove(root / "model.py");
    policy.max_artifact_bytes = 3;
    CHECK(says(artifact_problem(policy), "max_artifact_bytes"));
    CHECK(says(join(r.corpus.problems(), "; "), "re-ranking model"));
}

TEST(a_re_ranking_is_in_the_runs_log_before_the_model_is_asked) {
    Reranked r;
    r.model.spoil = [&](const RerankRequest& request, Value scores) {
        CHECK_EQ(r.log.held.size(), size_t(1));
        CHECK(*r.log.held[0].find("rerank_reservation")->find("request") == request.record);
        CHECK(r.run.unanswered().empty());  // it is being answered now
        return scores;
    };
    const auto first = r.search({"discovery", "query-1", {}});
    CHECK_EQ(first.find("reranking_run")->integer("ack_sequence"), 1);
    const auto encoder_calls = r.encoder.asked;
    const auto again = r.search({"discovery", "query-1", 0});
    CHECK_EQ(r.model.asked, 1);
    CHECK_EQ(r.model.prepared, 1);
    CHECK_EQ(r.encoder.asked, encoder_calls);
    CHECK_EQ(again.find("reranking_run")->integer("replay_sequence"), 2);
    CHECK(*again.find("reranking") == *first.find("reranking"));
    // Row for row what Python logs, but for where this test's store lies.
    const auto& rows = r.python.find("rows")->as_array();
    CHECK_EQ(rows.size(), r.log.held.size());
    for (size_t i = 0; i < rows.size(); ++i)
        for (const auto& [key, value] : rows[i].members()) {
            if (value.is_null()) continue;
            const auto* here = r.log.held[i].find(key);
            CHECK(here != nullptr);
            if (!here || key == "rerank_reservation" || key == "model_intent") continue;
            CHECK_EQ(record_json(*here), record_json(value));
        }
    CHECK_EQ(r.run.use().calls, 1);
    CHECK_EQ(r.run.use().pairs, 2);
    CHECK(says(failure([&] { r.search({"discovery", "query-1", {}}); }), "re-ranked before (row 0"));
    CHECK(says(failure([&] { r.search({"discovery", "query-1", 0}, "different"); }), "same question"));
    CHECK(says(failure([&] { r.search({"retained", "query-1", 0}); }), "same question"));
    CHECK(says(failure([&] { r.search({"elsewhere", "x", {}}); }), "belongs to"));
    CHECK_EQ(r.model.asked, 1);
}

TEST(pythons_own_log_of_a_re_ranking_is_read_and_checked) {
    Reranked r;
    Log log;
    for (const auto& row : r.python.find("rows")->as_array()) log.held.push_back(row);
    ModelLog models(log, kModelWork);
    const auto& search = *r.python.find("search");
    const auto config = read_corpus_config(*r.python.find("config"));
    RunReranking run(read_research_reranking(*r.python.find("policy"), "p"),
                     {{search.str("corpus_id"), search.str("corpus_config_sha256"), config.query_encoder.record, *search.find("retrieval")}}, models, log);
    CHECK_EQ(run.use().chars, r.run.use().chars + run.use().chars);
    CHECK(run.unanswered().empty());
    const auto& first = *r.python.find("first");
    std::vector<RerankCandidate> candidates;
    const auto& asked = *first.find("reranking")->find("request");
    for (const auto& c : asked.find("candidates")->as_array())
        candidates.push_back({c.integer("passage_id"), c.str("document_id"), c.str("passage_sha256"), c.str("text"), c.str("language"), c.find("cosine")->as_number()});
    const auto request = rerank_request(*config.reranking, asked.str("corpus_id"), asked.str("config_sha256"), 1, "ports", candidates);
    CHECK_EQ(request.sha256, first.find("reranking")->find("scores")->str("request_sha256"));
    for (const auto* which : {"first", "again"})
        run.check(request, *first.find("reranking")->find("scores"), *r.python.find(which)->find("reranking_run"), "discovery");
    CHECK(says(failure([&] { run.check(request, *first.find("reranking")->find("scores"), *first.find("reranking_run"), "retained"); }), "not the one"));
    log.held[0].find("rerank_reservation")->set("operation_key", "changed");
    CHECK(says(failure([&] { run.use(); }), "has changed"));
}

TEST(a_re_ranking_with_no_known_outcome_is_never_repeated) {
    for (const bool model_failed : {true, false}) {
        Reranked r;
        r.model.spoil = [&](const RerankRequest&, Value scores) -> Value {
            if (model_failed) throw AiError("model_unavailable", "the model stopped");
            scores.find("scores")->as_array().pop_back();
            return scores;
        };
        CHECK(!failure([&] { r.search({"discovery", "query-1", {}}); }).empty());
        CHECK_EQ(r.log.held.back().find("model_ack")->str("outcome"), std::string(model_failed ? "refused" : "failed"));
        CHECK(r.run.unanswered() == std::vector<long long>{0});
        CHECK_EQ(r.run.use().calls, 1);  // it still counts
        const auto calls = r.encoder.asked;
        for (const auto& decision : std::vector<RerankDecision>{{"discovery", "query-1", {}}, {"discovery", "another", {}}, {"discovery", "query-1", 0}})
            CHECK(!failure([&] { r.search(decision); }).empty());
        CHECK_EQ(r.model.asked, 1);
        CHECK_EQ(r.encoder.asked, calls);
    }
    Reranked r;  // a run that died while the model worked left only the first row
    auto row = r.python.find("rows")->as_array()[0];
    r.log.held = {};
    r.search({"discovery", "query-1", {}});
    r.log.held.resize(1);
    CHECK(says(failure([&] { r.search({"discovery", "query-2", {}}); }), "no known outcome"));
    CHECK_EQ(r.model.asked, 1);
}

TEST(each_re_ranking_keeps_to_the_limits_of_one_call) {
    for (const auto* key : {"max_pairs", "max_input_chars"}) {
        Reranked r;
        auto raw = *r.python.find("policy");
        raw.set(key, 1);
        RunReranking tight(read_research_reranking(raw, "research.reranking"), {r.binding}, r.models, r.log);
        const auto invoker = tight.decide({"retained", "q", {}});
        auto q = r.question();
        q.invoker = invoker.get();
        CHECK(says(failure([&] { r.corpus.search(q, r.encoder); }), std::string("research.reranking.") + key));
        CHECK(r.log.held.empty() && !r.model.asked);
    }
    auto raw = *Reranked().python.find("policy");
    raw.set("max_calls", 5);
    CHECK(says(failure([&] { read_research_reranking(raw, "research.reranking"); }), "research.reranking.max_calls"));
}

// ── answering from kept pages, and suggesting them ─────────────────────────────────────────

namespace {

Value without_call(Value query) {
    query.erase("encoding_call");
    query.erase("encoding_recovery");
    return query;
}

}  // namespace

TEST(a_question_is_answered_from_whole_kept_pages_of_unknown_age) {
    Kept kept;
    const auto expected = fixture_json("expected.json"), python = fixture_json("bundle.json.gz");
    const auto policy = read_reuse_policy(*expected.find("reuse_policy"), "research.retained_evidence");
    const RetainedReader reader(policy.reader, kept.corpus, kept.questions);
    auto bundle = reader.read("port report");
    CHECK_EQ(bundle.str("source_age"), std::string("unknown"));
    CHECK(near(without_call(*bundle.find("query")), without_call(*python.find("query"))));
    for (const auto* key : {"policy", "query_text", "sources", "selected_passages", "omissions", "source_mode", "current_intent_verified"}) CHECK(*bundle.find(key) == *python.find(key));

    // A smaller answer leaves whole pages out and says so; it never shortens one.
    auto tight = policy.reader;
    tight.max_response_bytes = static_cast<long long>(record_json(bundle).size()) - 100;
    tight.record.set("max_response_bytes", tight.max_response_bytes);
    const auto less = RetainedReader(tight, kept.corpus, kept.questions).read("port report");
    CHECK(less.find("sources")->size() < bundle.find("sources")->size());
    CHECK(says(json::dump(*less.find("omissions")), "response_bytes"));
    tight.max_pages = 1;
    tight.record.set("max_documents", 1);
    CHECK(says(json::dump(*RetainedReader(tight, kept.corpus, kept.questions).read("port report").find("omissions")), "document_limit"));

    auto other = *expected.find("reuse_policy")->find("reader");
    other.set("corpus_id", std::string(32, '0'));
    CHECK(says(failure([&] { RetainedReader(read_reader_policy(other, "reader"), kept.corpus, kept.questions); }), "another store"));
    other = *expected.find("reuse_policy")->find("reader");
    other.set("corpus_config_sha256", std::string(64, '0'));
    CHECK(says(failure([&] { RetainedReader(read_reader_policy(other, "reader"), kept.corpus, kept.questions); }), "corpus_config_sha256"));
    other.set("max_documents", 11);
    CHECK(says(failure([&] { read_reader_policy(other, "reader"); }), "reader.max_documents"));
}

TEST(a_later_run_goes_on_from_the_report_without_asking_again) {
    Kept kept;
    const auto expected = fixture_json("expected.json");
    const auto python = json::parse(fixture("report.json.gz"));
    const auto policy = read_reuse_policy(*expected.find("reuse_policy"), "research.retained_evidence");
    const RetainedReader reader(policy.reader, kept.corpus, kept.questions);
    const std::string intent = "What happened at the port?";
    Recall recall(policy, reader, intent, nullptr, python);
    CHECK_EQ(record_json(recall.report()), fixture("report.json.gz"));
    recall.ask("port report");
    CHECK(kept.questions.asked.empty());
    auto origins = Value::array();
    const auto originals = recall.originals();
    for (const auto& one : originals.as_array()) origins.push(*one.find("origin"));
    CHECK(origins == *expected.find("originals"));
    CHECK(recall.notices() == *expected.find("notices"));
    recall.ask("那覇港");
    CHECK_EQ(recall.report().find("observations")->size(), size_t(2));
    CHECK_EQ(kept.questions.asked.size(), size_t(1));

    kept.questions.fail_at = 2;
    CHECK(says(failure([&] { recall.ask("항만"); }), "encoder failed"));
    const auto observed = recall.report().find("observations")->as_array().back();
    CHECK_EQ(observed.str("reason") + " " + observed.find("encoding_call")->str("outcome"), std::string("query_refused refused"));
    Recall(policy, reader, intent, nullptr, recall.report());

    auto few = policy;
    few.max_queries = 1;
    few.record.set("max_queries", 1);
    Recall one(few, reader, intent);
    one.ask("port report");
    CHECK(says(failure([&] { one.ask("порт"); }), "max_queries"));
    few = policy;
    few.max_source_documents = 1;
    CHECK(says(failure([&] { Recall(few, reader, intent).ask("port report"); }), "max_source_documents"));

    CHECK(says(failure([&] { Recall(policy, reader, "Another question?", nullptr, python); }), "another question"));
    auto forged = python;
    forged.find("snapshots")->as_array()[0].find("sources")->as_array()[0].find("extracted")->set("title", "forged");
    CHECK(!failure([&] { Recall(policy, reader, intent, nullptr, forged); }).empty());
    forged = python;
    forged.find("observations")->as_array().clear();
    CHECK(says(failure([&] { Recall(policy, reader, intent, nullptr, forged); }), "account for each"));
}

TEST(a_re_ranked_answer_from_kept_pages_carries_its_proof_in_the_log) {
    Reranked r;
    auto reader_raw = *fixture_json("expected.json").find("reuse_policy")->find("reader");
    reader_raw.set("corpus_id", r.corpus.id());
    reader_raw.set("corpus_config_sha256", r.config.identity());
    reader_raw.set("query_encoder", r.config.query_encoder.record);
    reader_raw.set("retrieval", r.binding.retrieval);
    auto raw = *fixture_json("expected.json").find("reuse_policy");
    raw.set("reader", reader_raw);
    const auto policy = read_reuse_policy(raw, "research.retained_evidence");
    const RetainedReader reader(policy.reader, r.corpus, r.encoder);
    CHECK(says(failure([&] { Recall(policy, reader, "ports?"); }), "research.reranking"));
    Recall recall(policy, reader, "ports?", &r.run);
    CHECK(says(failure([&] { recall.ask("ports"); }), "names the work"));
    CHECK(says(failure([&] { recall.ask("ports", RerankDecision{"retained", "q1", {}}); }), "needs PyTorch"));
    CHECK(r.log.held.empty());

    const RetainedReader equipped(policy.reader, r.corpus, r.encoder, &r.model);
    Recall ranked(policy, equipped, "ports?", &r.run);
    ranked.ask("ports", RerankDecision{"retained", "q1", {}});
    const auto report = ranked.report();
    CHECK_EQ(report.str("schema"), std::string("ghimera.research-retrieval/2"));
    CHECK_EQ(report.find("snapshots")->as_array().front().find("query")->find("reranking_run")->integer("intent_sequence", -1), 0);
    Recall(policy, equipped, "ports?", &r.run, report);
    auto lost = r.log.held;
    r.log.held.resize(1);
    CHECK(says(failure([&] { Recall(policy, equipped, "ports?", &r.run, report); }), "run's log"));
    r.log.held = lost;
    CHECK_EQ(find_leads(read_leads_policy(*r.python.find("search"), "search"), r.corpus, r.encoder, "ports", 5, 1000000, &r.model,
                        r.run.decide({"discovery", "q1", {}}).get()).hits.size(), size_t(2));
}

TEST(kept_pages_are_suggested_as_the_python_store_search_does) {
    Kept kept;
    const auto expected = fixture_json("expected.json"), python = fixture_json("leads.json.gz");
    const auto policy = read_leads_policy(*expected.find("leads_policy"), "search");
    const auto leads = find_leads(policy, kept.corpus, kept.questions, "ports", 5, 200000);
    auto got = Value::array();
    for (const auto& hit : leads.hits) got.push(json::Array{hit.url, hit.title, hit.snippet});
    CHECK(got == *expected.find("leads"));
    for (const auto* key : {"binding_revision", "sources", "selected_passages", "omissions"}) CHECK(*leads.record.find(key) == *python.find(key));
    CHECK(near(without_call(*leads.record.find("query")), without_call(*python.find("query"))));
    CHECK_EQ(find_leads(policy, kept.corpus, kept.questions, "ports", 1, 200000).hits.size(), size_t(1));
    CHECK(says(failure([&] { find_leads(policy, kept.corpus, kept.questions, "ports", 5, 100); }), "max_response_bytes"));
    auto small = *expected.find("leads_policy");
    small.set("max_original_bytes", 1);
    CHECK(find_leads(read_leads_policy(small, "search"), kept.corpus, kept.questions, "ports", 5, 200000).hits.empty());
}

TEST(a_store_is_one_of_the_search_engines) {
    const auto directory = scratch() + "/store";
    place(directory, "python.sqlite.gz");
    std::shared_ptr<Digests> encoder;
    const auto library = std::make_shared<Library>(read_corpus_config(settings(directory)), [&](const EmbeddingService& service) { return encoder = std::make_shared<Digests>(service); });
    const auto binding = *fixture_json("expected.json").find("leads_policy");
    const auto file = object({{"discovery", object({{"schema", "ghimera.discovery/1"}, {"target_domains", json::Array{"open_web"}},
        {"providers", json::Array{object({{"id", "kept"}, {"domains", json::Array{"open_web"}}, {"query_disclosure", "planned_query"}, {"use_contract", "crawl_and_retain"}, {"binding", binding}})}}})}});
    CHECK(says(failure([&] { search_plan(file); }), "--store"));
    FakeWire wire;
    State state(scratch() + "/state", true);
    SearchUse use;
    SearchAsk question;
    question.text = "ports";
    question.now = 1796808000.0;
    const auto found = Searcher(search_plan(file, "", library), wire).find(question, state, use);
    CHECK_EQ(found.hits.size(), size_t(2));
    CHECK_EQ(found.hits.front().index.str("schema"), std::string("ghimera.corpus-lead/1"));
    CHECK(starts_with(found.hits.front().provider, "binding:kept/"));
    CHECK(wire.calls.empty());
    CHECK_EQ(Searcher(search_plan(object({{"search", binding}}), "", library), wire).find(question, state, use).hits.size(), size_t(2));
    // In a run that writes its searches down, the reservation says which store is asked and the log keeps the whole answer.
    const auto run = object({{"research_recovery", object({{"query_control", "serial_acknowledged"}})}});
    ai::MemoryLog log;
    SearchHistory history(log, run);
    question.log = &history;
    CHECK_EQ(Searcher(search_plan(file, "", library), wire).find(question, state, use).hits.size(), size_t(2));
    const auto rows = log.rows();
    CHECK_EQ(rows.size(), size_t(2));
    const auto& asked = *rows[0]->find("query_reservation");
    CHECK_EQ(asked.str("channel") + " " + asked.find("corpus")->str("corpus_id"), "discovery " + library->corpus.id());
    const auto answer = json::parse(record::unpack(record::parse("SearchResponse", record::unpack(rows[1]->find("query_ack")->str("result_json"))).str("raw")));
    CHECK(answer.str("schema") == "ghimera.corpus-leads/1" && answer.find("sources")->size() == 2 && answer.find("query")->find("encoding_recovery")->str("invocation_sha256") == asked.find("corpus")->str("encoding_invocation_sha256"));
    CHECK(check_query_rows(run, rows).empty());
    question.log = nullptr;
    encoder->fail_at = static_cast<int>(encoder->asked.size()) + 1;
    question.text = "berths";
    CHECK(says(Searcher(search_plan(file, "", library), wire).find(question, state, use).detail, "the store: the encoder failed"));
    auto other = binding;
    other.set("corpus_config_sha256", std::string(64, '0'));
    CHECK(says(failure([&] { search_plan(object({{"search", other}}), "", library); }), "corpus_config_sha256"));
}

TEST(a_person_makes_fills_searches_and_checks_a_store) {
    const auto home = scratch();
    const auto file = home + "/store.json";
    write_file_atomic(file, json::dump(settings(home + "/store")));
    write_file_atomic(home + "/run.json", json::dump(object({{"harvest", fixture_json("harvest.json.gz")}})));
    std::shared_ptr<Digests> encoder;
    int fail_at = 0;
    const EncoderMaker make = [&](const EmbeddingService& service) {
        encoder = std::make_shared<Digests>(service);
        encoder->fail_at = fail_at;
        encoder->status = 0;
        return encoder;
    };
    int code = 0;
    const auto store = [&](std::vector<std::string> args) {
        std::ostringstream out;
        code = store_command(args, out, {}, make);
        return out.str();
    };
    CHECK(says(store({}), "usage:") && code == 2);
    CHECK(says(store({"show", file}), "usage:"));
    CHECK(says(failure([&] { store({"status", file}); }), "no store"));
    CHECK(says(store({"create", file}), "\"documents\":0"));
    fail_at = 1;
    CHECK(says(failure([&] { store({"add", file, home + "/run.json"}); }), "encoder failed"));
    fail_at = 0;
    const auto lost = json::parse(store({"lost", file}));
    CHECK_EQ(lost.as_array().front().str("outcome"), std::string("unknown"));
    const auto call = lost.as_array().front().str("call");
    CHECK(says(failure([&] { store({"add", file, home + "/run.json"}); }), call));
    CHECK(says(failure([&] { store({"decide", file, call, "--by", "me"}); }), "who made it and why"));
    CHECK(says(store({"decide", file, call, "--by", "me", "--reason", "it was restarted"}), "Recorded"));
    CHECK(says(store({"add", file, home + "/run.json"}), "\"added_documents\":7"));
    encoder.reset();
    const auto words = json::parse(store({"find", file, "--words", "--top", "1", "那覇港"}));
    CHECK(!encoder);
    CHECK_EQ(words.as_array().front().str("url"), std::string("https://source.example/1"));
    CHECK(says(store({"show", file, words.as_array().front().str("page")}), "那覇港は五月に"));
    const auto merged = json::parse(store({"find", file, "port", "report"}));
    CHECK(encoder && merged.size() > 1 && merged.as_array().front().has("cosine") && merged.as_array().front().has("vector_rank"));
    CHECK(says(failure([&] { store({"find", file, "--best", "port"}); }), "no option --best"));
    CHECK(says(store({"status", file}), "\"calls_to_decide_on\":0"));
    CHECK(says(store({"check", file}), "\"sound\":true") && code == 0);
    write_file_atomic(home + "/search.toml", store({"binding", file}));
    const auto library = std::make_shared<Library>(load_corpus_config(file), make);
    FakeWire wire;
    State state(home + "/state", true);
    SearchUse use;
    SearchAsk question;
    question.text = "port";
    question.now = 1796808000.0;
    CHECK(!Searcher(load_search_file(home + "/search.toml", "", library), wire).find(question, state, use).hits.empty());
    table(home + "/store", "UPDATE chunks SET vector_sha='x' WHERE id=2");
    CHECK(says(store({"check", file}), "passage 2") && code == 1);
    std::ostringstream out;
    // Without a stand-in the program connects by itself, and says which credential it lacks before it sends anything.
    auto keyed = settings(home + "/store");
    for (const auto* key : {"encoder", "query_encoder"}) {
        auto service = *keyed.find(key);
        service.set("authorization", "bearer");
        service.set("credential_env", "GHN_TEST_NO_SUCH_KEY");
        service.set("allow_plaintext_credentials", true);
        keyed.set(key, service);
    }
    write_file_atomic(file, json::dump(keyed));
    CHECK(says(failure([&] { store_command({"add", file, home + "/run.json"}, out); }), "credential for http"));
}

#if defined(GHN_TOKENIZERS) || defined(GHN_ONNX)
static void replay_local(const std::string& root, const Value& raw, const RerankPolicy& policy, const std::string& tamper) {
    const auto config = read_corpus_config(settings(root + "/store", {{"schema", "ghimera.corpus/2"}, {"reranking", raw}}));
    Corpus corpus(config, true);
    Digests encoder(config.encoder), queries(config.query_encoder);
    corpus.append(fixture_json("harvest.json.gz"), encoder);
    const auto retrieval = hybrid(4, 4);
    const auto budget = read_research_reranking(*fixture_json("reranked.json.gz").find("policy"), "p");
    Log log;
    ModelLog models(log, kModelWork);
    RunReranking run(budget, {{corpus.id(), config.identity(), config.query_encoder.record, retrieval.record}}, models, log);
    auto search = [&](std::optional<long long> replay) {
        auto question = ask("ports", 2, retrieval);
        const auto invoker = run.decide({"discovery", "request", replay});
        question.invoker = invoker.get();
        return corpus.search(question, queries);
    };
    const auto first = search({});
    CHECK_EQ(first.find("reranking_run")->integer("ack_sequence"), 1);
    const auto calls = queries.asked.size();
    write_file_atomic(tamper, "tampered");
    CHECK_THROWS(make_reranker(policy)->prepare());
    const auto again = search(0);
    CHECK_EQ(again.find("reranking_run")->integer("replay_sequence"), 2);
    CHECK_EQ(run.use().calls, 1);
    CHECK_EQ(queries.asked.size(), calls);
    CHECK(*first.find("reranking") == *again.find("reranking"));
    CHECK(run.unanswered().empty());
}
#endif

#ifdef GHN_ONNX
TEST(onnx_ranker_checks_the_declared_pairs_and_replays_without_the_files) {
    const auto root = scratch(), files = root + "/model", work = root + "/worker";
    const auto fixture_root = std::string(GHN_FIXTURES) + "/page-models/";
    make_dirs(files);
    for (const auto* name : {"rank.onnx", "vocab.txt"})
        std::filesystem::copy_file(fixture_root + name, files + "/" + name);
    auto raw = toml_to_json(read_file(fixture_root + "ranking.toml"));
    raw.set("work_directory", work);
    raw.set("model_directory", files);
    raw.find("onnx")->set("onnxruntime_version", docs::inference_version());
    const auto policy = read_rerank_policy(raw, "reranking");
    CHECK(record::read("OfflineRerankingConfig", policy.record) == policy.record);
    const auto candidates = std::vector<RerankCandidate>{{1, "a", sha256_hex("PORTS"), "PORTS", "en", 1},
                                                        {2, "b", sha256_hex("ship"), "ship", "en", 1}};
    {
        auto model = make_reranker(policy);
        model->prepare();
        const auto ask_ranker = [&](const std::string& query) {
            return model->score(rerank_request(policy, "c", sha256_hex("config"), 1, query, candidates));
        };
        const auto scores = ask_ranker("PORT");
        const auto& rows = scores.find("scores")->as_array();
        CHECK_EQ(rows.at(0).integer("pair_tokens"), 6);
        CHECK_EQ(rows.at(1).integer("pair_tokens"), 5);
        CHECK_EQ(rows.at(0).find("logit")->as_number(), 12.0);
        CHECK_EQ(rows.at(1).find("logit")->as_number(), 9.0);
        CHECK_THROWS(ask_ranker(std::string(270, '!')));
        CHECK(ask_ranker("PORT") == scores);
    }
    auto wrong = raw;
    wrong.find("onnx")->set("onnxruntime_version", "unapproved");
    CHECK_THROWS(make_reranker(read_rerank_policy(wrong, "policy"))->prepare());
    replay_local(root, raw, policy, files + "/vocab.txt");
}
#endif

#if defined(GHN_TOKENIZERS) && defined(GHN_ONNX)
TEST(native_tokenizer_json_keeps_full_bpe_pairs_and_unicode_normalization) {
    const auto root = scratch(), files = root + "/model";
    const auto fixtures = std::string(GHN_FIXTURES) + "/page-models/";
    make_dirs(files);
    auto raw = toml_to_json(read_file(fixtures + "ranking.toml"));
    raw.set("work_directory", root + "/worker");
    raw.set("model_directory", files);
    raw.set("runtime", "native_onnx_tokenizers/1");
    auto& config = *raw.find("onnx");
    config.set("onnxruntime_version", docs::inference_version());
    config.set("tokenizer_file", "tokenizer.json");
    config.set("tokenizers_version", "0.23.2");
    const auto tokenizer = read_file(fixtures + "tokenizer.json");
    write_file_atomic(files + "/tokenizer.json", tokenizer);
    std::filesystem::copy_file(fixtures + "rank.onnx", files + "/rank.onnx");
    auto& file = raw.find("artifacts")->as_array().at(1);
    file.set("path", "tokenizer.json");
    file.set("sha256", sha256_hex(tokenizer));
    const auto policy = read_rerank_policy(raw, "reranking");
    CHECK(record::read("OfflineRerankingConfig", policy.record) == policy.record);
    const std::vector<RerankCandidate> rows{{1,"one",sha256_hex("ＰＯＲＴs"),"ＰＯＲＴs","en",1},
                                            {2,"two",sha256_hex("port"),"port","en",1}};
    auto model = make_reranker(policy);
    model->prepare();
    const auto request = rerank_request(policy, "c", sha256_hex("config"), 1, "port", rows);
    const auto result = model->score(request);
    const auto& scores = result.find("scores")->as_array();
    CHECK_EQ(scores.at(0).integer("pair_tokens"), 6);
    CHECK_EQ(scores.at(0).find("logit")->as_number(), 22.0);
    CHECK_EQ(scores.at(1).find("logit")->as_number(), 14.0);
    CHECK(model->score(request) == result);
    CHECK_THROWS(model->score(rerank_request(policy, "c", sha256_hex("config"), 1, std::string(270,'s'), rows)));
    model.reset();
    write_file_atomic(files + "/tokenizer.json", "invalid");
    CHECK_THROWS(make_reranker(policy)->prepare());
    file.set("sha256", sha256_hex("invalid"));
    CHECK_THROWS(make_reranker(read_rerank_policy(raw, "policy"))->prepare());
    config.set("tokenizers_version", "other");
    CHECK_THROWS(read_rerank_policy(raw, "policy"));
}
#endif

#ifdef GHN_TOKENIZERS
TEST(native_safetensors_score_pytorch_checkpoints_and_replay_without_weights) {
    const auto fixtures = std::string(GHN_FIXTURES) + "/page-models/";
    for (const auto* name : {"bert", "roberta", "xlm-roberta"}) {
        const auto root = scratch(), files = root + "/model", folder = fixtures + name + "/";
        make_dirs(files);
        auto raw = toml_to_json(read_file(fixtures + "ranking.toml"));
        raw.set("work_directory", root + "/worker");
        raw.set("model_directory", files);
        raw.set("runtime", "native_safetensors/1");
        raw.set("max_artifact_bytes", 65536);
        raw.erase("onnx");
        raw.set("safetensors", object({{"tokenizer_file","tokenizer.json"}, {"tokenizers_version","0.23.2"},
                                      {"pad_id",0}, {"pad_token","[PAD]"}}));
        auto artifacts = Value::array();
        for (const std::string file : {"config.json","model.safetensors","tokenizer.json"}) {
            const bool tokenizer = file == "tokenizer.json";
            const auto data = read_file((tokenizer ? fixtures : folder) + file);
            write_file_atomic(files + "/" + file, data);
            artifacts.push(object({{"path", file}, {"role", tokenizer ? "tokenizer" : "model"}, {"sha256",sha256_hex(data)}}));
        }
        raw.set("artifacts",artifacts);
        const auto policy = read_rerank_policy(raw,"reranking");
        CHECK(record::read("OfflineRerankingConfig", policy.record) == policy.record);
        const std::vector<RerankCandidate> rows{{1,"one",sha256_hex("ＰＯＲＴs"),"ＰＯＲＴs","en",1},
                                                {2,"two",sha256_hex("port"),"port","en",1}};
        auto model = make_reranker(policy);
        model->prepare();
        auto result = model->score(rerank_request(policy,"c",sha256_hex("config"),1,"port",rows));
        auto expected = json::parse(read_file(folder+"expected.json"));
        for (size_t i = 0; i < 2; ++i) {
            const auto& score = result.find("scores")->as_array().at(i);
            CHECK_EQ(score.integer("pair_tokens"), 6 - int(i));
            CHECK(std::abs(score.find("logit")->as_number() - expected.as_array()[i].as_number()) < 0.000002);
        }
        model.reset();
        replay_local(root, raw, policy, files + "/model.safetensors");
        if (std::string(name) != "bert") continue;
        const auto refuse_file = [&](size_t idx, const std::string& data) {
            auto& file = raw.find("artifacts")->as_array()[idx];
            file.set("sha256", sha256_hex(data));
            write_file_atomic(files + "/" + file.str("path"), data);
            CHECK_THROWS(make_reranker(read_rerank_policy(raw,"policy"))->prepare());
        };
        refuse_file(1,"not a tensor file");
        auto weights = read_file(folder+"model.safetensors");
        refuse_file(1,weights.substr(0,weights.size()-1));
        auto overlap = weights;
        overlap.replace(overlap.find("[0,")+1,1,"1");
        refuse_file(1,overlap);
        write_file_atomic(files+"/model.safetensors",weights);
        raw.set("artifacts",artifacts);
        auto config = json::parse(read_file(folder+"config.json"));
        config.set("model_type","other");
        refuse_file(0,json::dump(config));
        config.set("model_type","bert");
        config.set("auto_map",Value::object());
        refuse_file(0,json::dump(config));
        config.erase("auto_map");
        config.set("hidden_size",7);
        refuse_file(0,json::dump(config));
        raw.find("artifacts")->as_array()[1].set("path","pytorch_model.bin");
        CHECK_THROWS(read_rerank_policy(raw,"policy"));
    }
}
#endif

TEST(native_rank_policy_preview_preserves_files_and_budgets_and_requires_approval) {
    for (bool onnx : {true,false}) {
        const auto file = std::string(GHN_FIXTURES) + "/../../../examples/offline-reranking" +
            (onnx ? "-onnx.toml" : ".toml");
        const auto before = read_file(file);
        const auto original = read_rerank_policy(toml_to_json(before),"policy");
        std::vector<std::string> args{"native-policy",file,"--memory-mb","1024","--bubblewrap","/usr/bin/bwrap"};
        if (!onnx) args.insert(args.end(),{"--tokenizer","tokenizer.json","--pad-id","0","--pad-token","[PAD]"});
        std::ostringstream result;
        CHECK_EQ(store_command(args,result),0);
        const auto parsed = toml_to_json(result.str());
        CHECK(parsed.has("reranking"));
        const auto proposal = read_rerank_policy(*parsed.find("reranking"),"policy");
        CHECK_EQ(proposal.runtime,std::string(onnx ? "native_onnx_tokenizers/1" : "native_safetensors/1"));
        CHECK(!proposal.record.has("worker_python"));
        CHECK(*original.record.find("artifacts") == *proposal.record.find("artifacts"));
        CHECK_EQ(proposal.max_pairs,original.max_pairs);
        CHECK_EQ(proposal.max_input_chars,original.max_input_chars);
        CHECK_EQ(proposal.max_pair_tokens,original.max_pair_tokens);
        CHECK_EQ(proposal.timeout_seconds,original.timeout_seconds);
        CHECK_EQ(read_file(file),before);
        CHECK(!(original == proposal));
        if (onnx) CHECK(*original.record.find("onnx")->find("input_bindings") == *proposal.record.find("onnx")->find("input_bindings"));
    }
}
