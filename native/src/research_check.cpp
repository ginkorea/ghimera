#include "delegated_evidence.hpp"
#include "research_check.hpp"

#include <algorithm>
#include <map>
#include <optional>
#include <set>

#include "chars.hpp"
#include "graph.hpp"
#include "graph_jobs.hpp"
#include "judgment.hpp"
#include "model_log.hpp"
#include "record_json.hpp"
#include "record_shapes.hpp"
#include "references.hpp"
#include "profile_reader.hpp"
#include "research_records.hpp"
#include "run_vectors.hpp"
#include "scoring.hpp"
#include "search_history.hpp"
#include "source_check.hpp"
#include "source_work.hpp"
#include "url.hpp"

namespace ghn::research {

using ai::fields;

using record::given;

namespace {

void holds(bool good, const std::string& why) {
    if (!good) throw JournalError("the result does not agree with the run's records: " + why);
}

const Value* part(const Value& from, const char* key) { return given(from, key) ? from.find(key) : nullptr; }
Value whole(const Value& from, const char* key) { return given(from, key) ? *from.find(key) : Value(); }

// ── what a result says, held against the log it carries ──

const Array& items(const Value& from, const char* key) {  // a list that is empty may be left out
    static const Array none;
    const auto* list = from.find(key);
    return list && list->is_array() ? list->as_array() : none;
}

class Check {
public:
    Check(const Recipe& recipe, const Value& result, const char* originals = nullptr)
        : originals_(originals), recipe_(recipe), config_(recipe.record), result_(result),
          harvest_(*result.find("harvest")), question_(harvest_.find("goal")->str("text")),
          rows_(items(harvest_, "ledger")) {
        for (const auto& row : rows_) log_.push_back(&row);
    }

    void run() {
        for (size_t i = 0; i < rows_.size(); ++i) {
            holds(rows_[i].integer("sequence") == static_cast<long long>(i), "a step is missing");
            check_row(rows_[i]);
        }
        calls();
        pages();
        try { ai::check_sources(config_, log_, sources_, part(harvest_, "graph")); } catch (const JournalError&) { throw; } catch (const std::exception& e) { holds(false, e.what()); }
        counts();
        references();
        scores();
        judgments();
        copies();
        graph();
        retrieval();
        searches();
        answer();
    }

private:
    const Value& row_at(long long place) const {
        holds(place >= 0 && place < static_cast<long long>(rows_.size()), "a step names one that is not there");
        return rows_[static_cast<size_t>(place)];
    }
    const ai::KeptPage* page_named(const std::string& url, const std::string& sha256) const {
        for (const auto& page : sources_) if (page->url == url && page->sha256 == sha256) return page.get();
        return nullptr;
    }

    bool told(const char* key, const Value& value) const {
        return std::any_of(rows_.begin(), rows_.end(), [&](const Value& row) { const auto* one = part(row, key); return one && *one == value; });
    }

    // Every reply of a model, and the plans that rounds follow.
    void calls() {
        const auto& m = recipe_.models;
        for (const auto& row : rows_) {
            const auto* call = part(row, "model_call");
            if (!call) continue;
            const auto& service = *call->find("service");
            const auto event = row.str("event");
            const auto* of = event == "plan" ? &m.planner : event == "assessment" || event == "answer" ? &m.analyst : event == "review" ? &m.reviewer : event == "verdict" || event == "grade" ? &m.judge : nullptr;
            holds(of ? service == of->record : service == m.planner.record || service == m.analyst.record || service == m.reviewer.record || service == m.judge.record, "a model was asked that the recipe does not name");
            if (const auto* usage = part(*call, "usage")) holds(usage->integer("total_tokens") == usage->integer("prompt_tokens") + usage->integer("completion_tokens"), "a call's tokens");
            if (const auto* shape = part(*call, "completion"))
                for (const char* key : {"finish_reason", "final_content", "refusal_present", "reasoning_present"}) holds(given(*shape, key) == (shape->integer("choices") == 1), "the shape of a reply");
            const auto* window = part(row, "semantic_window");
            holds(!window || *window->find("proposal")->find("model_call") == *call, "names were taken from another reply");
        }
        const auto in_log = [&](const Value* of) { holds(!of || !given(*of, "model_call") || told("model_call", *of->find("model_call")), "a reply that is not in the log"); };
        in_log(part(result_, "answer"));
        in_log(part(result_, "review"));
        // A plan that did not fit the limits stands in the log as it came; a row of its own says what was made of it.
        std::map<std::string, std::set<std::string>> fitted;
        const std::string mark = "plan_fitted: raw=";
        for (const auto& row : rows_)
            if (const auto reason = row.str("reason"); row.str("event") == "policy" && reason.starts_with(mark)) {
                const auto words = split(reason.substr(mark.size()), ' ');
                if (words.size() > 1 && words[1].starts_with("fitted=")) fitted[words[1].substr(7)].insert(words[0]);
            }
        for (const auto& round : items(result_, "rounds")) {
            in_log(part(round, "assessment"));
            holds(std::any_of(rows_.begin(), rows_.end(), [&](const Value& row) {
                      if (row.str("event") != "plan" || !given(row, "model_call")) return false;
                      const auto plan = record::read("ResearchPlan", fields({{"questions", *result_.find("questions")}, {"queries", *round.find("queries")}, {"model_call", *row.find("model_call")}}));
                      const auto digest = ai::content_digest_of(plan), said = row.str("reason").substr(std::min<size_t>(row.str("reason").size(), 15));
                      if (said != digest && !fitted[digest].count(said)) return false;
                      const auto* view = part(row, "planning_graph");
                      if (!view) return recipe_.graph.planning.is_null();
                      const auto refs = graph::references(*view);
                      for (const auto& query : items(round, "queries"))
                          if (const auto* own = query.find("graph_refs"))
                              for (const auto& ref : own->as_array()) if (std::find(refs.begin(), refs.end(), ref.as_string()) == refs.end()) return false;
                      return true;
                  }), "a round's searches are not those of a plan");
        }
    }

    void pages() {
        std::set<std::string> known;
        const auto* extraction = recipe_.section("extraction");
        const auto extraction_sha256 = extraction ? record::digest(*extraction) : "";
        for (const auto& document : items(harvest_, "documents")) {
            corpus::read_original(document);  // its bytes and text are those of its digests
            holds(document.find("verdict")->str("decision") == "accept", "a page that was not accepted");
            holds(known.insert(document.str("sha256")).second, "a page twice");
            documents_.push_back(std::make_shared<const ai::KeptPage>(ai::page_of(document)));
        }
        sources_ = evidence_of(documents_);
        const auto& goal = *harvest_.find("goal");
        holds(harvest_.has("delegation") == goal.has("delegation_sha256"), "missing delegation");
        if (auto evidence = harvest_.find("delegation")) {
            const auto* p = evidence->find("request");
            holds(p && p->has("languages") && evidence->str("sha256") == goal.str("delegation_sha256"), "delegation commitment");
            auto question = fields({{"intent", goal.str("text")}, {"seeds", *goal.find("seeds")}, {"languages", *p->find("languages")}});
            try { delegated_ = delegation::verify(*evidence, p->str("run_id"), question, originals_); }
            catch (const std::exception&) { holds(false, "delegated source, scope or receipt"); }
        }
        if (const auto* kept = harvest_.find("retained_sources"))
            for (const auto& one : kept->as_array()) kept_.push_back(std::make_shared<const ai::KeptPage>(ai::page_of(*one.find("document"))));
        std::map<std::string, Array> tries;  // by address, bytes and rendering
        const auto key = [](const Value& one) { return one.str("source_url") + "\n" + one.str("source_sha256") + "\n" + one.str("rendered_sha256"); };
        for (const auto& row : rows_) if (const auto* one = part(row, "extraction_attempt")) tries[key(*one)].push_back(*one);
        const auto read = [&](const Value& evidence) {
            holds(evidence.str("config_digest") == extraction_sha256, "a page was read under another [extraction]");
            const auto* attempts = evidence.find("attempts");
            if (attempts && attempts->size()) holds(*attempts == Value(tries[key(evidence)]), "a page's readings are not those of the log");
        };
        for (const auto& row : rows_) if (const auto* one = part(row, "extraction")) read(*one);
        std::optional<ai::RunnerPages::Settings> readers;
        for (const auto& page : sources_) if (page->parsed_as == "extraction" && page->parse.is_object()) {
            read(page->parse);
            const auto* extracted = page->about.find("extracted");
            const auto parser = page->parse.str("parser_revision");
            if ((extracted && extracted->has("native_rows")) || parser == "ghimera-native/thread" ||
                parser == "ghimera-native/json" || parser == "ghimera-native/records") {
                if (!readers) readers = ai::page_settings(recipe_.raw);
                const auto at = readers->readers.find(url_host(page->url));
                holds(at != readers->readers.end(), "rows have no site mapping");
                const auto& site = at->second;
                const auto* seed = ai::seed_at(site, page->url);
                const auto type = seed && seed->records && seed->records->format == "csv" ? "text/csv" :
                    site.conversation && !(site.thread && site.thread->json) ? "text/html" : "application/json";
                ai::KeptPage replay;
                replay.url = page->url;
                replay.raw = page->raw;
                replay.sha256 = page->sha256;
                replay.response.set("content_type", type);
                holds(ai::read_rows(site, *readers, type, replay) && page->text == replay.text &&
                      parser == replay.parse.str("parser_revision") && extracted, "rows disagree with their source");
                const auto& expected = *replay.about.find("extracted");
                for (const char* field : {"native_rows", "media_positions"})
                    holds(expected.has(field) == extracted->has(field) &&
                          (!expected.has(field) || *expected.find(field) == *extracted->find(field)),
                          "row relationships disagree with their source");
            }
            for (const char* field : {"native_rows", "media_positions"})
                if (const auto* rows = extracted ? extracted->find(field) : nullptr)
                    for (const auto& row : rows->as_array())
                        holds(row.str("source_sha256") == page->sha256, "a row names different source bytes");
            if (const auto* comments = extracted ? extracted->find("comments") : nullptr)
                for (const auto& row : comments->as_array())
                    holds(row.str("source_sha256") == page->sha256, "a comment names different source bytes");
        }
        for (const auto& page : sources_) {
            holds(!page->parse.is_object() || told(page->parsed_as.c_str(), page->parse), "a page was read in a way that the log does not tell of");
            holds(!page->reading.call.is_object() || told("model_call", page->reading.call), "a page's judgment is not in the log");
        }
    }

    void counts() {
        ai::RunSpend spend;
        spend.restore(log_, config_);
        const auto& receipt = *harvest_.find("receipt");
        holds(receipt.integer("fetches") == spend.fetches, "fetches");
        holds(receipt.integer("bytes_read") == spend.bytes_read, "bytes read");
        holds(receipt.integer("judge_calls") == spend.judge_calls, "model calls");
        holds(receipt.integer("accepted_documents") == static_cast<long long>(documents_.size()), "accepted pages");
        holds(*receipt.find("judge") == recipe_.models.judge.identity(), "the judge");
        const auto encoded = ai::check_encoding_rows(config_, log_);
        holds(receipt.integer("encoding_calls") == encoded.calls && receipt.integer("encoding_chars") == encoded.chars, "encoder calls");
        holds(result_.integer("search_calls") == spend.search_calls, "searches");
        Value header;  // which only a person's decision names
        for (const auto& row : rows_)
            if (const auto* decided = part(row, "model_decision"))
                header = record::read("JournalHeader", fields({{"schema", "chimera.run-journal-header/1"}, {"run_id", decided->find("observed")->str("run_id")}, {"goal", *harvest_.find("goal")}, {"config", config_}, {"judge", *receipt.find("judge")}}));
        check_model_rows(config_, log_, header);
        check_query_rows(config_, log_);
        std::set<std::string> operations;
        for (const auto& row : rows_)
            if (const auto* one = part(row, "source_acquisition")) holds(recipe_.recovery("source_acquisition") && one->str("source_url") == row.str("url") && operations.insert(one->str("operation_id")).second, "a page's arrival is noted twice, or without being asked for");
        for (const auto& row : rows_) {
            const auto* asked = part(row, "query_reservation");
            if (!asked || asked->find("cursor")->str("stage") != "cited_by") continue;
            const auto place = asked->find("cursor")->integer("parent_sequence", -1);
            const auto* parent = place < row.integer("sequence") ? part(row_at(place), "reference_query") : nullptr;
            holds(parent && parent->str("provider") == asked->str("provider") && parent->str("provider_revision") == asked->str("provider_revision"), "a search for citing pages without its page");
        }
    }

    // Which cited pages were followed, and how far.
    void references() {
        const auto& rules = recipe_.collect.references;
        const auto* discovery = recipe_.section("discovery");
        std::map<std::string, long long> queued;
        std::map<std::string, long long> of_parent;
        std::set<std::string> parents;
        std::map<long long, const Value*> asked;
        const auto hops = [&](const std::string& url, const Value& origin) {
            holds(origin.is_null() || queued.count(origin.as_string()), "a citation's way here is unknown");
            const auto from = queued.find(origin.is_null() ? url : origin.as_string());
            const auto count = from == queued.end() ? 0 : from->second;
            holds(!queued.count(url) || queued.at(url) == count, "a citation's way here is shortened");
            return count;
        };
        const auto bound = [&](const Value& source) {
            const auto* page = page_named(source.str("url"), source.str("sha256"));
            holds(rules && page && source.str("text_sha256") == sha256_hex(page->text), "a citation is of a page that was not kept");
            return page;
        };
        for (const auto& row : rows_) {
            if (const auto* query = part(row, "reference_query")) {
                const auto& source = *query->find("source");
                const auto* page = bound(source);
                const bool again = std::any_of(asked.begin(), asked.end(), [&](const auto& one) {
                    return *one.second->find("source") == source && (!discovery || (one.second->str("provider") == query->str("provider") && one.second->str("provider_revision") == query->str("provider_revision")));
                });
                const auto up = hops(page->url, whole(*query, "origin_url"));
                holds(rules->discover_cited_by && query->integer("parent_hops") == up && up < rules->max_hops && query->str("query") == ai::cited_by_query(*rules, *page) && !again, "a search for citing pages");
                asked[row.integer("sequence")] = query;
                parents.insert(page->url + "\n" + page->sha256);
            }
            const auto* decision = part(row, "reference");
            if (!decision) continue;
            const auto* page = bound(*decision->find("source"));
            const auto& reference = *decision->find("reference");
            bool enabled = rules->follow_documents;
            if (reference.has("query_sequence")) {
                enabled = rules->discover_cited_by;
                const auto found = asked.find(reference.integer("query_sequence"));
                holds(found != asked.end() && *found->second->find("source") == *decision->find("source") && found->second->str("query") == reference.str("query") &&
                          found->second->str("provider") == reference.str("provider") && found->second->str("provider_revision") == reference.str("provider_revision"), "a citing page without its search");
                holds(std::any_of(rows_.begin() + found->first + 1, rows_.begin() + row.integer("sequence"), [&](const Value& one) {
                          return one.str("event") == "fetch" && !given(one, "refusal") && one.str("query") == reference.str("query") &&
                                 one.str("route") == "search:" + reference.str("provider") + "@" + reference.str("provider_revision") && one.str("reason") == "grounded_search:" + reference.str("response_sha256");
                      }), "a citing page that no search gave");
            } else {
                const auto* extracted = page->about.find("extracted");
                const auto* written = extracted ? extracted->find("references") : nullptr;
                holds(written && std::find(written->as_array().begin(), written->as_array().end(), reference) != written->as_array().end(), "a citation that its page does not write");
            }
            const auto up = hops(page->url, whole(*decision, "origin_url"));
            const auto outcome = decision->str("outcome");
            const auto score = decision->find("score")->as_number(), least = config_.find("min_link_score")->as_number();
            holds(decision->integer("parent_hops") == up && !(outcome == "disabled" && enabled) && !(outcome == "hop_limit" && up < rules->max_hops) && !(outcome == "below_score" && score >= least), "why a citation was not followed");
            if (outcome != "queued") continue;
            const auto target = reference.str("target_url");
            const auto listed = [](const Value& hosts, const std::string& host) { return std::find(hosts.as_array().begin(), hosts.as_array().end(), Value(host)) != hosts.as_array().end(); };
            const auto host = url_host(target);
            const auto& research = recipe_.research();
            holds(enabled && up < rules->max_hops && score >= least && !queued.count(target) && std::find(rules->denied_hosts.begin(), rules->denied_hosts.end(), host) == rules->denied_hosts.end() &&
                      !listed(*research.find("denied_hosts"), host) && (research.str("source_policy") != "configured_only" || listed(*research.find("allowed_hosts"), host)), "a citation was followed that the rules leave out");
            queued[target] = up + 1;
            parents.insert(page->url + "\n" + page->sha256);
            ++of_parent[page->url + "\n" + page->sha256];
        }
        if (!rules) return;
        holds(static_cast<long long>(queued.size()) <= rules->max_queued_per_run && static_cast<long long>(parents.size()) <= rules->max_parents, "more citations were followed than [references] allows");
        for (const auto& [_, count] : of_parent) holds(count <= rules->max_candidates_per_parent, "more citations of one page were followed than [references] allows");
    }

    void scores() {
        const auto& rules = recipe_.scoring;
        const auto goal = sha256_hex(question_);
        const Value* prepared = nullptr;
        std::map<std::string, const ai::KeptPage*> texts;
        for (const auto& page : sources_) texts.emplace(sha256_hex(page->text), page.get());
        for (const auto& row : rows_) {
            if (const auto* intent = part(row, "intent_reference")) {
                const auto place = intent->integer("encoding_sequence");
                holds(rules.by_intent && !prepared && place < row.integer("sequence") && given(row_at(place), "encoding_call") && !given(row_at(place), "url") && intent->str("goal_sha256") == goal, "the question's own vector");
                const auto& call = *row_at(place).find("encoding_call");
                holds(call.str("outcome") == "success" && *call.find("service") == rules.intent_encoder().record && *call.find("input_sha256") == Value(Array{sha256_hex(rules.intent_encoder().text_prefix + question_)}),
                      "the question's own vector came from another encoder or text");
                prepared = intent;
            }
            const auto* seen = part(row, "similarity");
            if (!seen) continue;
            holds(seen->str("goal_sha256") == goal, "a page was scored for another question");
            const auto pinned = rules.by_intent && prepared ? ai::References(*prepared->find("references")).sha256() : config_.find("scoring")->str("references_sha256");
            holds(seen->str("references_sha256") == pinned, "a page was scored against other vectors");
            const auto& windows = items(*seen, "windows");
            holds(seen->integer("selected_chars") + seen->integer("omitted_chars") == seen->integer("total_chars"), "how much of a page was scored");
            double nearest = windows.empty() ? seen->find("document_cosine")->as_number() : -1;
            for (const auto& window : windows) nearest = std::max(nearest, window.find("cosine")->as_number());
            holds(seen->find("document_cosine")->as_number() == nearest, "a page's score is not that of its nearest passage");
            if (prepared)
                for (const auto& window : items(*seen, "windows"))
                    holds(window.str("reference_source_id") == "intent:" + goal && window.str("reference_text_sha256") == goal, "a passage was scored against another text");
            for (const auto& link : items(*seen, "links"))
                holds(link.find("score")->as_number() == rules.keyword_weight * link.find("keyword_score")->as_number() + (1.0 - rules.keyword_weight) * std::max(0.0, link.find("cosine")->as_number()), "a link's score is not made of its parts");
            const auto page = texts.find(seen->str("text_sha256"));
            if (page == texts.end()) continue;
            const Chars letters(page->second->text);
            holds(seen->integer("total_chars") == static_cast<long long>(letters.size()), "a scored page's length");
            for (const auto& window : items(*seen, "windows"))
                holds(sha256_hex(letters.slice(static_cast<size_t>(window.integer("start")), static_cast<size_t>(window.integer("end")))) == window.str("text_sha256"), "a scored passage is not of its page");
        }
    }

    // [document_judgment]: what the judge was shown is what the rules choose, and the grade is the judge's own word.
    void judgments() {
        const auto* policy = recipe_.section("document_judgment");
        const auto& rules = recipe_.collect.judgment;
        std::set<long long> used;
        for (const auto& row : rows_) {
            if (const auto* reserved = part(row, "judgment_context")) {
                holds(policy && reserved->str("policy_sha256") == ai::content_digest_of(*policy), "a page was judged under other rules");
                const auto& context = *reserved->find("context");
                const auto& read = row_at(row_at(context.integer("scoring_sequence")).find("scoring_source")->integer("reading_sequence"));
                ai::KeptPage page;
                page.url = context.str("source_url");
                page.sha256 = context.str("source_sha256");
                page.text = read.find("scoring_reading")->str("native_text");
                const auto& parsed = row_at(read.find("scoring_reading")->integer("parser_sequence"));
                for (const char* kind : {"document_parse", "extraction", "source_feed"}) if (const auto* one = part(parsed, kind)) page.parse = *one;
                const ai::StepRows before(log_.begin(), log_.begin() + row.integer("sequence"));
                holds(ai::scored_passages(page, question_, before, *rules, recipe_.models.judge.context.window_chars, reserved->find("second_look")->as_bool()) == context, "the judge was shown other passages than the rules choose");
            }
            const auto* judged = part(row, "document_judgment");
            if (!judged) {
                holds(!policy || row.str("event") != "verdict" || given(row, "refusal") || starts_with(row.str("reason"), "visual_ocr:"), "a judgment without its record");
                continue;
            }
            const auto shown = judged->integer("context_sequence"), sent = judged->integer("intent_sequence"), answered = judged->integer("ack_sequence");
            holds(policy && shown < sent && sent < answered && answered < row.integer("sequence") && used.insert(shown).second, "a judgment out of its order");
            const auto *reserved = part(row_at(shown), "judgment_context"), *intent = part(row_at(sent), "model_intent"), *ack = part(row_at(answered), "model_ack");
            holds(reserved && intent && ack && *reserved->find("context") == *judged->find("context") && reserved->str("policy_sha256") == judged->str("policy_sha256") &&
                      *reserved->find("second_look") == *judged->find("second_look") && intent->str("phase") == "verdict" && intent->str("input_sha256") == reserved->str("input_sha256") &&
                      intent->integer("input_bytes") == reserved->integer("input_bytes") && ack->integer("intent_sequence") == sent && ack->str("outcome") == "returned" &&
                      ack->str("output_sha256") == judged->str("output_sha256") && row.str("url") == judged->find("context")->str("source_url") && row_at(sent).str("url") == row.str("url"), "a judgment is not the answer to its call");
        }
    }

    void copies() {
        const auto& rules = recipe_.collect.dedup;
        const auto main_of = [&](const std::string& sha256) {
            for (const auto& page : documents_) if (page->sha256 == sha256) return page.get();
            return static_cast<const ai::KeptPage*>(nullptr);
        };
        const auto same = [&](const Value& evidence, const std::string& url) {
            const auto* page = page_named(url, evidence.find("current")->str("source_sha256"));
            const auto* main = main_of(evidence.str("representative_sha256"));
            holds(rules && page && main && ai::copy_evidence(*main, *page, *rules) == evidence, "a page was taken for a copy that is none");
        };
        for (const auto& document : items(harvest_, "documents"))
            if (const auto* others = document.find("occurrences"))
                for (const auto& one : others->as_array()) same(*one.find("dedup"), one.str("url"));
        for (const auto& row : rows_) {
            if (const auto* one = part(row, "dedup")) same(*one, row.str("url"));
            const auto* changed = part(row, "content_drift");
            if (!changed) continue;
            const auto* now = page_named(row.str("url"), changed->str("current_sha256"));
            const auto was = std::find_if(sources_.begin(), sources_.end(), [&](const auto& page) { return page->sha256 == changed->str("previous_sha256"); });
            holds(rules && now && was != sources_.end() && ai::change_evidence(**was, *now, *rules) == *changed, "a page was taken for changed that is not");
        }
    }

    using Seen = std::pair<const ai::KeptPage*, graph::GraphDocument>;
    // The page a node of the graph stands for, read as it reads it.
    std::optional<Seen> document_of(const Value& node) const {
        const auto* origin = part(node, "retained_source");
        const auto fits = [&](const ai::KeptPage& page, graph::GraphDocument document) -> std::optional<Seen> {
            if (origin) document.provenance.set("retained_source", *origin);
            if (page.url == node.str("source_url") && page.sha256 == node.str("content_sha256") && page.text == node.str("text") && document.pdf_reading == whole(node, "pdf_reading")) return Seen{&page, std::move(document)};
            return std::nullopt;
        };
        if (!origin) {
            for (const auto& page : sources_) if (auto found = fits(*page, graph_document(*page))) return found;
            return std::nullopt;
        }
        const auto& held = items(harvest_, "retained_sources");
        for (size_t i = 0; i < held.size(); ++i)
            if (*held[i].find("origin") == *origin) if (auto found = fits(*kept_[i], graph_document(*kept_[i]))) return found;
        return std::nullopt;
    }

    void graph() {
        const auto* table = recipe_.section("graph");
        const bool enabled = table && table->find("enabled")->as_bool();
        const auto* held = part(harvest_, "graph");
        holds(enabled == (held != nullptr), "the graph is there, or not, against its setting");
        const auto& g = recipe_.graph;
        graph::check_planning_rows(g, rows_);
        const bool earlier = !kept_.empty();
        holds((harvest_.str("schema") == "chimera.harvest/2") == earlier, "kept pages");
        if (!held) {
            holds(!earlier, "kept pages without a graph");
            for (const auto& row : rows_)
                for (const char* name : {"semantic_window", "semantic_refusal", "semantic_selection", "retained_source", "retained_failure", "identity_observation"}) holds(!given(row, name), "steps of a graph that is not there");
            return;
        }
        graph::MemoryGraphSink sink;
        graph::ResearchGraph drawn(g.graph, held->str("run_id"), sink);
        holds(held->str("config_digest") == drawn.config_digest(), "the graph was made under another [graph]");
        const graph::ById nodes(items(*held, "nodes")), edges(items(*held, "edges"));
        drawn.start(question_);
        drawn.append(nodes.items(), edges.items());  // each fits its role and relation, and carries the name that follows from it
        holds(drawn.nodes().size() == nodes.items().size() && nodes.items().size() == held->find("nodes")->size() && edges.items().size() == held->find("edges")->size(), "the graph holds one thing twice");
        for (const auto& node : nodes.items()) {
            if (node.str("role") != "document") continue;
            if (const auto seen = document_of(node)) holds(drawn.document_node(seen->second, node.str("revision")) == node, "a page's place in the graph is not made of the page");
            else holds(!given(node, "retained_source") && !page_named(node.str("source_url"), node.str("content_sha256")), "a page's place in the graph shows another text");
        }
        retained(nodes, drawn);
        names(nodes, edges, drawn);
        graph::check_identity_rows(g, rows_);
    }

    void retained(const graph::ById& nodes, const graph::ResearchGraph& drawn) {
        std::map<std::string, long long> admitted;  // by the page's digest
        size_t notes = 0, places = 0;
        for (const auto& row : rows_) {
            if (const auto* origin = part(row, "retained_source")) {
                ++notes;
                admitted[origin->str("document_sha256")] = row.integer("sequence");
            }
            if (const auto* origin = part(row, "retained_failure")) holds(row.str("event") == "refusal" && row.str("reason") == "retained_semantics_refused" && admitted.count(origin->str("document_sha256")), "a kept page was refused that was not taken in");
        }
        for (const auto& node : nodes.items()) places += given(node, "retained_source");
        const auto* held = harvest_.find("retained_sources");
        const size_t kept = held ? held->size() : 0;
        holds(notes == kept && places == kept && admitted.size() == kept, "not every kept page is accounted for once");
        for (size_t i = 0; i < kept; ++i) {
            const auto& origin = *held->as_array()[i].find("origin");
            const auto place = admitted.find(origin.str("document_sha256"));
            holds(place != admitted.end(), "a kept page without its admission");
            auto expected = ai::step("retained_source", "retained_original_admitted", {{"url", kept_[i]->url}, {"retained_source", origin}});
            expected.set("sequence", place->second);
            holds(record::read("LedgerRow", expected) == rows_[static_cast<size_t>(place->second)], "a kept page's admission says more than that");
            auto document = graph_document(*kept_[i]);
            document.provenance.set("retained_source", origin);
            const auto node = drawn.document_node(document, "ghimera-retained-original/1@" + origin.str("document_sha256"));
            const auto* there = nodes.find(node.str("id"));
            holds(there && *there == node, "a kept page's place in the graph");
            for (long long s = 0; s <= place->second; ++s)
                for (const char* name : {"semantic_window", "semantic_refusal"})
                    if (const auto* seen = part(rows_[static_cast<size_t>(s)], name)) holds(seen->str("graph_document_id") != node.str("id"), "a kept page was read before it was taken in");
        }
    }

    // Every name and relation is made again from the model's words and the page.
    void names(const graph::ById& nodes, const graph::ById& edges, const graph::ResearchGraph& drawn) {
        const auto& g = recipe_.graph;
        graph::check_semantic_rows(g, rows_);
        const auto plans = graph::check_selection_rows(g, rows_);
        std::set<std::string> asserted, projected;
        for (const auto& edge : edges.items()) if (given(edge, "claim_status")) asserted.insert(edge.str("id"));
        if (g.semantics.is_null()) return holds(asserted.empty(), "a relation in the graph that no model named");
        const auto &policy = g.semantics;
        const long long most = policy.integer("max_windows_per_document"), width = policy.integer("window_chars");
        const bool selects = given(policy, "window_selection");
        std::map<std::string, long long> windows;
        std::set<std::string> refused;
        for (const auto& row : rows_) {
            if (const auto* selection = part(row, "semantic_selection")) {
                const auto* node = nodes.find(selection->str("graph_document_id"));
                const auto seen = node ? document_of(*node) : std::nullopt;
                holds(seen && graph::select_passages(g, seen->second, node->str("id"), question_, Array(rows_.begin(), rows_.begin() + row.integer("sequence"))) == *selection, "the passages read for names are not those the rules choose");
            }
            const auto *window = part(row, "semantic_window"), *failed = part(row, "semantic_refusal");
            const auto* one = window ? window : failed;
            if (!one) continue;
            const auto id = one->str("graph_document_id");
            const auto* node = nodes.find(id);
            const auto seen = node ? document_of(*node) : std::nullopt;
            const auto place = windows[id]++;
            holds(seen && one->str("document_sha256") == seen->first->sha256 && one->str("source_url") == seen->first->url && row.str("url") == seen->first->url && one->str("text_sha256") == sha256_hex(seen->first->text) && place < most,
                  "names were read from another text");
            const long long letters = static_cast<long long>(py_len(seen->first->text)), start = one->integer("start"), end = one->integer("end");
            if (!selects) holds(start == place * width && end == std::min(start + width, letters) && one->integer("omitted_chars") == (place + 1 == most ? letters - end : 0), "a passage was read out of its turn");
            if (failed) {
                refused.insert(id);
                if (const auto* proposal = part(*failed, "proposal")) graph::check_proposal(g, *proposal, seen->second, static_cast<size_t>(start), static_cast<size_t>(end));
                continue;
            }
            const auto plan = plans.find(id);
            holds(graph::project(g, drawn, id, seen->second, *window->find("proposal"), static_cast<size_t>(start), static_cast<size_t>(end), window->integer("omitted_chars"), whole(*window, "review"),
                                 plan == plans.end() ? Value() : plan->second, whole(*window, "selection")) == *window, "names and relations are not those the model gave");
            for (const auto& [list, held] : {std::pair{"nodes", &nodes}, {"edges", &edges}})
                for (const auto& item : window->find(list)->as_array()) {
                    const auto* there = held->find(item.str("id"));
                    holds(there && *there == item, "a name or relation is not in the graph as it was found");
                    if (held == &edges) projected.insert(item.str("id"));
                }
        }
        holds(asserted == projected, "a relation in the graph that no model named");
        for (const auto& node : nodes.items()) {
            const auto seen = node.str("role") == "document" ? document_of(node) : std::nullopt;
            if (!seen) continue;
            const auto plan = plans.find(node.str("id"));
            const auto letters = static_cast<long long>(py_len(seen->first->text));
            const auto wanted = plan != plans.end() ? static_cast<long long>(plan->second.find("context")->find("windows")->size()) : std::min(most, (letters + width - 1) / width);
            if (windows[node.str("id")] == wanted || refused.count(node.str("id"))) continue;
            holds(std::any_of(rows_.begin(), rows_.end(), [&](const Value& row) { return row.str("url") == seen->first->url && given(row, "refusal") && (row.str("event") == "semantic" || row.str("event") == "refusal"); }) ||
                      std::any_of(nodes.items().begin(), nodes.items().end(), [&](const Value& other) {  // the same page read once more later stands beside it
                          return other.str("role") == "document" && other.str("id") != node.str("id") && other.str("source_url") == node.str("source_url") && other.str("content_sha256") == node.str("content_sha256") &&
                                 other.str("text_sha256") == node.str("text_sha256") && windows[other.str("id")] == wanted;
                      }), "a page was not read for names, and nothing says why");
        }
    }

    void retrieval() {
        const auto* report = part(result_, "retrieval");
        holds((recipe_.reuse.has_value()) == (report != nullptr) && (result_.str("schema") == "chimera.research-result/3") == (report != nullptr), "what the store was asked");
        if (!report) return;
        ai::MemoryLog log({}, rows_);
        std::optional<ModelLog> models;
        std::optional<corpus::RunReranking> ranks;
        if (recipe_.reranking) {
            const auto& reader = recipe_.reuse->reader;
            models.emplace(log, config_);
            ranks.emplace(*recipe_.reranking, std::vector<corpus::ReaderBinding>{{reader.corpus_id, reader.config_sha256, reader.query_encoder.record, reader.retrieval ? reader.retrieval->record : Value()}}, *models, log);
            ranks->use();
        }
        const corpus::Recall recall(*recipe_.reuse, question_, ranks ? &*ranks : nullptr, *report);
        if (recipe_.recovery("query_control")) {  // then the log holds each answer whole
            std::multiset<std::string> answers, told;
            for (const auto& row : rows_)
                if (const auto* ack = part(row, "query_ack"); ack && row.str("event") == "query_ack" && given(*ack, "result_json")) answers.insert(ack->str("result_sha256"));
            for (const auto& one : items(*report, "snapshots")) told.insert(corpus::record_digest(one));
            holds(answers == told, "what the store answered is not what the log says");
        }
        const auto originals = recall.originals();
        const auto* held = harvest_.find("retained_sources");
        for (const auto& one : originals.as_array()) store_.push_back(std::make_shared<const ai::KeptPage>(ai::page_of(*one.find("document"))));
        if (held) for (const auto& one : held->as_array()) holds(std::find(originals.as_array().begin(), originals.as_array().end(), one) != originals.as_array().end(), "a kept page that the store did not give");
        if (given(harvest_, "graph") && result_.str("status") == "answered") holds(held ? *held == originals : originals.size() == 0, "a kept page is left out of the graph");
    }

    void searches() {
        const auto* discovery = recipe_.section("discovery");
        const auto& research = recipe_.research();
        const auto [engine, revision] = recipe_.search_identity();
        holds(result_.str("search_provider") == engine && result_.str("search_revision") == revision, "the search engine");
        std::map<long long, const Value*> gave;
        size_t attempts = 0;
        for (const auto& row : rows_)
            if (row.str("event") == "fetch" && row.str("route").starts_with("search:")) {
                ++attempts;
                if (!given(row, "refusal")) gave[row.integer("sequence")] = &row;
            }
        const auto& seen = items(result_, "search_observations");
        holds(static_cast<long long>(attempts) <= result_.integer("search_calls"), "more searches than were counted");
        std::set<std::string> ids;
        for (const auto& one : items(result_, "questions")) ids.insert(one.str("id"));
        std::set<long long> told;
        for (const auto& one : seen) {
            const auto found = gave.find(one.integer("sequence"));
            const auto &query = *one.find("query"), &response = *one.find("response");
            holds(found != gave.end() && told.insert(found->first).second, "a search's answer without the search");
            const auto& row = *found->second;
            const auto raw = record::unpack(response.str("raw"));
            bool asked = true;
            for (const auto& id : items(query, "question_ids")) asked &= ids.count(id.as_string()) > 0;
            holds(asked && row.str("route") == "search:" + one.str("provider") + "@" + one.str("provider_revision") && row.str("query") == query.str("text") && !py_strip(query.str("text")).empty() &&
                      static_cast<long long>(py_len(query.str("text"))) <= research.integer("max_query_chars") && static_cast<long long>(response.find("hits")->size()) <= research.integer("results_per_query") &&
                      row.integer("bytes_read") == static_cast<long long>(raw.size()) && row.str("reason") == "grounded_search:" + sha256_hex(raw) && row.str("search_response_sha256") == ai::content_digest_of(response) &&
                      whole(row, "transport") == whole(response, "transport"), "a search's answer is not the one that came");
            if (!discovery) continue;
            const auto& providers = search_plan(fields({{"discovery", *recipe_.raw.find("discovery")}}), "", nullptr).providers;
            holds(std::any_of(providers.begin(), providers.end(), [&](const auto& p) { const auto [name, version] = named(p); return name == one.str("provider") && version == one.str("provider_revision") &&
                      static_cast<long long>(raw.size()) <= p.max_response_bytes && static_cast<long long>(response.find("hits")->size()) <= p.max_results; }), "a search engine that the recipe does not name, or an answer over its limits");
        }
        holds(told.size() == gave.size(), "a search's answer is left out");
        for (const auto& row : rows_) {
            const auto* decision = part(row, "reference");
            if (!decision || !decision->find("reference")->has("query_sequence")) continue;
            const auto& r = *decision->find("reference");
            holds(std::any_of(seen.begin(), seen.end(), [&](const Value& one) {
                      const auto& hits = one.find("response")->find("hits")->as_array();
                      return r.integer("query_sequence") < one.integer("sequence") && one.integer("sequence") < row.integer("sequence") && one.str("provider") == r.str("provider") && one.find("query")->str("text") == r.str("query") &&
                             sha256_hex(record::unpack(one.find("response")->str("raw"))) == r.str("response_sha256") &&
                             std::any_of(hits.begin(), hits.end(), [&](const Value& hit) { return hit.str("url") == r.str("target_url") && hit.str("title") == r.str("anchor") && hit.str("snippet") == r.str("snippet"); });
                  }), "a citing page that no search gave");
        }
    }

    bool cited(const Value& citation) const {
        for (const auto* pages : {&sources_, &kept_, &store_, &delegated_})
            for (const auto& page : *pages) if (ai::citation_matches(citation, *page)) return true;
        return false;
    }

    void answer() {
        const auto& research = recipe_.research();
        std::set<std::string> ids;
        for (const auto& one : items(result_, "questions")) holds(ids.insert(one.str("id")).second, "a question twice");
        for (const auto& id : items(result_, "unresolved")) holds(ids.count(id.as_string()) > 0, "an open question that was not asked");
        for (const auto& [role, model] : {std::pair{"planner", &recipe_.models.planner}, {"analyst", &recipe_.models.analyst}, {"reviewer", &recipe_.models.reviewer}}) holds(*result_.find(role) == model->identity(), role);
        for (const auto& round : items(result_, "rounds")) {
            const auto* assessment = part(round, "assessment");
            if (!assessment) continue;
            std::set<std::string> covered;
            for (const auto& item : items(*assessment, "coverage")) {
                holds(covered.insert(item.str("question_id")).second, "a question assessed twice");
                for (const auto& citation : items(item, "citations")) holds(cited(citation), "an assessment quotes what no kept page says");
            }
            holds(covered == ids, "an assessment that leaves a question out");
        }
        const auto *draft = part(result_, "answer"), *review = part(result_, "review");
        if (result_.str("status") != "answered") return holds(!draft, "an answer to a question that was not answered");
        holds(result_.str("stop_reason") == "answered" && draft && review && !items(result_, "unresolved").size() && review->find("intent_covered")->as_bool() && review->str("answer_digest") == ai::content_digest_of(*draft) &&
                  harvest_.find("receipt")->str("stop_reason") == "goal_satisfied" && draft->find("confidence")->as_number() >= research.find("min_answer_confidence")->as_number(), "the answer was not accepted by its review");
        const auto &claims = items(*draft, "claims"), &verdicts = items(*review, "claims");
        std::set<long long> checked;
        for (const auto& one : verdicts) holds(one.str("verdict") == "supported" && one.integer("index") < static_cast<long long>(claims.size()) && checked.insert(one.integer("index")).second, "a claim that the review does not support");
        holds(checked.size() == claims.size(), "a claim that was not reviewed");
        std::set<std::string> about;
        for (const auto& claim : claims) {
            for (const auto& id : items(claim, "question_ids")) about.insert(id.as_string());
            holds(claim.find("citations")->size() > 0, "a claim without a quote");
            for (const auto& citation : items(claim, "citations")) holds(cited(citation), "a claim quotes what no kept page says");
        }
        holds(about == ids, "a question that the answer leaves out");
    }

    const char* originals_;
    const Recipe& recipe_;
    const Value &config_, &result_, &harvest_;
    const std::string question_;
    const Array& rows_;
    ai::StepRows log_;
    Pages delegated_;
    Pages documents_, sources_, kept_, store_;  // the accepted ones, with their copies, those in the graph from earlier runs, all that the store gave
};

}  // namespace

void check_result(const Value& raw) {
    const auto result = record::read("ResearchResult", raw);
    if (result.str("schema") == "chimera.research-result/1") throw JournalError("a result of the first version keeps no search answers and cannot be checked");
    const auto recipe = Recipe::of_record(*result.find("harvest")->find("receipt")->find("effective_config"));
    holds(recipe.record == *result.find("harvest")->find("receipt")->find("effective_config"), "the recipe");
    Check(recipe, result).run();
}

static void check_seal(const Recipe& recipe, const std::string& run_id, const Value& request, const Value& result) {
    const auto& harvest = *result.find("harvest");
    const auto& goal = *harvest.find("goal");
    holds(*harvest.find("receipt")->find("effective_config") == recipe.record, "another recipe");
    holds(goal.str("text") == request.str("intent") && *goal.find("seeds") == *request.find("seeds"), "another question");
    if (auto evidence = harvest.find("delegation"))
        holds(evidence->find("request") && evidence->find("request")->str("run_id") == run_id && (!request.has("delegation") || *request.find("delegation") == *evidence), "another bounded return");
    else holds(!request.has("delegation"), "bounded return missing");
    if (!recipe.journal) throw JournalError("the recipe keeps no log of the run");
    const auto report = read_journal(*recipe.journal, run_id);
    holds(report.complete() && !report.incomplete_tail, "its log is not sealed");
    holds(*report.header.find("config") == recipe.record && *report.header.find("goal") == goal, "its log is of another question or recipe");
    const auto rows = report.rows();
    const auto& ledger = harvest.find("ledger")->as_array();
    holds(rows.size() == ledger.size() && std::equal(rows.begin(), rows.end(), ledger.begin(), [](const Value* a, const Value& b) { return *a == b; }), "other steps");
    holds(unknown_calls(rows).empty() && check_query_rows(recipe.record, rows).empty(), "a call of it has no known outcome");
    Array documents, retained;
    const auto entry = [](const Value& page) {
        const auto& raw = page.str("raw");
        return fields({{"url", page.str("url")}, {"sha256", page.str("sha256")}, {"native_text_sha256", sha256_hex(page.find("extracted")->str("text"))}, {"raw_bytes", record::unpack(raw).size()}});
    };
    for (const auto& page : harvest.find("documents")->as_array()) documents.push_back(entry(page));
    if (const auto* sources = harvest.find("retained_sources"))
        for (const auto& one : sources->as_array()) {
            auto more = entry(*one.find("document"));
            more.set("origin", *one.find("origin"));
            retained.push_back(std::move(more));
        }
    const auto& summary = report.summary;
    const auto* kept = summary.find("retained_documents");
    holds(*summary.find("receipt") == *harvest.find("receipt"), "another receipt");
    holds(*summary.find("documents") == Value(documents) && (kept ? *kept == Value(retained) : retained.empty()), "other pages");
}

void check_retained(const std::string& run_id, const Value& request, const Value& result,
                    const std::string& journals, const std::string& originals) {
    const auto& harvest = *result.find("harvest");
    auto recipe = Recipe::of_record(*harvest.find("receipt")->find("effective_config"));
    holds(recipe.journal.has_value() && result.str("schema") != "chimera.research-result/1", "missing verifiable journal");
    recipe.journal->directory = journals;
    Check(recipe, result, originals.c_str()).run();
    check_seal(recipe, run_id, request, result);
}

void check_against_records(const Recipe& recipe, const std::string& run_id, const Value& request, const Value& result) {
    check_result(result);
    check_seal(recipe, run_id, request, result);
    const auto& harvest = *result.find("harvest");
    const auto& goal = *harvest.find("goal");
    const auto& ledger = harvest.find("ledger")->as_array();
    if (recipe.section("source_work")) holds(SourceWork::open(*recipe.journal, run_id)->report().unresolved.empty(), "a page's work was not finished");
    if (const auto* graph = recipe.section("graph"); graph && graph->find("enabled")->as_bool()) {
        const auto* held = harvest.find("graph");
        holds(held && !held->is_null(), "its graph is gone");
        ai::MemoryLog log({}, ledger);
        graph::RunLog proof(log);
        graph::DirectoryGraphSink sink(recipe.graph.graph, run_id);
        graph::ResearchGraph(recipe.graph.graph, run_id, sink, recipe.section("identity_automation") ? graph::identity_proof(recipe.graph, proof) : graph::ResearchGraph::Proof{}).start(goal.str("text"), held);
    }
}

}  // namespace ghn::research
