#include "scoring.hpp"

#include <algorithm>
#include <cmath>
#include <future>
#include <set>

#include "record_json.hpp"
#include "url.hpp"
#include "util.hpp"

namespace ghn::ai {

using strict::refuse;

namespace {

std::vector<double> unit_vector(const std::vector<double>& vector) {
    // Scaled first, so that large finite parts cannot overflow the length.
    double scale = 0;
    for (const auto x : vector) scale = std::max(scale, std::abs(x));
    if (vector.empty() || !std::isfinite(scale) || scale == 0) throw std::invalid_argument("a vector is empty, all zeros or not finite");
    std::vector<double> out, squares;
    for (const auto x : vector) {
        out.push_back(x / scale);
        squares.push_back(out.back() * out.back());
    }
    const double norm = std::sqrt(exact_sum(squares));
    for (auto& x : out) x /= norm;
    return out;
}

std::vector<std::string> folded_words(const std::string& question) {
    std::vector<std::string> out;
    for (auto& word : py_split(utf8_casefold(question)))
        if (std::find(out.begin(), out.end(), word) == out.end()) out.push_back(std::move(word));
    return out;
}

std::vector<double> numbers(const json::Value& list) {
    std::vector<double> out;
    for (const auto& x : list.as_array()) out.push_back(x.as_number());
    return out;
}

std::string encoder_text(const EmbeddingService& service, const std::string& text) { return sha256_hex(service.text_prefix + text); }

}  // namespace

double exact_sum(const std::vector<double>& values) {
    std::vector<double> parts;  // increasing in size, none overlapping another
    for (auto x : values) {
        size_t kept = 0;
        for (auto y : parts) {
            if (std::abs(x) < std::abs(y)) std::swap(x, y);
            const volatile double high = x + y, rest = high - x;
            const double low = y - rest;
            if (low != 0) parts[kept++] = low;
            x = high;
        }
        parts.resize(kept);
        parts.push_back(x);
    }
    if (parts.empty()) return 0;
    auto n = parts.size() - 1;
    double high = parts[n], low = 0;
    while (n > 0) {
        const double x = high, y = parts[--n];
        const volatile double sum = x + y, rest = sum - x;
        high = sum;
        low = y - rest;
        if (low != 0) break;
    }
    // Halfway between two doubles, the parts still left say which way to round.
    if (n > 0 && ((low < 0 && parts[n - 1] < 0) || (low > 0 && parts[n - 1] > 0))) {
        const volatile double y = low * 2, x = high + y;
        if (y == x - high) high = x;
    }
    return high;
}

ScoringRules read_scoring(const json::Value& raw, const std::string& where) {
    refuse_removed(raw, {"encoding_call_budget", "encoding_char_budget"}, where);
    strict::Model m(raw, where);
    ScoringRules r;
    r.schema = m.literal("schema", "", {"chimera.scoring/1", "ghimera.scoring/2", "ghimera.scoring/3"}, true);
    const auto* encoder = m.get("encoder");
    if (!encoder) refuse(where + ".encoder", "is required");
    r.encoder = read_embedding_service(*encoder, where + ".encoder");
    r.record = fields({{"schema", r.schema}, {"encoder", r.encoder.record}});
    if (const auto* query = m.get("query_encoder")) {
        r.query_encoder = read_embedding_service(*query, where + ".query_encoder");
        r.record.set("query_encoder", r.query_encoder->record);
    }
    r.by_intent = m.literal("reference_source", "pinned", {"pinned", "intent"}) == "intent";
    if (r.by_intent) r.record.set("reference_source", "intent");
    if (m.get("references_sha256")) {
        r.references_sha256 = m.str("references_sha256", "");
        if (r.references_sha256.size() != 64 || r.references_sha256.find_first_not_of("0123456789abcdef") != std::string::npos)
            refuse(where + ".references_sha256", "is a SHA-256 digest in lower case");
        r.record.set("references_sha256", r.references_sha256);
    }
    const auto count = [&](const char* key, long long low = 1) {
        if (!m.get(key)) refuse(where + "." + key, "is required");
        const auto n = m.integer(key, 0, low);
        r.record.set(key, n);
        return n;
    };
    r.window_chars = count("window_chars");
    r.overlap_chars = count("overlap_chars", 0);
    r.max_windows = count("max_windows");
    r.max_links = count("max_links");
    r.max_reference_chunks = count("max_reference_chunks");
    r.max_anchor_chars = count("max_anchor_chars");
    if (!m.get("keyword_weight")) refuse(where + ".keyword_weight", "is required");
    r.keyword_weight = m.flt("keyword_weight", 0, 0, true, 1);
    r.record.set("keyword_weight", r.keyword_weight);
    if (const auto* recovery = m.get("run_encoding_recovery")) {
        refuse_removed(*recovery, {"max_total_result_bytes"}, where + ".run_encoding_recovery");
        strict::Model one(*recovery, where + ".run_encoding_recovery");
        one.literal("schema", "", {"ghimera.run-encoding-recovery/1"}, true);
        if (!one.get("max_result_bytes")) refuse(one.where() + ".max_result_bytes", "is required");
        one.integer("max_result_bytes", 0, 1);
        one.literal("unknown_policy", "", {"hold"}, true);
        one.finish();
        r.record.set("run_encoding_recovery", one.out());
        r.log_vectors = true;
    }
    m.finish();
    if ((r.schema == "ghimera.scoring/3") != r.log_vectors) refuse(where, "run_encoding_recovery goes with schema ghimera.scoring/3, and only with it");
    if (r.query_encoder && !r.by_intent) refuse(where + ".query_encoder", "needs reference_source = \"intent\"");
    if (r.schema == "chimera.scoring/1" && r.query_encoder) refuse(where + ".query_encoder", "needs schema ghimera.scoring/2 or /3");
    if ((r.schema == "ghimera.scoring/2" || (r.schema == "ghimera.scoring/3" && r.by_intent)) && !r.query_encoder)
        refuse(where + ".query_encoder", "is required by schema " + r.schema);
    if (r.query_encoder && (r.query_encoder->model_id != r.encoder.model_id || r.query_encoder->revision != r.encoder.revision ||
                            r.query_encoder->dimensions != r.encoder.dimensions))
        refuse(where, "encoder and query_encoder name the same model, revision and dimensions");
    if (r.by_intent != r.references_sha256.empty()) refuse(where + ".references_sha256", "goes with pinned vectors, and only with them");
    if (r.overlap_chars >= r.window_chars) refuse(where + ".overlap_chars", "is below window_chars");
    if (r.window_chars + static_cast<long long>(py_len(r.encoder.text_prefix)) > r.encoder.max_text_chars)
        refuse(where + ".window_chars", "with the encoder's text_prefix is at most its max_text_chars");
    return r;
}

References::References(json::Value record) : record_(std::move(record)) {
    const auto need = [](bool holds, const char* why) { if (!holds) throw std::invalid_argument(why); };
    need(record_.is_object() && record_.str("schema") == "chimera.embedding-references/1" && record_.size() == 6 &&
             !py_strip(record_.str("model_id")).empty() && !py_strip(record_.str("revision")).empty() && record_.has("text_prefix"),
         "reference vectors name their schema, model, revision, text_prefix, dimensions and chunks");
    const auto dimensions = record_.integer("dimensions");
    const auto* chunks = record_.find("chunks");
    need(dimensions > 0 && chunks && chunks->is_array() && chunks->size() > 0, "reference vectors have dimensions and at least one chunk");
    json::Array settled;
    std::set<std::string> seen;
    for (const auto& chunk : chunks->as_array()) {
        const auto* vector = chunk.find("vector");
        const auto digest = chunk.str("text_sha256");
        need(chunk.size() == 3 && !chunk.str("source_id").empty() && digest.size() == 64 && vector && vector->is_array(), "a reference chunk has source_id, text_sha256 and vector");
        need(static_cast<long long>(vector->size()) == dimensions, "a reference vector has another size than dimensions says");
        need(seen.insert(chunk.str("source_id") + "\n" + digest).second, "a reference chunk stands there twice");
        const auto values = numbers(*vector);
        units_.push_back(unit_vector(values));
        settled.push_back(fields({{"source_id", chunk.str("source_id")}, {"text_sha256", digest}, {"vector", json::Array(values.begin(), values.end())}}));
    }
    record_ = fields({{"schema", "chimera.embedding-references/1"}, {"model_id", record_.str("model_id")}, {"revision", record_.str("revision")},
                      {"text_prefix", record_.str("text_prefix")}, {"dimensions", dimensions}, {"chunks", settled}});
    sha256_ = record_digest(record_);
}

std::pair<double, size_t> References::nearest(const std::vector<double>& vector) const {
    const auto current = unit_vector(vector);
    double best = -2;
    size_t which = 0;
    std::vector<double> products(current.size());
    for (size_t i = 0; i < units_.size(); ++i) {
        if (units_[i].size() != current.size()) throw AiError("adapter_contract", "a vector has another size than the references");
        for (size_t k = 0; k < current.size(); ++k) products[k] = current[k] * units_[i][k];
        const auto cosine = std::clamp(exact_sum(products), -1.0, 1.0);
        if (cosine > best) { best = cosine; which = i; }
    }
    return {best, which};
}

References read_references(const std::string& path, const ScoringRules& rules) {
    const auto fail = [&](const std::string& why) -> std::invalid_argument { return std::invalid_argument(path + ": " + why); };
    try {
        References out(json::parse(read_file(path)));
        const auto& r = out.record();
        const auto& s = rules.encoder;
        if (out.sha256() != rules.references_sha256) throw std::invalid_argument("these are not the vectors scoring.references_sha256 names (they are " + out.sha256() + ")");
        if (static_cast<long long>(r.find("chunks")->size()) > rules.max_reference_chunks) throw std::invalid_argument("more vectors than scoring.max_reference_chunks");
        if (r.str("model_id") != s.model_id || r.str("revision") != s.revision || r.integer("dimensions") != s.dimensions || r.str("text_prefix") != s.text_prefix)
            throw std::invalid_argument("these vectors were made by another encoder than scoring.encoder");
        return out;
    } catch (const std::exception& e) {
        throw fail(e.what());
    }
}

json::Value Question::json() const { return fields({{"text", text}, {"seeds", strings(seeds)}}); }

double keyword_score(const std::string& question, const PageLink& link) {
    const auto written = utf8_casefold(link.url + " " + link.anchor);
    const auto words = folded_words(question);
    return std::any_of(words.begin(), words.end(), [&](const auto& word) { return written.find(word) != std::string::npos; }) ? 1 : 0;
}

std::pair<std::string, long long> link_input(const PageLink& link, const ScoringRules& rules) {
    const auto& service = rules.encoder;
    const auto most = std::min(service.max_text_chars, service.max_input_chars) - static_cast<long long>(py_len(service.text_prefix));
    const auto anchor = py_prefix(link.anchor, static_cast<size_t>(rules.max_anchor_chars));
    const auto full = static_cast<long long>(py_len(link.url) + 1 + py_len(anchor));
    if (full <= most) return {link.url + "\n" + anchor, 0};
    const auto parts = url_split(link.url);
    const auto head = py_prefix(parts.scheme + "://" + parts.netloc + parts.path, static_cast<size_t>(std::max(1LL, most - 1)));
    const auto text = head + "\n" + py_prefix(anchor, static_cast<size_t>(std::max(0LL, most - 1 - static_cast<long long>(py_len(head)))));
    return {text, full - static_cast<long long>(py_len(text))};
}

std::vector<std::pair<long long, long long>> scored_windows(const std::string& text, const std::string& question, const ScoringRules& rules) {
    const auto words = folded_words(question);
    const Chars letters(text);
    const auto size = static_cast<long long>(letters.size());
    std::vector<std::pair<long long, long long>> ranked;  // most words first, then the earliest
    for (long long start = 0; start < size; start += rules.window_chars - rules.overlap_chars) {
        const auto window = letters.slice(static_cast<size_t>(start), static_cast<size_t>(start + rules.window_chars));
        if (py_strip(window).empty()) continue;
        const auto folded = utf8_casefold(window);
        ranked.emplace_back(-std::count_if(words.begin(), words.end(), [&](const auto& word) { return folded.find(word) != std::string::npos; }), start);
    }
    std::sort(ranked.begin(), ranked.end());
    if (static_cast<long long>(ranked.size()) > rules.max_windows) ranked.resize(static_cast<size_t>(rules.max_windows));
    std::vector<std::pair<long long, long long>> out;
    for (const auto& [_, start] : ranked) out.emplace_back(start, std::min(start + rules.window_chars, size));
    std::sort(out.begin(), out.end());
    return out;
}

std::vector<PageLink> KeywordScorer::score(const Question& question, const KeptPage& page, StepLog&, RunSpend&) {
    auto links = page.links;
    for (auto& link : links) link.score = keyword_score(question.text, link);
    std::stable_sort(links.begin(), links.end(), [](const auto& a, const auto& b) { return a.score > b.score; });
    return links;
}

long long parser_row(const KeptPage& page, const StepRows& rows) {
    for (auto row = rows.rbegin(); row != rows.rend(); ++row)
        if ((*row)->str("event") == "extraction" && (*row)->str("url") == page.url && (*row)->find("refusal")->is_null())
            if (const auto* parse = (*row)->find(page.parsed_as); parse && *parse == page.parse) return (*row)->integer("sequence");
    return -1;
}

MeaningScorer::MeaningScorer(ScoringRules rules, BatchEncoder& passages, BatchEncoder& queries, Options options)
    : rules_(std::move(rules)), passages_(passages), queries_(queries), options_(std::move(options)) {
    if (rules_.by_intent == options_.references.has_value()) throw std::invalid_argument("pinned scoring needs its reference vectors, and scoring by the question makes its own");
    if (!rules_.by_intent && options_.references->sha256() != rules_.references_sha256) throw std::invalid_argument("the reference vectors are not the pinned ones");
    if (rules_.log_vectors != (options_.vectors != nullptr)) throw std::invalid_argument("scoring.run_encoding_recovery needs the run's log ([journal])");
    if (!(passages_.service().record == rules_.encoder.record) || !(queries_.service().record == rules_.intent_encoder().record))
        throw std::invalid_argument("the encoders are not the ones [scoring] names");
}

// Logs the text about to be scored and gives the proof that ties the scores to it.
json::Value MeaningScorer::read_from(const KeptPage& page, StepLog& log) const {
    const auto rows = log.rows();
    const auto parser = parser_row(page, rows);
    if (parser < 0) throw AiError("adapter_contract", "a page is scored whose reading was not logged");
    const auto reading = fields({{"schema", "ghimera.scoring-native-reading/1"}, {"source_url", page.url}, {"source_sha256", page.sha256},
                                 {"text_sha256", sha256_hex(page.text)}, {"parser_sequence", parser}, {"parser_sha256", record_digest(page.parse)},
                                 {"native_text", page.text}});
    long long place = -1;
    if (options_.vectors)  // a run that goes on scores the reading it had logged, so its vectors are still for it
        for (const auto* row : rows)
            if (const auto* kept = row->find("scoring_reading"); kept && *kept == reading) place = row->integer("sequence");
    if (place < 0)
        place = log.append(step("scoring_source", "private_native_reading_before_encoding_not_accepted_content", {{"url", page.url}, {"scoring_reading", reading}}));
    const auto& row = *log.rows()[static_cast<size_t>(place)];
    return fields({{"schema", "ghimera.scoring-source/1"}, {"source_url", page.url}, {"source_sha256", page.sha256}, {"text_sha256", reading.str("text_sha256")},
                   {"reading_sequence", place}, {"reading_sha256", record_digest(row)}});
}

std::vector<std::vector<double>> MeaningScorer::encode(BatchEncoder& encoder, const std::vector<std::string>& texts, const json::Value& url, StepLog& log, RunSpend& spend) {
    const auto& service = encoder.service();
    const auto attempt = [&](const std::vector<std::string>& batch) {
        const auto chars = encoding_chars(service, batch);
        ++spend.encoding_calls;
        spend.encoding_chars += chars;
        const auto record = [&](const json::Value& call, const json::Value& refusal, const std::string& detail) {
            auto row = step("encoding", call.str("outcome"), {{"model", service.identity()}, {"url", url}, {"refusal", refusal}, {"encoding_call", call}});
            if (!detail.empty()) row.set("detail", detail);
            log.append(std::move(row));
        };
        try {
            auto made = encoder.encode_batch(batch);
            const auto expected = encoding_record(service, batch, "");
            made.check(service);
            if (!(*made.call.find("service") == service.record) || !(*made.call.find("input_sha256") == *expected.find("input_sha256")) || made.call.integer("input_chars") != chars)
                throw std::invalid_argument("the encoder answered for other texts");
            record(made.call, {}, "");
            return made;
        } catch (const AiCallError& e) {
            record(e.evidence, e.code, e.what());
            throw;
        } catch (const std::exception& e) {
            auto call = encoding_record(service, batch, "");  // nothing the adapter said can be trusted
            call.set("telemetry", "unavailable");
            record(call, "adapter_contract", e.what());
            throw AiError("adapter_contract", e.what());
        }
    };
    std::vector<std::vector<double>> out;
    const auto batches = encoding_batches(service, texts);
    std::vector<std::future<EncodingBatch>> calls;
    for (const auto& [_, batch] : batches)
        calls.push_back(std::async(batches.size() > 1 ? std::launch::async : std::launch::deferred,
                                   [&, &some = batch] { return retry_transient(options_.retry, [&] { return attempt(some); }, options_.sleep); }));
    std::exception_ptr failed;  // every call ends and is logged before the first failure is passed on
    for (auto& call : calls) {
        try {
            for (auto& vector : call.get().vectors) out.push_back(std::move(vector));
        } catch (...) {
            if (!failed) failed = std::current_exception();
        }
    }
    if (failed) std::rethrow_exception(failed);
    return out;
}

const References& MeaningScorer::references(const Question& question, StepLog& log, RunSpend& spend, const json::Value& scope) {
    if (options_.references) return *options_.references;
    const auto& service = queries_.service();
    const auto goal = sha256_hex(question.text), input = encoder_text(service, question.text);
    std::lock_guard lock(intent_mu_);
    if (intent_) {
        if (intent_sha256_ != goal) throw std::logic_error("one scorer serves one question");
        return *intent_;
    }
    const auto keep = [&](const json::Value& record) -> const References& {
        intent_.emplace(record);
        intent_sha256_ = goal;
        return *intent_;
    };
    for (const auto* row : log.rows()) {  // a run that goes on has them already
        const auto* held = row->find("intent_reference");
        if (!held) continue;
        const auto place = held->integer("encoding_sequence", -1);
        const auto rows = log.rows();
        const auto* call = place >= 0 && place < row->integer("sequence") ? rows[static_cast<size_t>(place)]->find("encoding_call") : nullptr;
        const auto& record = *held->find("references");
        if (held->str("goal_sha256") != goal || !call || call->str("outcome") != "success" || !(*call->find("service") == service.record) ||
            !(*call->find("input_sha256") == strings({input})) || record.str("model_id") != service.model_id || record.str("revision") != service.revision ||
            record.str("text_prefix") != service.text_prefix || record.integer("dimensions") != service.dimensions)
            throw AiError("adapter_contract", "the log's vector of the question belongs to another question or encoder");
        return keep(record);
    }
    const auto vectors = options_.vectors ? options_.vectors->encode(scope, "intent", queries_, {question.text}) : encode(queries_, {question.text}, {}, log, spend);
    const auto& vector = vectors.at(0);
    const auto record = fields({{"schema", "chimera.embedding-references/1"}, {"model_id", service.model_id}, {"revision", service.revision}, {"text_prefix", service.text_prefix},
                                {"dimensions", service.dimensions},
                                {"chunks", json::Array{fields({{"source_id", "intent:" + goal}, {"text_sha256", goal}, {"vector", json::Array(vector.begin(), vector.end())}})}}});
    long long encoded = -1;
    for (const auto* row : log.rows())
        if (const auto* call = row->find("encoding_call"); call && call->is_object() && call->str("outcome") == "success" && *call->find("service") == service.record &&
                                                           *call->find("input_sha256") == strings({input}))
            encoded = row->integer("sequence");
    if (encoded < 0) throw AiError("adapter_contract", "the call that encoded the question is not in the log");
    log.append(step("intent_reference", "original_intent_reference_not_probability",
                    {{"model", service.identity()}, {"intent_reference", fields({{"schema", "chimera.intent-reference/1"}, {"goal_sha256", goal}, {"encoding_sequence", encoded}, {"references", record}})}}));
    return keep(record);
}

std::vector<PageLink> MeaningScorer::score(const Question& question, const KeptPage& page, StepLog& log, RunSpend& spend) {
    // With kept vectors the log's order says which call is which, so pages take turns.
    std::unique_lock<std::mutex> turn(turn_, std::defer_lock);
    if (options_.vectors) turn.lock();
    json::Value source;
    if (options_.keep_readings || options_.vectors) source = read_from(page, log);
    const auto spans = scored_windows(page.text, question.text, rules_);
    if (spans.empty()) throw PageRefused("extraction_failed", "the page has no text to score");

    auto links = page.links;
    std::stable_sort(links.begin(), links.end(), [&](const auto& a, const auto& b) { return keyword_score(question.text, a) > keyword_score(question.text, b); });
    if (static_cast<long long>(links.size()) > rules_.max_links) links.resize(static_cast<size_t>(rules_.max_links));
    const Chars letters(page.text);
    std::vector<std::string> texts;
    json::Array windows, link_texts;
    for (const auto& [start, end] : spans) {
        texts.push_back(letters.slice(static_cast<size_t>(start), static_cast<size_t>(end)));
        windows.push_back(json::Array{start, end});
    }
    std::vector<long long> cuts;
    for (const auto& link : links) {
        auto [text, cut] = link_input(link, rules_);
        link_texts.push_back(text);
        texts.push_back(std::move(text));
        cuts.push_back(cut);
    }
    const json::Value url = page.canonical_url ? json::Value(*page.canonical_url) : json::Value();
    json::Value scope;
    if (options_.vectors) {
        json::Array found;
        for (const auto& link : page.links) found.push_back(fields({{"url", link.url}, {"anchor", link.anchor}, {"score", link.score}}));
        auto page_record = fields({{"title", page.title}, {"text", page.text}, {"language", page.language}, {"links", found}, {"byline", {}}, {"date", {}}, {"canonical_url", url},
                                   {"extraction", {}}, {"document_parse", {}}, {"document_layout", {}}, {"references", json::Array{}}});
        page_record.set(page.parsed_as, page.parse);
        scope = fields({{"goal_text", question.text}, {"document_sha256", record_digest(page_record)}, {"canonical_url", url}, {"source", source},
                        {"windows", windows}, {"link_inputs", link_texts}});
    }
    const auto& references = this->references(question, log, spend, scope);
    const auto vectors = options_.vectors ? options_.vectors->encode(scope, "source", passages_, texts) : encode(passages_, texts, url, log, spend);

    json::Array seen, link_records;
    double best = -2;
    long long selected = 0, before = 0;
    for (size_t i = 0; i < spans.size(); ++i) {
        const auto& [start, end] = spans[i];
        const auto [cosine, which] = references.nearest(vectors[i]);
        const auto& chunk = references.record().find("chunks")->as_array()[which];
        seen.push_back(fields({{"start", start}, {"end", end}, {"text_sha256", sha256_hex(texts[i])}, {"cosine", cosine},
                               {"reference_source_id", chunk.str("source_id")}, {"reference_text_sha256", chunk.str("text_sha256")}}));
        best = std::max(best, cosine);
        selected += std::max(0LL, end - std::max(start, before));
        before = std::max(before, end);
    }
    for (size_t i = 0; i < links.size(); ++i) {
        const auto cosine = references.nearest(vectors[spans.size() + i]).first;
        const auto keyword = keyword_score(question.text, links[i]);
        links[i].score = rules_.keyword_weight * keyword + (1.0 - rules_.keyword_weight) * std::max(0.0, cosine);
        auto one = fields({{"url", links[i].url}, {"input_sha256", sha256_hex(texts[spans.size() + i])}, {"cosine", cosine}, {"keyword_score", keyword},
                           {"score", links[i].score}, {"omitted_anchor_chars", std::max(0LL, static_cast<long long>(py_len(links[i].anchor)) - rules_.max_anchor_chars)}});
        if (cuts[i]) one.set("omitted_chars", cuts[i]);
        link_records.push_back(one);
    }
    const auto total = static_cast<long long>(letters.size());
    const auto similarity = fields({{"schema", "chimera.similarity/1"}, {"text_sha256", sha256_hex(page.text)}, {"references_sha256", references.sha256()},
                                    {"goal_sha256", sha256_hex(question.text)}, {"total_chars", total}, {"selected_chars", selected}, {"omitted_chars", total - selected},
                                    {"windows", seen}, {"links", link_records}, {"omitted_links", page.links.size() - links.size()}, {"document_cosine", best}});
    auto row = step("scoring", rules_.by_intent ? "intent_cosine_not_probability" : "shelf_cosine_not_probability",
                    {{"url", url}, {"model", passages_.service().identity()}, {"similarity", similarity}});
    if (!source.is_null()) row.set("scoring_source", source);
    log.append(std::move(row));
    std::stable_sort(links.begin(), links.end(), [](const auto& a, const auto& b) { return a.score > b.score; });
    return links;
}

}  // namespace ghn::ai
