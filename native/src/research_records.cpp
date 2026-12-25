#include "research_records.hpp"

#include <algorithm>

#include "record_json.hpp"
#include "record_shapes.hpp"
#include "rx.hpp"
#include "url.hpp"
#include "util.hpp"

namespace ghn::research {

using ai::fields;
using ai::strings;

namespace {

constexpr size_t kMostNotes = 32;

std::vector<std::string> texts(const Value* list) {
    std::vector<std::string> out;
    if (list)
        for (const auto& one : list->as_array()) out.push_back(one.as_string());
    return out;
}

std::string percent_decoded(const std::string& text) {
    std::string out;
    for (size_t i = 0; i < text.size(); ++i) {
        const auto digit = [&](size_t at) { return at < text.size() && std::isxdigit(static_cast<unsigned char>(text[at])); };
        if (text[i] == '%' && digit(i + 1) && digit(i + 2)) out += static_cast<char>(std::stoi(text.substr(i + 1, 2), nullptr, 16)), i += 2;
        else out += text[i];
    }
    return utf8_sanitize(out);
}

std::string trimmed_right(const std::string& text) {
    const auto whole = "|" + text;
    return py_strip(whole).substr(1);
}

}  // namespace

Pages evidence_of(const Pages& pages) {
    Pages out;
    for (const auto& page : pages) {
        out.push_back(page);
        const auto* others = page->about.find("occurrences");
        if (!others) continue;
        for (auto other : others->as_array()) {
            other.erase("dedup");
            out.push_back(std::make_shared<const ai::KeptPage>(ai::page_of(record::read("Document", other))));
        }
    }
    return out;
}

Pages answer_order(const Pages& pages) {
    Pages out;
    std::copy_if(pages.begin(), pages.end(), std::back_inserter(out), [](const auto& page) { return page->reading.answer_rank() >= 0; });
    std::stable_sort(out.begin(), out.end(), [](const auto& a, const auto& b) { return a->reading.answer_rank() < b->reading.answer_rank(); });
    return out;
}

std::string cut_query(const std::string& text, size_t limit) {
    const auto letters = utf8_decode(text);
    if (letters.size() <= limit) return text;
    const auto whole = py_prefix(text, limit);
    auto cut = whole;
    if (!is_py_space(letters[limit]))
        if (const auto boundary = cut.find_last_of(" \t\n"); boundary != std::string::npos && boundary > 0 && !py_strip(cut.substr(0, boundary)).empty()) cut.resize(boundary);
    cut = trimmed_right(cut);
    return cut.empty() ? whole : cut;
}

Fitted cut_queries(const Array& queries, long long limit) {
    Fitted out;
    for (auto query : queries) {
        const auto original = query.str("text"), text = cut_query(original, static_cast<size_t>(limit));
        if (text != original) {
            auto cut = fields({{"original_text", original}, {"text", text}});
            if (record::given(query, "language")) cut.set("language", query.str("language"));
            out.truncated.push_back(cut);
            query.set("text", text);
        }
        out.queries.push_back(std::move(query));
    }
    return out;
}

Fitted balance_queries(const Array& queries, long long bound, const std::vector<std::string>& languages) {
    if (static_cast<long long>(queries.size()) <= bound) return {queries, {}, {}};
    using Lane = std::vector<size_t>;
    struct Language {
        std::string code;
        std::vector<std::pair<std::string, Lane>> questions;
    };
    std::vector<Language> found;
    for (size_t i = 0; i < queries.size(); ++i) {
        const auto code = queries[i].str("language"), question = queries[i].find("question_ids")->as_array().front().as_string();
        auto language = std::find_if(found.begin(), found.end(), [&](const auto& one) { return one.code == code; });
        if (language == found.end()) language = found.insert(found.end(), {code, {}});
        auto lane = std::find_if(language->questions.begin(), language->questions.end(), [&](const auto& one) { return one.first == question; });
        if (lane == language->questions.end()) lane = language->questions.insert(language->questions.end(), {question, {}});
        lane->second.push_back(i);
    }
    const auto place = [&](const Language& one) {
        const auto at = std::find(languages.begin(), languages.end(), one.code);
        return !one.code.empty() && at != languages.end() ? at - languages.begin() : static_cast<long>(languages.size());
    };
    std::stable_sort(found.begin(), found.end(), [&](const auto& a, const auto& b) { return place(a) < place(b); });
    const auto interleave = [](const std::vector<Lane>& lanes) {
        Lane merged;
        for (size_t depth = 0, seen = 1; seen; ++depth) {
            seen = 0;
            for (const auto& lane : lanes)
                if (depth < lane.size()) merged.push_back(lane[depth]), ++seen;
        }
        return merged;
    };
    std::vector<Lane> lanes;
    for (const auto& language : found) {
        std::vector<Lane> own;
        for (const auto& [_, lane] : language.questions) own.push_back(lane);
        lanes.push_back(interleave(own));
    }
    auto order = interleave(lanes);
    order.resize(static_cast<size_t>(std::max(0LL, bound)));
    const std::set<size_t> chosen(order.begin(), order.end());
    Fitted out;
    for (size_t i = 0; i < queries.size(); ++i) (chosen.count(i) ? out.queries : out.omitted).push_back(queries[i]);
    return out;
}

Array language_queries(const Value& questions, const Array& queries, const std::vector<std::string>& languages, long long max_chars) {
    Array added;
    for (const auto& question : questions.as_array()) {
        std::vector<const Value*> own;
        for (const auto& query : queries) {
            const auto ids = texts(query.find("question_ids"));
            if (std::find(ids.begin(), ids.end(), question.str("id")) != ids.end()) own.push_back(&query);
        }
        for (const auto& language : languages) {
            if (std::any_of(own.begin(), own.end(), [&](const auto* query) { return query->str("language") == language; })) continue;
            auto one = fields({{"text", own.empty() ? py_prefix(question.str("text"), static_cast<size_t>(max_chars)) : own.front()->str("text")}, {"question_ids", Array{question.str("id")}}});
            if (!own.empty())
                if (const auto* refs = own.front()->find("graph_refs"); refs && refs->size()) one.set("graph_refs", *refs);
            one.set("language", language);
            if (std::find(added.begin(), added.end(), one) == added.end()) added.push_back(std::move(one));
        }
    }
    return added;
}

Value planning_readings(const Pages& pages) {
    auto notes = Value::array();
    for (const auto& page : answer_order(pages)) {
        const auto& reading = page->reading;
        std::vector<std::string> queries, names;
        for (const auto& lead : reading.follow) if (lead.kind == "query") queries.push_back(lead.value);
        for (const auto& name : reading.names) names.push_back(name.kind + ": " + name.text);
        if (reading.informs.empty() && reading.contribution.empty() && queries.empty() && names.empty()) continue;
        auto note = fields({{"url", page->url}, {"language", reading.language}, {"relevance", reading.grade()}});
        if (!reading.informs.empty()) note.set("informs", strings(reading.informs));
        if (!reading.contribution.empty()) note.set("contribution", reading.contribution);
        if (!queries.empty()) note.set("queries", strings(queries));
        if (!names.empty()) note.set("names", strings(names));
        notes.push(std::move(note));
        if (notes.size() == kMostNotes) break;
    }
    return notes;
}

std::string scoring_anchor(const std::string& url, const std::string& title, const std::string& snippet) {
    const auto host_of = [](std::string host) { return starts_with(host, "www.") ? host.substr(4) : host; };
    const auto host = host_of(url_host(url));
    auto bare = host_of(utf8_casefold(py_strip(title)));
    while (ends_with(bare, "/")) bare.pop_back();
    if (!bare.empty() && bare != host && bare != "https://" + host && bare != "http://" + host) return title;
    static const Regex breaks(R"([/_.+\-%=?&]+)"), digits(R"(\A\p{Nd}+\z)");
    std::vector<std::string> words;
    const auto path = percent_decoded(url_split(url).path);
    size_t start = 0;
    const auto take = [&](size_t end) {
        const auto word = path.substr(start, end - start);
        const auto lower = ascii_lower(word);
        if (!word.empty() && !digits.search(word) && lower != "html" && lower != "htm" && lower != "php" && lower != "aspx") words.push_back(word);
    };
    for (const auto& hit : breaks.finditer(path)) take(hit.start), start = hit.end;
    take(path.size());
    std::vector<std::string> parts;
    for (const auto& part : {py_strip(title), join(words, " "), py_strip(snippet)}) if (!part.empty()) parts.push_back(part);
    return join(parts, " ");
}

SourcePolicy::SourcePolicy(const Value& research) : configured_only_(research.str("source_policy") == "configured_only"), most_(static_cast<size_t>(research.integer("max_source_hosts"))) {
    const auto allowed = texts(research.find("allowed_hosts")), denied = texts(research.find("denied_hosts"));
    allowed_ = {allowed.begin(), allowed.end()};
    denied_ = {denied.begin(), denied.end()};
    hosts_ = allowed_;
    shape_.content_types = texts(research.find("content_types"));
    shape_.allowed_ports.clear();
    for (const auto& port : research.find("allowed_ports")->as_array()) shape_.allowed_ports.push_back(static_cast<int>(port.as_int()));
    shape_.max_depth = research.integer("max_depth");
}

ai::Scope SourcePolicy::scope_for(std::vector<std::string> hosts) const {
    auto scope = shape_;
    scope.allowed_hosts = std::move(hosts);
    return scope;
}

bool SourcePolicy::accept(const std::string& url) {
    const auto host = url_host(url);
    if (host.empty() || denied_.count(host)) return false;
    const bool known = hosts_.count(host);
    if (!known && (configured_only_ || hosts_.size() >= most_)) return false;
    try {
        const auto scope = scope_for({host});
        scope.check();
        if (!scope.permits(url)) return false;
    } catch (const std::invalid_argument&) {
        return false;
    }
    hosts_.insert(host);
    return true;
}

void SourcePolicy::include(const std::vector<std::string>& hosts) {
    auto all = hosts_;
    all.insert(hosts.begin(), hosts.end());
    if (all.size() > most_) throw AiError("research_contract", "the sites that citations led to are over research.max_source_hosts");
    hosts_ = std::move(all);
}

std::optional<ai::Scope> SourcePolicy::scope() const {
    if (hosts_.empty()) return std::nullopt;
    return scope_for(hosts());
}

void SourcePolicy::restore(const std::vector<std::string>& hosts, const std::set<std::string>& seen) {
    const std::set<std::string> held(hosts.begin(), hosts.end());
    const auto fits = [&](const std::string& host) { return !denied_.count(host) && (allowed_.count(host) || (!configured_only_ && seen.count(host))); };
    if (held.size() != hosts.size() || held.size() > most_ || !std::all_of(held.begin(), held.end(), fits))
        throw std::invalid_argument("the saved run reads sites that its recipe, seeds and log do not explain");
    hosts_ = held;
}

graph::GraphDocument graph_document(const ai::KeptPage& page) {
    graph::GraphDocument out{.url = page.url, .sha256 = page.sha256, .text = page.text, .title = page.title, .language = page.language};
    for (const char* key : {"transport", "local_input", "human_browser", "source_refresh"})
        if (record::given(page.about, key)) out.provenance.set(key, *page.about.find(key));
    if (record::given(page.about, "images")) out.images = page.about.find("images")->as_array();
    if (const auto* extracted = page.about.find("extracted"))
        if (const auto* scan = extracted->find("pdf_transcription"); scan && scan->is_object()) out.pdf_reading = graph::pdf_reading(*scan);
    return out;
}

}  // namespace ghn::research
