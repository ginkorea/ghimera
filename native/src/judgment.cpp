#include "judgment.hpp"

#include <algorithm>
#include <set>

#include "record_json.hpp"
#include "strict.hpp"
#include "util.hpp"

namespace ghn::ai {

using strict::refuse;

JudgmentRules read_judgment(const json::Value& raw, const std::string& where) {
    strict::Model m(raw, where);
    JudgmentRules r;
    r.schema = m.literal("schema", "", {"ghimera.document-judgment/1", "ghimera.document-judgment/2", "ghimera.document-judgment/3"}, true);
    m.literal("selection", "", {"scored_native_windows"}, true);
    const auto count = [&](const char* key, long long low) {
        if (!m.get(key)) refuse(where + "." + key, "is required");
        return m.integer(key, 0, low);
    };
    r.max_windows = count("max_windows", 1);
    r.first_look_max_chars = count("first_look_max_chars", 1);
    r.expanded_look_max_chars = count("expanded_look_max_chars", 1);
    r.padding_chars = count("padding_chars", 0);
    m.literal("incomplete_rejection", "", {"hold"}, true);
    if (m.get("keep_at_or_above")) r.keep_at_or_above = m.flt("keep_at_or_above", 0, -1, true, 1);
    const bool profile = m.get("prompt_profile") != nullptr, layout = m.get("input_layout") != nullptr;
    if (profile) m.literal("prompt_profile", "", {"contribution_relevance"});
    if (layout) m.literal("input_layout", "", {"source_first"});
    m.finish();
    if (r.first_look_max_chars > r.expanded_look_max_chars) refuse(where, "first_look_max_chars is at most expanded_look_max_chars");
    if (profile != !ends_with(r.schema, "/1")) refuse(where + ".prompt_profile", "goes with schema /2 and /3, which need it, and not with /1");
    if (layout != ends_with(r.schema, "/3")) refuse(where + ".input_layout", "goes with schema /3, which needs it, and only with it");
    r.record = m.out();
    return r;
}

ChosenSpans choose_spans(const json::Value& similarity, long long max_windows, long long max_chars, long long window_chars, long long padding_chars) {
    using Span = std::pair<long long, long long>;
    const auto length = [](const std::vector<Span>& spans) {
        long long total = 0;
        for (const auto& [start, end] : spans) total += end - start;
        return total;
    };
    std::set<std::string> omitted;
    if (similarity.integer("omitted_chars")) omitted.insert("scoring_omissions");
    struct Seed { double cosine; long long start, end; };
    std::vector<Seed> seeds;
    for (const auto& window : similarity.find("windows")->as_array())
        seeds.push_back({window.find("cosine")->as_number(), window.integer("start"), window.integer("end")});
    std::sort(seeds.begin(), seeds.end(), [](const auto& a, const auto& b) { return std::tie(b.cosine, a.start, a.end) < std::tie(a.cosine, b.start, b.end); });
    std::vector<Span> spans;
    for (const auto& seed : seeds) {
        if (std::any_of(spans.begin(), spans.end(), [&](const auto& span) { return span.first <= seed.start && seed.end <= span.second; })) continue;
        const auto room = max_chars - length(spans), size = seed.end - seed.start;
        if (size > std::min(window_chars, room)) { omitted.insert("max_chars"); continue; }
        const auto extra = std::min({2 * padding_chars, window_chars - size, room - size});
        Span joined{std::max(0LL, seed.start - extra / 2), 0};
        joined.second = std::min<long long>(similarity.integer("total_chars"), seed.end + extra - (seed.start - joined.first));
        const auto [start, end] = joined;
        std::vector<Span> rest;
        for (const auto& span : spans) {
            if (span.first <= end && start <= span.second) joined = {std::min(joined.first, span.first), std::max(joined.second, span.second)};
            else rest.push_back(span);
        }
        if (joined.second - joined.first > window_chars || static_cast<long long>(rest.size()) >= max_windows) { omitted.insert("max_windows"); continue; }
        rest.push_back(joined);
        if (length(rest) > max_chars) { omitted.insert("max_chars"); continue; }
        std::sort(rest.begin(), rest.end());
        spans = std::move(rest);
    }
    if (spans.empty()) throw AiError("adapter_contract", "no scored passage fits the judge's limits");
    return {spans, {omitted.begin(), omitted.end()}};
}

json::Value scored_passages(const KeptPage& page, const std::string& question, const StepRows& rows, const JudgmentRules& rules,
                            long long window_chars, bool second_look) {
    const auto need = [](bool holds, const char* why) { if (!holds) throw AiError("adapter_contract", why); };
    need(page.scanned.empty(), "passages of a scanned page's transcription are not chosen by score");
    const json::Value* row = nullptr;
    for (const auto* one : rows)
        if (const auto* source = one->find("scoring_source"); source && source->str("source_url") == page.url && source->str("source_sha256") == page.sha256) row = one;
    need(row, "the page was not scored in this run");
    const auto& source = *row->find("scoring_source");
    const auto place = source.integer("reading_sequence", -1);
    need(place >= 0 && place < row->integer("sequence"), "the text that was scored is not in the log");
    const auto& read = *rows[static_cast<size_t>(place)];
    const auto* reading = read.find("scoring_reading");
    const auto text_sha256 = sha256_hex(page.text), goal = sha256_hex(question);
    need(reading && record_digest(read) == source.str("reading_sha256") && reading->str("native_text") == page.text &&
             reading->str("parser_sha256") == record_digest(page.parse) && source.str("text_sha256") == text_sha256,
         "the page's text is not the one that was scored");
    const auto& similarity = *row->find("similarity");
    const Chars letters(page.text);
    need(similarity.str("text_sha256") == text_sha256 && similarity.str("goal_sha256") == goal && similarity.integer("total_chars") == static_cast<long long>(letters.size()),
         "the scores belong to another text or question");
    for (const auto& window : similarity.find("windows")->as_array())
        need(window.str("reference_source_id") == "intent:" + goal && window.str("reference_text_sha256") == goal &&
                 sha256_hex(letters.slice(static_cast<size_t>(window.integer("start")), static_cast<size_t>(window.integer("end")))) == window.str("text_sha256"),
             "a scored passage is not a span of the page's text");
    const auto chosen = choose_spans(similarity, rules.max_windows, second_look ? rules.expanded_look_max_chars : rules.first_look_max_chars, window_chars, rules.padding_chars);
    json::Array windows;
    long long selected = 0;
    for (const auto& [start, end] : chosen.spans) {
        json::Array anchors;
        for (const auto& seed : similarity.find("windows")->as_array())
            if (start <= seed.integer("start") && seed.integer("end") <= end) anchors.push_back(seed);
        const auto text = letters.slice(static_cast<size_t>(start), static_cast<size_t>(end));
        windows.push_back(fields({{"start", start}, {"end", end}, {"text", text}, {"text_sha256", sha256_hex(text)}, {"anchors", anchors}}));
        selected += end - start;
    }
    const auto total = static_cast<long long>(letters.size());
    return fields({{"schema", "ghimera.scored-native-context/1"}, {"source_url", page.url}, {"source_sha256", page.sha256}, {"text_sha256", text_sha256},
                   {"goal_sha256", goal}, {"references_sha256", similarity.str("references_sha256")}, {"scoring_sequence", *row->find("sequence")},
                   {"scoring_sha256", record_digest(*row)}, {"scoring_source", source}, {"total_chars", total}, {"selected_chars", selected},
                   {"omitted_chars", total - selected}, {"windows", windows}, {"omissions", strings(chosen.omissions)}});
}

Disposition reading_disposition(const PageReading& reading, long long omitted_chars, bool second_look, double document_cosine, double keep_at_or_above) {
    if (reading.decision == "hold")
        return second_look ? Disposition{"accept", "background", "undecided_after_second_look"} : Disposition{"hold", "", "native_model_decision"};
    const auto grade = !reading.relevance.empty() ? reading.relevance : reading.decision == "reject" ? "unrelated" : "";
    if (grade != "unrelated") return {"accept", grade, "native_model_decision"};
    if (document_cosine >= keep_at_or_above) return {"accept", "background", "similarity_floor"};
    if (omitted_chars > 0 && !second_look) return {"hold", "", "incomplete_unrelated_hold"};
    return {"accept", "unrelated", "unrelated_kept"};
}

}  // namespace ghn::ai
