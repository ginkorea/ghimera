// One run's searches in the run's log (run_journal.hpp): what each engine was asked, what it cost, and
// with [research_recovery] query_control = "serial_acknowledged" also the question before it is sent and
// the whole answer after. A run that is picked up again then reads the answers it has, and sends a
// question whose answer never came once more under its first number instead of counting it twice.
#pragma once
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <vector>

#include "recall.hpp"
#include "run_journal.hpp"
#include "search.hpp"

namespace ghn {

// An engine's name and revision, as the log writes them.
std::pair<std::string, std::string> named(const SearchProvider& provider);

class SearchHistory : public SearchLog {
public:
    SearchHistory(ai::StepLog& log, const json::Value& config, std::vector<json::Value> earlier = {});
    explicit SearchHistory(RunJournal& journal) : SearchHistory(journal, journal.config()) {}

    // Which question of the run comes next: its round from 1, its place in the round, and the research
    // questions it serves. A citing search names the row of the page it is about.
    void at(int round, int index, std::vector<std::string> questions = {"search"}, long long citing_row = -1);

    // One question of a research run (a SearchQuery record), for questions that are asked side by side. `cite`
    // writes the row that says which page the question is about, before each engine is asked, and gives its place.
    class Turn : public SearchLog {
    public:
        bool one_at_a_time() const override { return of_.keeps_; }
        std::optional<std::vector<SearchHit>> before(const SearchProvider& provider, int place, const SearchAsk& ask) override;
        void after(const SearchProvider& provider, const SearchAsk& ask, const SearchAnswer& answer) override;
        json::Value reserved() const override { return of_.reserved(); }
        struct Answer {
            json::Value observation;    // a SearchObservation
            long long citing_row = -1;
        };
        const std::vector<Answer>& answers() const { return answers_; }

    private:
        friend class SearchHistory;
        SearchHistory& of_;
        json::Value cursor_, query_;
        std::function<long long(const SearchProvider&)> cite_;
        std::map<std::string, long long> cited_;
        std::vector<Answer> answers_;
        std::mutex mu_;
        Turn(SearchHistory& of, json::Value cursor, json::Value query, std::function<long long(const SearchProvider&)> cite)
            : of_(of), cursor_(std::move(cursor)), query_(std::move(query)), cite_(std::move(cite)) {}
    };
    std::unique_ptr<Turn> turn(int round, int index, const json::Value& query, std::function<long long(const SearchProvider&)> cite = {});
    // The same for a question to the store that research.retained_evidence names, which costs no search and no
    // fetch. No stage of the run but its first and the one after a plan asks it. Null without query_control.
    std::unique_ptr<corpus::QuestionLog> store_turn(bool planned, int round, int index);

    // Told of each reservation before it is written down, to save where the run stands.
    std::function<void(const json::Value& reservation)> reserving;
    ai::RunSpend* spend = nullptr;  // counts each search that is sent

    bool one_at_a_time() const override { return keeps_; }
    std::optional<std::vector<SearchHit>> before(const SearchProvider& provider, int place, const SearchAsk& ask) override;
    void after(const SearchProvider& provider, const SearchAsk& ask, const SearchAnswer& answer) override;
    json::Value reserved() const override;

    // Every kept answer of the run, as SearchObservation records in the order of the log.
    std::vector<json::Value> observations() const;
    // Calls by provider, over all processes of the run.
    std::map<std::string, long long> calls() const;

private:
    class StoreTurn;
    // Closes the reservation that waits, if another question comes before its answer, and writes the new one.
    void reserve(json::Value reservation);
    std::optional<std::vector<SearchHit>> before(const SearchProvider& provider, const json::Value& cursor, const json::Value& query, const SearchAsk& ask, json::Value* kept);
    json::Value after(const SearchProvider& provider, const json::Value& query, const SearchAsk& ask, const SearchAnswer& answer);
    json::Value query_of(const SearchAsk& ask) const;

    ai::StepLog& log_;
    const json::Value& config_;
    bool keeps_ = false;
    json::Value cursor_;                  // of the question that comes next, without its provider
    std::vector<std::string> questions_{"search"};
    std::vector<json::Value> observed_;  // answers whose bytes the log does not keep
    std::set<long long> read_;     // answers this process has already used
    long long open_ = -1;          // the reservation that waits for its answer
    mutable std::recursive_mutex mu_;  // `reserving` may ask for what is known so far
};

// Throws when the rows about searches do not hold together. The searches whose outcome is unknown.
std::vector<long long> check_query_rows(const json::Value& config, const Rows& rows);

}  // namespace ghn
