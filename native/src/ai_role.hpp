// The jobs of the four AI roles over any AiModel: what each is asked, held to the rules of its reply,
// with every citation turned into the page's own words and the call's record bound to what was shown.
#pragma once
#include <set>
#include <string>
#include <vector>

#include "ai.hpp"
#include "ai_prompt.hpp"

namespace ghn::ai {

struct Grade {
    bool satisfied = false;
    double confidence = 0;
    std::string reason;
    json::Value call;
    json::Value json() const;
};

// The record of a call with what only the caller knew: the instructions used and the passages shown.
void bind_call(json::Value& call, const PromptInput& prompt, bool template_ids);

class AiRole {
public:
    AiRole(ModelService service, AiModel& model) : service_(std::move(service)), model_(model) {}

    struct Subject {
        std::string intent;
        json::Value questions = json::Value::array();  // [{"id", "text"}]
        std::vector<const KeptPage*> pages;
        json::Value retained_sources = json::Value::array();
    };
    struct Planning {
        json::Value assessment;  // of the round before, or null
        long long max_questions = 0, max_queries = 0, max_query_chars = 0;
        std::vector<std::string> languages;
        json::Value readings = json::Value::array();  // notes on pages already kept
        json::Value graph;                            // ghimera.planning-graph/N, or null
        std::set<std::string> graph_ids;              // the ids in it a query may name
        bool reuses_kept_pages = false;
    };
    // Each returns the settled record of the reply (reply_rules.hpp), or throws AiCallError.
    json::Value plan(const Subject& subject, const Planning& planning);
    json::Value assess(const Subject& subject);
    json::Value answer(const Subject& subject, const json::Value& assessment);
    json::Value review(const Subject& subject, const json::Value& answer);

    PageReading judge(const std::string& intent, const KeptPage& page, bool second_look, const json::Value& questions);
    // `passages` is a ghimera.scored-native-context/1; `judgment` the document_judgment schema it was chosen under.
    PageReading judge_passages(const std::string& intent, const json::Value& passages, const std::string& judgment, bool second_look,
                               const json::Value& questions);
    Grade grade(const std::string& intent, const std::vector<const KeptPage*>& pages);

    // Any other job, such as the graph's: `type` names the reply (reply_schema), `schema` narrows it for this call.
    json::Value invoke(const PromptInput& prompt, const std::string& type, const json::Value* schema = nullptr);
    EvidenceContext context(const std::string& intent, const std::vector<const KeptPage*>& pages, const std::vector<json::Value>& required = {}) const {
        return select_context(service_.context, intent, pages, required);
    }
    const ModelService& service() const { return service_; }

private:
    ModelService service_;
    AiModel& model_;
};

}  // namespace ghn::ai
