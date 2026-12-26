#include "store_command.hpp"

#include <map>
#include <ostream>
#include <set>

#include "ai_client.hpp"
#include "local_rerank.hpp"
#include "spec.hpp"
#include "util.hpp"

namespace ghn::corpus {
namespace {

using json::Value;

constexpr char kUsage[] =
    "usage: ghimera-native store ACTION STORE_FILE ...      (STORE_FILE: the settings of a store, like examples/corpus.toml)\n"
    "  native-policy FILE --bubblewrap PATH --memory-mb N [--tokenizer FILE --pad-id N --pad-token TOKEN]\n"
    "                                             preview a new native [reranking] policy for approval\n"
    "  check-ranker FILE                          prepare the declared local ranker without opening a store\n"
    "  create STORE_FILE                          make the empty store at its directory\n"
    "  add STORE_FILE HARVEST...                  keep the accepted pages of finished runs (their JSON files)\n"
    "  find STORE_FILE [options] WORDS...         search it, by meaning and by words together\n"
    "      --words                                by words alone: asks no encoder and costs nothing\n"
    "      --top N   --language CODE (repeatable) --retrieval FILE (its own weights)   --record (the whole evidence record)\n"
    "  recall STORE_FILE REUSE_FILE QUESTION...   the kept pages that a research question would begin from\n"
    "  show STORE_FILE PAGE                       one kept page: its address, title and text\n"
    "  status STORE_FILE                          what it holds, and how full it is\n"
    "  check STORE_FILE                           whether every page, passage and vector is sound\n"
    "  lost STORE_FILE                            encoder calls that failed or whose outcome is unknown\n"
    "  decide STORE_FILE CALL --by WHO --reason WHY   give one of them up and allow one new call in its place\n"
    "  binding STORE_FILE                         settings for --search that make this store a search engine\n";

struct Usage {};

Value load(const std::string& path) {
    const auto text = read_file(path);
    return ends_with(path, ".toml") ? toml_to_json(text) : json::parse(text);
}

void show(std::ostream& out, const Value& value) { out << json::dump(value) << "\n"; }

std::string toml(const Value& value) {
    if (value.is_object()) {
        std::string table;
        for (const auto& [name, item] : value.members())
            table += (table.empty() ? "" : ", ") + name + " = " + toml(item);
        return "{" + table + "}";
    }
    if (!value.is_array()) return value.is_string() ? json::quote(value.as_string()) : json::dump(value);
    std::string out;
    for (const auto& one : value.as_array()) out += (out.empty() ? "" : ", ") + toml(one);
    return "[" + out + "]";
}

void write_table(std::ostream& out, const std::string& name, const Value& table) {
    out << "[" << name << "]\n";
    for (const auto& [key, value] : table.members()) if (!value.is_object()) out << key << " = " << toml(value) << "\n";
    out << "\n";
    for (const auto& [key, value] : table.members()) if (value.is_object()) write_table(out, name + "." + key, value);
}

// A proposed policy gets a new identity. No journal, approval or model is rewritten.
Value native_policy(const RerankPolicy& old, const std::map<std::string,std::string>& options) {
    const auto option = [&](const std::string& key) -> const std::string& {
        if (!options.contains(key)) throw CorpusError("native-policy requires " + key);
        return options.at(key);
    };
    const auto number = [&](const std::string& key) {
        const auto& s = option(key);
        if (s.empty() || s.size() > 10 || s.find_first_not_of("0123456789") != std::string::npos)
            throw CorpusError(key + " needs a nonnegative integer");
        return std::stoll(s);
    };
    auto raw = old.record;
    if (raw.has("bubblewrap")) throw CorpusError("policy already uses a native runtime");
    for (const auto* field : {"worker_python","cleanup_timeout_seconds","max_diagnostic_bytes","transformers_version","torch_version"})
        raw.erase(field);
    raw.set("schema","ghimera.offline-reranking/3");
    raw.set("bubblewrap",option("--bubblewrap"));
    raw.set("max_memory_mb",number("--memory-mb"));
    raw.set("max_workers",1);
    raw.set("interop_threads",1);
    if (raw.has("onnx")) {
        if (options.size() != 2) throw CorpusError("ONNX preserves its existing tokenizer and padding");
        raw.set("runtime",kJsonRank);
        auto& graph = *raw.find("onnx");
        graph.erase("numpy_version");
        graph.erase("onnx_version");
        graph.set("schema","ghimera.native-onnx/1");
        graph.set("tokenizers_version","0.23.2");
        graph.set("log_severity",4);
    } else {
        raw.set("runtime",kWeightsRank);
        raw.set("safetensors",object({{"tokenizer_file",option("--tokenizer")},{"pad_token",option("--pad-token")},
                                      {"pad_id",number("--pad-id")},{"tokenizers_version","0.23.2"}}));
    }
    return read_rerank_policy(raw,"reranking").record;
}

// Both rankings alike, over everything the store may hold.
HybridPolicy everything(const CorpusConfig& c) {
    return read_hybrid(object({{"schema", "ghimera.hybrid-retrieval/1"}, {"tokenizer", "unicode_words_and_script_bigrams/1"},
                               {"reranker", "weighted_reciprocal_rank_fusion/1"}, {"vector_candidates", c.search_candidates}, {"lexical_candidates", c.search_candidates},
                               {"max_passages", c.max_chunks}, {"max_text_chars", c.max_chunks > (1LL << 61) / c.chunk_chars ? 1LL << 61 : c.max_chunks * c.chunk_chars},
                               {"max_tokens_per_passage", c.chunk_chars * 40},  // one character can fold into eighteen
                               {"rank_constant", 60.0}, {"vector_weight", 1.0}, {"lexical_weight", 1.0}, {"bm25_k1", 1.2}, {"bm25_b", 0.75}}), "retrieval");
}

Value short_hits(const Value& answer) {
    std::map<long long, const Value*> ranked;
    if (const auto* retrieval = answer.find("retrieval"))
        for (const auto& row : retrieval->find("ranking")->as_array()) ranked[row.integer("passage_id")] = &row;
    auto out = Value::array();
    for (const auto& hit : answer.find("hits")->as_array()) {
        const auto& p = *hit.find("passage");
        auto one = object({{"page", *p.find("document_id")}, {"url", *p.find("source_url")}, {"language", *p.find("language")}, {"kind", *p.find("kind")},
                           {"from", *p.find("start")}, {"to", *p.find("end")}, {"text", *p.find("text")}});
        for (const auto* key : {"cosine", "lexical_score"}) if (const auto* v = hit.find(key)) one.set(key, *v);
        if (const auto row = ranked.find(hit.integer("passage_id")); row != ranked.end())
            for (const auto* key : {"vector_rank", "lexical_rank"}) one.set(key, *row->second->find(key));
        out.push(std::move(one));
    }
    return out;
}

int run(const std::vector<std::string>& args, std::ostream& out, const std::function<bool()>& stopped, const EncoderMaker& make) {
    if (args.size() < 2) throw Usage{};
    const auto& action = args[0];
    std::vector<std::string> rest;
    std::map<std::string, std::string> options;
    std::vector<std::string> languages;
    static const std::map<std::string, std::set<std::string>> known{{"create", {}}, {"add", {}}, {"recall", {}}, {"show", {}}, {"status", {}}, {"check", {}}, {"lost", {}},
        {"native-policy", {"--memory-mb","--bubblewrap","--tokenizer","--pad-id","--pad-token"}}, {"check-ranker",{}},
        {"binding", {}}, {"find", {"--words", "--top", "--language", "--retrieval", "--record"}}, {"decide", {"--by", "--reason"}}};
    if (!known.count(action)) throw Usage{};
    for (size_t i = 2; i < args.size(); ++i) {
        if (!starts_with(args[i], "--")) { rest.push_back(args[i]); continue; }
        if (!known.at(action).count(args[i])) throw CorpusError("store " + action + " has no option " + args[i]);
        const auto option = args[i];
        if (option == "--words" || option == "--record") { options[option] = "yes"; continue; }
        if (++i == args.size()) throw CorpusError(option + " needs a value");
        if (option == "--language") languages.push_back(args[i]);
        else options[option] = args[i];
    }
    const size_t least = action == "add" || action == "find" || action == "show" || action == "decide" ? 1 : action == "recall" ? 2 : 0;
    const bool many = action == "add" || action == "find" || action == "recall";
    if (rest.size() < least || (!many && rest.size() > least)) throw Usage{};

    if (action == "native-policy" || action == "check-ranker") {
        const auto file = load(args[1]);
        const auto policy = read_rerank_policy(file.has("reranking") ? *file.find("reranking") : file, "reranking");
        if (action == "native-policy") write_table(out, "reranking", native_policy(policy,options));
        else {
            make_reranker(policy)->prepare();
            show(out,object({{"ok",true},{"runtime",policy.runtime},{"model_id",policy.model_id},{"revision",policy.revision}}));
        }
        return 0;
    }

    Corpus store(load_corpus_config(args[1]), action == "create");
    const auto& config = store.config();
    if (action == "create" || action == "status") show(out, store.status());
    else if (action == "add") {
        std::vector<Value> harvests;
        for (const auto& path : rest) {  // all are read before the first is paid for
            auto held = load(path);
            harvests.push_back(held.is_object() && held.has("harvest") ? *held.find("harvest") : std::move(held));
        }
        const auto encoder = make(config.encoder);
        for (size_t i = 0; i < harvests.size(); ++i) {
            const auto receipt = store.append(harvests[i], *encoder, stopped);
            auto line = object({{"file", rest[i]}});
            for (const auto* key : {"added_documents", "added_passages", "total_documents", "total_passages", "generation"}) line.set(key, *receipt.find(key));
            show(out, line);
        }
    } else if (action == "find") {
        const auto text = join(rest, " ");
        long long top = std::min<long long>(10, config.max_top_k);
        if (options.count("--top")) {
            const auto& given = options["--top"];
            if (given.empty() || given.size() > 9 || given.find_first_not_of("0123456789") != std::string::npos) throw CorpusError("--top is a number");
            top = std::stoll(given);
        }
        const auto policy = options.count("--retrieval") ? read_hybrid(load(options["--retrieval"]), "retrieval") : everything(config);
        Value answer;
        if (options.count("--words")) answer = store.find_words(text, top, languages, policy);
        else {
            Question q;
            q.text = text;
            q.top_k = top;
            q.languages = languages;
            q.retrieval = policy;
            answer = store.search(q, *make(config.query_encoder));
        }
        show(out, options.count("--record") ? answer : short_hits(answer));
    } else if (action == "recall") {
        const auto policy = read_reuse_policy(load(rest[0]), "retained_evidence");
        const auto question = join(std::vector<std::string>(rest.begin() + 1, rest.end()), " ");
        const auto encoder = make(config.query_encoder);
        const RetainedReader reader(policy.reader, store, *encoder);
        Recall recall(policy, reader, question);
        recall.ask(question);
        show(out, recall.report());
    } else if (action == "show") {
        const auto page = store.document(rest[0]);
        out << page.url << "\n" << page.title << "\n" << page.language << "\n\n" << page.text << "\n";
    } else if (action == "check") {
        const auto problems = store.problems();
        auto list = Value::array();
        for (const auto& one : problems) list.push(one);
        show(out, object({{"sound", problems.empty()}, {"documents", *store.status().find("documents")}, {"passages", *store.status().find("passages")}, {"problems", std::move(list)}}));
        return problems.empty() ? 0 : 1;
    } else if (action == "lost") {
        show(out, store.lost_calls());
    } else if (action == "decide") {
        store.decide(rest[0], options["--by"], options["--reason"]);
        out << "Recorded. One new call for the same texts is allowed: run the add or find again.\n";
    } else {
        write_table(out, "search", object({{"schema", "ghimera.corpus-search/1"}, {"corpus_id", store.id()}, {"corpus_config_sha256", config.identity()},
            {"max_query_chars", config.max_query_chars}, {"max_passage_hits", config.max_top_k}, {"max_results", std::min<long long>(10, config.max_top_k)},
            {"max_original_bytes", config.max_document_bytes}, {"max_response_bytes", 16777216}, {"max_title_chars", 240}, {"max_snippet_chars", 1200},
            {"minimum_cosine", config.minimum_cosine}, {"languages", Value::array()}, {"query_encoder", config.query_encoder.record}, {"retrieval", everything(config).record}}));
    }
    return 0;
}

}  // namespace

std::shared_ptr<Encoder> connect_encoder(const EmbeddingService& service, ServiceWire* other) {
    // One request to a call: the store writes each down before it is sent, so nothing is asked again here.
    struct Connected : Encoder {
        CurlServiceWire network;
        ai::EmbeddingClient client;
        ai::ServiceEncoder encoder{client, client, {0, 1, 1}, {}};
        Connected(const EmbeddingService& s, ServiceWire* other) : client(s, other ? *other : network) {}
        std::vector<std::vector<float>> encode(const std::vector<std::string>& texts, bool query) override { return encoder.encode(texts, query); }
        size_t dimensions() const override { return encoder.dimensions(); }
        std::string identity() const override { return encoder.identity(); }
        Value last_call() const override { return encoder.last_call(); }
    };
    if (service.http.credential_missing())
        throw CorpusError("the credential for " + service.http.endpoint + " is not in the environment" + (service.http.credential_env.empty() ? ": name its variable in --credentials FILE" : " (" + join(service.http.credential_env, " or ") + ")"));
    return std::make_shared<Connected>(service, other);
}

std::shared_ptr<Encoder> connected(const EmbeddingService& service) { return connect_encoder(service); }

std::shared_ptr<Library> open_library(const std::string& path) { return std::make_shared<Library>(load_corpus_config(path), connected); }

int store_command(const std::vector<std::string>& args, std::ostream& out, const std::function<bool()>& stopped, const EncoderMaker& make) {
    try {
        return run(args, out, stopped, make);
    } catch (const Usage&) {
        out << kUsage;
        return 2;
    }
}

}  // namespace ghn::corpus
