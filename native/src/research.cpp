#include "delegated_evidence.hpp"
#include "research.hpp"
#include "retained.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <filesystem>
#include <map>
#include <semaphore>
#include <thread>

#include "ai_client.hpp"
#include "question_documents.hpp"
#include "record_json.hpp"
#include "record_shapes.hpp"
#include "research_records.hpp"
#include "run_vectors.hpp"
#include "search_history.hpp"
#include "url.hpp"
#include "util.hpp"

namespace ghn::research {

using ai::fields;
using ai::strings;

namespace {

std::string brief(const std::string& text) {
    const auto line = collapse(text);
    return py_len(line) <= 400 ? line : py_prefix(line, 397) + "...";
}

[[noreturn]] void contract(const std::string& why) { throw AiError("research_contract", why); }

struct UnsupportedReview : AiError {
    Value review;
    UnsupportedReview(const std::string& why, Value said) : AiError("unsupported_answer", why), review(std::move(said)) {}
};

std::set<std::string> ids_of(const Value& questions) {
    std::set<std::string> out;
    for (const auto& one : questions.as_array()) out.insert(one.str("id"));
    return out;
}

std::set<std::string> answered(const Value& assessment) {
    std::set<std::string> out;
    if (!assessment.is_null())
        for (const auto& one : assessment.find("coverage")->as_array()) if (one.str("status") == "answered") out.insert(one.str("question_id"));
    return out;
}

bool complete(const Value& assessment) { return answered(assessment).size() == assessment.find("coverage")->size(); }

void add_new(Array& list, const std::vector<std::string>& more) {
    for (const auto& one : more)
        if (std::none_of(list.begin(), list.end(), [&](const auto& held) { return held.as_string() == one; })) list.push_back(one);
}

std::vector<std::string> texts(const Value& list) {
    std::vector<std::string> out;
    for (const auto& one : list.as_array()) out.push_back(one.as_string());
    return out;
}

Value sorted(const std::set<std::string>& all) { return strings({all.begin(), all.end()}); }

// The log of a run that is gone on with. What was done after the saved place is done once more from there, and a
// step whose row stands in the log already keeps that row, so the log tells everything once. Calls and fetches
// are not such steps: each has rows of its own, and those that are repeated are really made again.
class Again : public ai::StepLog {
public:
    Again(RunJournal& log, long long since) : log_(log), next_(static_cast<size_t>(since)) {
        const auto rows = log.rows();
        for (auto i = next_; i < rows.size(); ++i)
            if (told_once(rows[i]->str("event"))) left_.push_back(rows[i]);
    }
    long long append(Value row) override {
        if (!left_.empty() && told_once(row.str("event"))) {
            const std::lock_guard guard(mu_);
            const auto wanted = bare(record::read("LedgerRow", ai::whole_step(row, 0)));
            const auto held = std::find_if(left_.begin(), left_.end(), [&](const auto* one) { return one->str("event") == wanted.str("event") && bare(*one) == wanted; });
            if (held != left_.end()) {
                const auto place = (*held)->integer("sequence");
                left_.erase(held);
                return place;
            }
        }
        return log_.append(std::move(row));
    }
    Rows rows() const override { return log_.rows(); }

private:
    static bool told_once(const std::string& event) {
        static const std::set<std::string> calls{"fetch", "challenge", "encoding", "model_intent", "model_ack", "model_replay", "model_attempt", "query_intent", "query_ack",
                                                 "run_encoding_intent", "run_encoding_replay", "visual_model", "local_input"};
        return !calls.count(event);
    }
    static Value bare(Value row) {
        row.set("sequence", 0);
        row.set("latency_seconds", 0.0);
        return row;
    }
    RunJournal& log_;
    size_t next_;
    std::vector<const Value*> left_;
    std::mutex mu_;
};

class Session : public ai::PageUse {
public:
    Session(const Recipe& recipe, World& world, const Value& request, std::string run_id) : r_(recipe), w_(world), request_(request), run_id_(std::move(run_id)), hosts_(recipe.research()) {
        if (!w_.clock) w_.clock = [] { return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count(); };
        if (!w_.now) w_.now = [] { return now_seconds(); };
        if (!w_.sleep) w_.sleep = [](double seconds) { std::this_thread::sleep_for(std::chrono::duration<double>(seconds)); };
        if (!w_.cancelled) w_.cancelled = [] { return false; };
        if (auto evidence = request.find("delegation"))
            delegated_ = delegation::verify(*evidence, run_id_, request);
        started_ = w_.clock();
        languages_ = request.has("languages") ? texts(*request.find("languages")) : std::vector<std::string>{};
    }

    void open() {
        if (r_.journal) journal_ = RunJournal::start(*r_.journal, run_id_, goal(), r_.record, judge_identity());
        else memory_ = std::make_unique<ai::MemoryLog>();
        log_ = journal_ ? static_cast<ai::StepLog*>(journal_.get()) : memory_.get();
        if (r_.section("source_work")) work_ = SourceWork::create(*journal_);
        make({});
        if (graph_)
            for (const auto& seed : request_.find("seeds")->as_array()) held_to_graph([&] { graph_->discovered(seed.as_string(), graph_->question_id()); });
    }

    // From the start, with the answers that the log holds by now.
    void reopen() {
        if (!r_.section("research_recovery")) throw JournalError("the run was cut off before anything of it was saved, and only with [research_recovery] are its answers kept");
        take_up({}, {});
        collection_->restore(fields({{"frontier", Array{}}, {"visited", Array{}}}), {}, 0);
        if (graph_)
            for (const auto& seed : request_.find("seeds")->as_array()) held_to_graph([&] { graph_->discovered(seed.as_string(), graph_->question_id()); });
    }

    // Takes up the run where `saved` was written. The log may hold more by then, which is read again and not redone.
    void reopen(const Saved& saved) {
        const auto& state = saved.record;
        const auto& progress = *state.find("progress");
        const auto& harvest = *progress.find("harvest");
        const auto& held = harvest.find("ledger")->as_array();
        take_up(held, progress);
        if (graph_) {
            const auto* before = harvest.find("graph");
            const auto same = [](const Array& now, const Value& then) { return now.size() >= then.size() && std::equal(then.as_array().begin(), then.as_array().end(), now.begin()); };
            if (!before || before->is_null() || !same(graph_->nodes(), *before->find("nodes")) || !same(graph_->edges(), *before->find("edges")))
                throw AiError("graph_contract", "the run's graph is not the one that was saved");
        }
        std::vector<ai::KeptPage> pages;
        for (const auto& document : harvest.find("documents")->as_array()) pages.push_back(ai::page_of(document));
        collection_->restore(*state.find("session"), pages, since_);
        for (const auto& id : state.find("session")->find("semantic_sources")->as_array()) read_.insert(id.as_string());
        if (const auto* kept = harvest.find("retained_sources"))
            for (const auto& one : kept->as_array()) retained_.push_back(one);
        std::set<std::string> seen;
        for (const auto& row : held)
            if (row.str("event") == "discovery") seen.insert(url_host(row.str("url")));
        for (const auto& seed : request_.find("seeds")->as_array()) seen.insert(url_host(seed.as_string()));
        for (const auto& host : collection_->reference_hosts()) seen.insert(host);
        hosts_.restore(texts(*state.find("admitted_hosts")), seen);
        elapsed_ = harvest.find("receipt")->find("elapsed_seconds")->as_number() + std::max(0.0, w_.now() - state.find("saved_at")->as_number());

        questions_ = *progress.find("questions");
        rounds_ = progress.find("rounds")->as_array();
        assessment_ = *state.find("assessment");
        // Counted from the rounds, so that a run which pauses after each one still ends when nothing new turns up.
        for (auto one = rounds_.rbegin(); one != rounds_.rend() && (!one->has("pages_by_grade") || !one->find("pages_by_grade")->size()); ++one) ++idle_;
        if (state.str("schema") == "ghimera.research-checkpoint/1") {
            stage_ = state.str("next_action") == "answer" ? Stage::answer : Stage::plan;
            if (stage_ == Stage::plan && idle_ >= most_idle()) reason_ = "saturated";
            number_ = static_cast<long long>(rounds_.size()) + (stage_ == Stage::plan);
            return;
        }
        number_ = state.integer("round_number");
        if (record::given(state, "current_plan")) plan_ = *state.find("current_plan");
        context_ = state.str("assessment_context");
        urls_ = state.find("discovered_urls")->as_array();
        stop_ = state.str("collection_stop");
        for (const auto& one : state.find("before_documents")->as_array()) before_documents_.insert(one.as_string());
        for (const auto& one : state.find("before_answers")->as_array()) before_answers_.insert(one.as_string());
        may_answer_early_ = state.find("allow_retained_completion")->as_bool();
        if (const auto* start = state.find("quantum_start")) quantum_start_ = start->as_int();
        const auto phase = state.str("phase");
        if (phase == "collection") stage_ = state.str("leg") == "primary" ? Stage::collect : Stage::collect_cited, scope_ = ai::Scope::from(*state.find("scope"));
        else if (phase == "query") {
            const auto stage = state.find("pending_query")->find("cursor")->str("stage");
            stage_ = stage == "cited_by" ? Stage::cited_by : stage == "initial_retained" ? Stage::start : stage == "planned_retained" ? Stage::recall : Stage::discover;
            if (stage_ == Stage::recall) recalled_ = state.find("pending_query")->find("cursor")->integer("query_index");
        } else if (phase == "plan") stage_ = Stage::plan, asked_ = *state.find("model_request");
        else if (phase == "assessment") stage_ = context_ == "retained_first" ? Stage::assess_kept : Stage::assess;
        else {
            stage_ = Stage::answer;
            if (record::given(state, "current_answer")) answer_ = *state.find("current_answer");
        }
        saved_stage_ = true;
        if (stage_ == Stage::start || stage_ == Stage::plan || stage_ == Stage::answer) return;
        if (plan_.is_null()) throw JournalError("the saved place of the run has no plan");
        if (stage_ != Stage::recall && stage_ != Stage::assess_kept && stage_ != Stage::discover) owed_ = 0;  // counted since the quantum's own start
        // What the round's plan had to leave out stands only in the model's own words.
        const auto rows = journal_->rows();
        for (size_t i = rows.size(); i-- > 0;) {
            const auto* ack = rows[i]->find("model_ack");
            if (!ack || !record::given(*ack, "stored_output") || rows[static_cast<size_t>(ack->integer("intent_sequence"))]->find("model_intent")->str("phase") != "plan") continue;
            const auto plan = plan_;
            fit(record::parse("ResearchPlan", record::unpack_standard(ack->find("stored_output")->str("body_base64"))), false);
            if (!(plan == plan_)) throw JournalError("the saved plan is not the one that the planner gave");
            add_languages();
            break;
        }
    }

    Value drive(long long pause_after) {
        pause_at_ = pause_after ? static_cast<long long>(rounds_.size()) + pause_after : 0;
        try {
            if (stage_ == Stage::start) {
                number_ = 1;
                if (!std::exchange(saved_stage_, false)) import_local();
                retrieve(request_.str("intent"), false, 0);
                stage_ = Stage::plan;
            }
        } catch (const ModelHeld&) {
            throw;
        } catch (const AiError& e) {
            refuse(e);
            reason_ = "failed";
        }
        while (reason_.empty()) {
            try {
                step();
            } catch (const ModelHeld&) {
                throw;
            } catch (const AiError& e) {
                if (w_.cancelled()) throw Interrupted("the run was stopped");
                refuse(e);
                if (const auto* no = dynamic_cast<const UnsupportedReview*>(&e)) review_ = no->review;
                if (e.code == "unsupported_answer") {
                    // The next plan sees a gap, not an assessment that looks complete.
                    assessment_ = {};
                    may_answer_early_ = false;
                    // A refused answer is not evidence: a reviewer that keeps refusing must not keep the run going.
                    if (idle_after_round()) reason_ = "saturated";
                    else next_round();
                } else reason_ = "failed";
            }
        }
        return finish();
    }

    // ── what the collection asks of the graph ───────────────────────────────
    void read(const ai::KeptPage& page) override {
        if (graph_ && record::given(page.about, "local_input")) held_to_graph([&] { graph_->discovered(page.url, graph_->question_id()); });
        if (graph_ && !looks()) held_to_graph([&] { graph_->document(graph_document(page), revision_of(page)); });
    }
    void kept(const ai::KeptPage& page) override {
        // With its pictures, which are chosen once the page is judged, and read by now.
        if (graph_ && looks())
            held_to_graph([&] {
                const auto id = graph_->document(graph_document(page), revision_of(page));
                if (record::given(r_.graph.graph, "visual_projection")) graph_->show_pictures(id);
            });
        if (semantics_) extract(page, graph_document(page), revision_of(page), false);
    }
    void leads(const ai::KeptPage& page, const std::string& address) override {
        if (graph_) held_to_graph([&] { graph_->discovered(address, graph_->document(graph_document(page), revision_of(page))); });
    }

private:
    bool looks() const { return w_.files && w_.files->looks(); }
    // A scan that models have read has no parser: the policy they read it under stands for one.
    static std::string revision_of(const ai::KeptPage& page) {
        const auto* extracted = page.about.find("extracted");
        const auto* scan = extracted ? extracted->find("pdf_transcription") : nullptr;
        return scan && scan->is_object() ? "ghimera-native+pdf-transcription/1" : page.parse.str("parser_revision");
    }

    void import_local() {
        if (!request_.has("local_documents")) return;
        const auto policy = record::digest(*r_.section("local_inputs"));
        std::vector<Value> wanted;
        for (const auto& seed : request_.find("local_documents")->as_array())
            wanted.push_back(record::read("LocalSourceRequest", fields({{"schema", "ghimera.local-source-request/1"}, {"seed", seed}, {"policy_digest", policy}})));
        const auto stop = collection_->import_local(wanted);
        if (stop == "cancelled") throw Interrupted("the run was stopped");
        if (stop == "failed") throw AiError("local_input_failed", collection_->failure());
        resolve_names();
    }

    // Opens the run's files; `held` are the rows that its log had when it was saved.
    void take_up(const Array& held, const Value& progress) {
        journal_ = RunJournal::resume(*r_.journal, run_id_, expected_header());
        const auto rows = journal_->rows();
        if (held.size() > rows.size() || !std::equal(held.begin(), held.end(), rows.begin(), [](const Value& a, const Value* b) { return a == *b; }))
            throw JournalError("the saved place of the run is not one of its log");
        since_ = static_cast<long long>(held.size());
        const bool more = held.size() < rows.size();
        const bool keeps_searches = r_.recovery("query_control");
        if (more && !r_.section("research_recovery")) throw JournalError("the run went on after its last saved round, and without [research_recovery] it is unknown what of that is done");
        for (auto i = held.size(); i < rows.size(); ++i) {
            if (rows[i]->str("event") == "stop") throw JournalError("the run has ended");
            if (!keeps_searches && rows[i]->str("event") == "fetch" && starts_with(rows[i]->str("route"), "search:"))
                throw JournalError("the run searched after its last saved place, and the answers are kept only with research_recovery.query_control = \"serial_acknowledged\"");
            if (rows[i]->str("event") == "fetch" && !starts_with(rows[i]->str("route"), "search:")) ++owed_;
        }
        again_ = std::make_unique<Again>(*journal_, since_);
        log_ = again_.get();
        if (r_.section("source_work")) {
            work_ = std::filesystem::exists(journal_->directory() + "/source-work") ? SourceWork::open(*r_.journal, run_id_) : SourceWork::create(*journal_);
            if (!work_->take_over()) throw JournalError("another process is working on this run");
        }
        make(progress);
    }

    enum class Stage { start, plan, recall, assess_kept, discover, collect, cited_by, collect_cited, assess, answer };

    Value goal() const {
        auto out = fields({{"text", request_.str("intent")}, {"seeds", *request_.find("seeds")}});
        if (auto evidence = request_.find("delegation")) out.set("delegation_sha256", evidence->str("sha256"));
        return out;
    }
    Value judge_identity() const { return r_.models.judge.identity(); }
    Value expected_header() const {
        return record::read("JournalHeader", fields({{"schema", "chimera.run-journal-header/1"}, {"run_id", run_id_}, {"goal", goal()}, {"config", r_.record}, {"judge", judge_identity()}}));
    }

    ai::AiRole& role(const std::string& name) { return roles_.at(name); }
    AiModel& model(const std::string& name) { return *clients_.at(name); }

    void make(const Value& progress) {
        const auto most = r_.research().integer("max_model_input_chars");
        if (r_.section("model_work")) models_ = std::make_unique<ModelLog>(*log_, r_.record, since_);
        if (models_ && !models_->held().empty()) throw ModelHeld(models_->held());
        // A call whose answer is kept is let finish when the run is stopped: cut off, its outcome would be unknown.
        const auto stopped = models_ ? std::function<bool()>() : w_.cancelled;
        for (const char* name : {"planner", "analyst", "reviewer", "judge"}) {
            const auto& service = r_.models.role(name);
            clients_[name] = w_.model ? w_.model(service) : std::make_unique<ai::ModelClient>(service, w_.services, most, stopped);
            roles_.emplace(name, ai::AiRole(service, *clients_[name]));
        }
        if (r_.collect.dedup) copies_.emplace(w_.state, "research:" + run_id_, *r_.collect.dedup);
        ai::Collection::Options how;
        how.clock = w_.clock;
        how.sleep = w_.sleep;
        how.cancelled = w_.cancelled;
        how.copies = copies_ ? &*copies_ : nullptr;
        how.tells_acquired = r_.recovery("source_acquisition");
        if (r_.journal) how.keep_unread = [this](const ai::KeptPage& page) { return keep_unread(page); };
        if (looks())
            how.judged = [this](ai::KeptPage& page) {
                w_.files->look(page, {request_.str("intent"), texts(*request_.find("seeds"))}, scope_ ? *scope_ : ai::Scope{}, role("judge"), *log_, collection_->spend(), models_.get());
            };
        if (w_.files) w_.files->write_calls_to(models_.get());
        if (r_.recovery("source_completion") || r_.recovery("source_acquisition") || r_.recovery("source_processing")) how.progressed = [this] { if (scope_ && !w_.cancelled()) save_place(); };
        collection_ = std::make_unique<ai::Collection>(r_.collect, ai::Question{request_.str("intent"), texts(*request_.find("seeds"))},
                                                       ai::Collection::Ports{w_.pages, scorer_, role("judge"), *log_, models_.get(), work_.get(), this}, how);
        if (r_.collect.execution) semantic_slots_ = std::make_unique<std::counting_semaphore<>>(r_.collect.execution->record.integer("semantic_workers"));
        passages_.emplace(r_.scoring.encoder, w_.services, w_.cancelled);
        queries_.emplace(r_.scoring.intent_encoder(), w_.services, w_.cancelled);
        if (r_.scoring.log_vectors)
            vectors_.emplace(r_.scoring, run_id_, journal_->header_sha256(), *log_, collection_->spend(), [this](const std::vector<long long>& bytes) { journal_->check_capacity(bytes); });
        ai::MeaningScorer::Options meaning{w_.references, r_.collect.model_retry, w_.sleep, r_.collect.judgment.has_value(), vectors_ ? &*vectors_ : nullptr};
        scorer_.scorer = std::make_unique<ai::MeaningScorer>(r_.scoring, *passages_, *queries_, std::move(meaning));

        if (const auto* table = r_.section("graph"); table && table->find("enabled")->as_bool()) {
            sink_ = std::make_unique<graph::DirectoryGraphSink>(r_.graph.graph, run_id_);
            proof_log_ = std::make_unique<graph::RunLog>(*log_, models_.get());
            graph_ = std::make_unique<graph::ResearchGraph>(r_.graph.graph, run_id_, *sink_, r_.section("identity_automation") ? graph::identity_proof(r_.graph, *proof_log_) : graph::ResearchGraph::Proof{});
            held_to_graph([&] { graph_->start(request_.str("intent")); });
            if (const auto* s = r_.section("semantics")) {
                const auto* check = record::given(*s, "verification") ? s->find("verification") : nullptr;
                semantics_.emplace(r_.graph, model(s->str("model_role")), check ? &model(check->str("model_role")) : nullptr);
            }
            if (const auto* s = r_.section("identity_automation")) identity_.emplace(r_.graph, model(s->str("proposer_role")), model(s->str("reviewer_role")));
        }
        if (r_.reuse) {
            if (!w_.store) throw AiError("research_contract", "research.retained_evidence needs the store it names");
            if (r_.recovery("query_control") && !w_.store->corpus.config().recovery) throw AiError("research_contract", "research_recovery.query_control needs a store with encoding_recovery");
            w_.store->corpus.time_by(w_.clock);
            reader_.emplace(r_.reuse->reader, w_.store->corpus, *w_.store->query_encoder, w_.reranker);
            if (r_.reranking) {
                const auto& reader = r_.reuse->reader;
                rerank_.emplace(*r_.reranking, std::vector<corpus::ReaderBinding>{{reader.corpus_id, reader.config_sha256, reader.query_encoder.record, reader.retrieval ? reader.retrieval->record : Value()}},
                                *models_, *log_);
            }
            const auto* earlier = progress.is_object() ? progress.find("retrieval") : nullptr;
            recall_.emplace(*r_.reuse, *reader_, request_.str("intent"), rerank_ ? &*rerank_ : nullptr, earlier ? *earlier : Value());
        }
        const std::string engines = r_.section("discovery") ? "discovery" : "search";
        auto plan = w_.searches ? *w_.searches : search_plan(fields({{engines, *r_.raw.find(engines)}}), "", w_.store);
        if (engines == "search")  // an engine on its own has no limits of its own
            for (auto& one : plan.providers) one.max_response_bytes = r_.record.find("http")->integer("max_response_bytes"), one.timeout_seconds = r_.record.find("request_timeout_seconds")->as_number();
        searcher_.emplace(std::move(plan), w_.services, w_.sleep);
        std::vector<Value> answers;
        if (const auto* held = progress.is_object() ? progress.find("search_observations") : nullptr) answers = held->as_array();
        history_ = std::make_unique<SearchHistory>(*log_, r_.record, std::move(answers));
        history_->spend = &collection_->spend();
        if (r_.section("research_recovery")) history_->reserving = [this](const Value& reservation) { save_before_search(reservation); };
    }

    std::string keep_unread(const ai::KeptPage& page) const {
        const auto name = ".refused-pages/" + run_id_ + "/" + page.sha256;
        const auto path = r_.journal->directory + "/" + name;
        for (const auto& folder : {r_.journal->directory + "/.refused-pages", r_.journal->directory + "/.refused-pages/" + run_id_}) {
            std::filesystem::create_directory(folder);
            std::filesystem::permissions(folder, std::filesystem::perms::owner_all);
        }
        write_file_atomic(path, page.raw, 0600);
        return name;
    }

    template <class Work>
    static void held_to_graph(Work&& work) {
        try { work(); } catch (const SpecError& e) { throw AiError("graph_contract", e.what()); }
    }

    // A copy of the log as the graph's jobs read it, one for each job at a time.
    struct Mirror {
        explicit Mirror(Session& of) : of_(of) {
            const std::lock_guard guard(of_.mirrors_mu_);
            if (of_.mirrors_.empty()) log = std::make_unique<graph::RunLog>(*of_.log_, of_.models_.get());
            else log = std::move(of_.mirrors_.back()), of_.mirrors_.pop_back();
        }
        ~Mirror() {
            const std::lock_guard guard(of_.mirrors_mu_);
            of_.mirrors_.push_back(std::move(log));
        }
        Session& of_;
        std::unique_ptr<graph::RunLog> log;
    };

    void extract(const ai::KeptPage& page, graph::GraphDocument document, const std::string& revision, bool every_refusal) {
        std::string id;
        held_to_graph([&] { id = graph_->document(document, revision); });
        std::shared_ptr<std::mutex> turn;
        {
            const std::lock_guard guard(read_mu_);
            auto& one = turns_[id];
            if (!one) one = std::make_shared<std::mutex>();
            turn = one;
        }
        const std::lock_guard alone(*turn);
        {
            const std::lock_guard guard(read_mu_);
            if (read_.count(id)) return;
        }
        if (semantic_slots_) semantic_slots_->acquire();
        struct Free {
            std::counting_semaphore<>* slots;
            ~Free() { if (slots) slots->release(); }
        } free{semantic_slots_.get()};
        document.record = ai::document_record(page);
        Mirror mirror(*this);
        held_to_graph([&] { semantics_->extract(request_.str("intent"), document, id, *graph_, *mirror.log, every_refusal); });
        const std::lock_guard guard(read_mu_);
        read_.insert(id);
    }

    void resolve_names() {
        if (!identity_) return;
        Mirror mirror(*this);
        held_to_graph([&] { identity_->run(request_.str("intent"), *graph_, *mirror.log); });
    }

    void refuse(const AiError& e, const std::string& url = "") {
        auto row = ai::step("refusal", e.code, {{"refusal", e.code}});
        if (!url.empty()) row.set("url", url);
        if (const std::string said = e.what(); !said.empty()) row.set("detail", brief(said));
        log_->append(std::move(row));
    }

    // ── pages an AI is shown ────────────────────────────────────────────────
    struct Shown {
        Pages pages;
        Value notices = Value::array();
        Value records() const {
            Array out;
            for (const auto& page : pages) out.push_back(ai::document_record(*page));
            return out;
        }
    };
    Shown shown(bool for_answers) const {
        Shown out;
        out.pages = evidence_of(collection_->pages());
        out.pages.insert(out.pages.end(), delegated_.begin(), delegated_.end());
        if (recall_) {
            std::set<std::string> held;
            for (const auto& page : out.pages) held.insert(record::digest(ai::document_record(*page)));
            const auto originals = recall_->originals();
            for (const auto& one : originals.as_array())
                if (held.insert(one.find("origin")->str("document_sha256")).second) out.pages.push_back(kept_page(one));
            out.notices = recall_->notices();
        }
        if (!for_answers) return out;
        out.pages = answer_order(out.pages);
        std::set<std::string> left;
        for (const auto& page : out.pages) left.insert(record::digest(ai::document_record(*page)));
        Array notices;
        for (const auto& notice : out.notices.as_array()) if (left.count(notice.str("document_sha256"))) notices.push_back(notice);
        out.notices = notices;
        return out;
    }
    std::shared_ptr<const ai::KeptPage> kept_page(const Value& original) const {
        auto& page = originals_[original.find("origin")->str("document_sha256")];
        if (!page) page = std::make_shared<const ai::KeptPage>(ai::page_of(*original.find("document")));
        return page;
    }
    ai::AiRole::Subject subject(const Shown& shown) const {
        ai::AiRole::Subject out{request_.str("intent"), questions_, {}, shown.notices};
        for (const auto& page : shown.pages) out.pages.push_back(page.get());
        return out;
    }

    // ── one call to a model ─────────────────────────────────────────────────
    Value call(const std::string& phase, const std::string& name, const std::string& shape, const std::string& reply, const Value& request, const std::function<Value(ai::AiRole&)>& send) {
        const auto whole = record::read(shape, request);
        auto told = whole;
        told.erase("documents");
        const long long size = static_cast<long long>(py_len(record::text(told))), most = r_.research().integer("max_model_input_chars");
        if (size > most) contract("the " + phase + " request has " + std::to_string(size) + " characters, over research.max_model_input_chars=" + std::to_string(most));
        auto& who = role(name);
        const auto input = models_ ? port_input({whole}) : "";
        if (r_.section("research_recovery")) save_before_model(phase, whole, input, who.service().identity());
        const auto once = [&] {
            const auto began = w_.clock();
            auto row = ai::step(phase, "", {{"model", who.service().identity()}});
            if (const auto* graph = shape == "PlanningRequest" ? whole.find("graph_context") : nullptr) row.set("planning_graph", *graph);
            const auto took = [&] { row.set("latency_seconds", std::max(0.0, w_.clock() - began)); };
            const auto failed = [&](const AiError& e, const Value& evidence) {
                took();
                row.set("refusal", e.code);
                row.set("detail", brief(e.what()));
                row.set("reason", w_.cancelled() ? "model_cancelled" : "model_failed");
                if (!evidence.is_null()) row.set("model_call", evidence);
                log_->append(row);
            };
            try {
                const auto ask = [&] { return record::read(reply, send(who)); };
                const auto said = models_ ? models_->record({.phase = phase, .model = who.service().identity(), .request = input}, ask) : ask();
                took();
                if (record::given(said, "model_call")) row.set("model_call", *said.find("model_call"));
                row.set("reason", "model_response:" + ai::content_digest_of(said));
                log_->append(row);
                return said;
            } catch (const ModelHeld&) {
                throw;
            } catch (const AiCallError& e) {
                failed(e, e.evidence);
                throw;
            } catch (const AiError& e) {
                failed(e, {});
                throw;
            }
        };
        if (w_.cancelled()) throw Interrupted("the run was stopped");
        auto said = models_ ? once() : retry_transient(r_.collect.model_retry, once, w_.sleep);
        return said;
    }

    // ── the round ───────────────────────────────────────────────────────────
    void next_round() {
        stage_ = Stage::plan;
        number_ = static_cast<long long>(rounds_.size()) + 1;
    }

    void step() {
        if (w_.cancelled()) throw Interrupted("the run was stopped");
        switch (stage_) {
            case Stage::start:
            case Stage::plan: make_plan(); stage_ = Stage::recall; recalled_ = 0; break;
            case Stage::recall:
                for (const auto& queries = plan_.find("queries")->as_array(); recalled_ < static_cast<long long>(queries.size()); ++recalled_) retrieve(queries[static_cast<size_t>(recalled_)].str("text"), true, recalled_);
                stage_ = Stage::assess_kept;
                break;
            case Stage::assess_kept: assess_kept(); break;
            case Stage::discover: discover(); begin_quantum(); stage_ = Stage::collect; break;
            case Stage::collect:
                scope_ = scope_ ? scope_ : hosts_.scope();
                stop_ = "frontier_empty";
                leg_ = "primary";
                if (scope_) collect(saved_stage_ ? std::vector<std::string>{} : texts(urls_));
                stage_ = stop_ == "failed" ? Stage::assess : Stage::cited_by;
                break;
            case Stage::cited_by: {
                scope_ = scope_ ? scope_ : hosts_.scope();
                const auto more = scope_ ? cited_by() : std::vector<std::string>{};
                add_new(urls_, more);
                leg_ = "cited_by";
                stage_ = more.empty() ? Stage::assess : Stage::collect_cited;
                break;
            }
            case Stage::collect_cited:
                leg_ = "cited_by";
                if (left_of_round() > 0 || saved_stage_) collect({});
                stage_ = Stage::assess;
                break;
            case Stage::assess: assess_round(); break;
            case Stage::answer: answer(); break;
        }
        saved_stage_ = false;
    }

    void make_plan() {
        const auto& research = r_.research();
        ai::AiRole::Planning planning;
        Value request;
        const auto all = shown(false);
        if (asked_.is_null()) {
            resolve_names();
            Value view;
            if (!r_.graph.planning.is_null()) {
                Mirror mirror(*this);
                view = graph::planning_view(r_.graph, mirror.log->rows());
            }
            request = fields({{"intent", request_.str("intent")}, {"questions", questions_}, {"documents", all.records()}, {"assessment", assessment_}, {"max_questions", *research.find("max_questions")},
                              {"max_queries", *research.find("max_queries_per_round")}, {"max_query_chars", *research.find("max_query_chars")}, {"graph_context", view}, {"retained_sources", all.notices},
                              {"languages", strings(languages_)}, {"readings", planning_readings(all.pages)}});
        } else request = std::exchange(asked_, {});
        planning.assessment = *request.find("assessment");
        planning.max_questions = request.integer("max_questions");
        planning.max_queries = request.integer("max_queries");
        planning.max_query_chars = request.integer("max_query_chars");
        planning.languages = languages_;
        if (const auto* notes = request.find("readings")) planning.readings = *notes;
        if (record::given(request, "graph_context")) {
            planning.graph = *request.find("graph_context");
            for (const auto& id : graph::references(planning.graph)) planning.graph_ids.insert(id);
        }
        planning.reuses_kept_pages = r_.reuse.has_value();
        const auto raw = call("plan", "planner", "PlanningRequest", "ResearchPlan", request, [&](ai::AiRole& planner) { return planner.plan(subject(all), planning); });
        fit(raw, true);
        check_plan(planning.graph_ids);
        questions_ = *plan_.find("questions");
        trace_plan();
        hosts_.include(collection_->reference_hosts());
        before_documents_ = documents_now();
        before_leads_ = collection_->followed_leads().size();
        before_answers_ = answered(rounds_.empty() ? assessment_ : *rounds_.back().find("assessment"));
        urls_.clear();
        scope_.reset();
        added_.clear();
        added_omitted_.clear();
        context_ = "post_collection";
    }

    void note(const std::string& text) { log_->append(ai::step("policy", brief(text))); }
    static std::string tongue(const Value& query) { return record::given(query, "language") ? query.str("language") : "any"; }

    // A plan is never refused for its size: long searches are cut at a word, and those over the limit left out.
    void fit(const Value& raw, bool tell) {
        const auto& research = r_.research();
        auto cut = cut_queries(raw.find("queries")->as_array(), research.integer("max_query_chars"));
        auto fitted = balance_queries(cut.queries, research.integer("max_queries_per_round"), languages_);
        if (tell) for (const auto& one : cut.truncated) note("query_truncated to " + std::to_string(py_len(one.str("text"))) + " chars (" + tongue(one) + "): " + one.str("text"));
        if (tell) note_omitted(fitted.omitted);
        plan_ = raw;
        omitted_ = fitted.omitted;
        truncated_ = cut.truncated;
        if (omitted_.empty() && truncated_.empty()) return;
        plan_.set("queries", fitted.queries);
        if (!tell) return;
        log_->append(ai::step("policy", "plan_fitted: raw=" + ai::content_digest_of(raw) + " fitted=" + ai::content_digest_of(plan_) + " omitted=" + std::to_string(omitted_.size()) +
                                            " truncated=" + std::to_string(truncated_.size())));
    }
    void note_omitted(const Array& queries) {
        for (const auto& one : queries) note("query_omitted over max_queries_per_round " + std::to_string(r_.research().integer("max_queries_per_round")) + " (" + tongue(one) + "): " + one.str("text"));
    }

    void check_plan(const std::set<std::string>& in_graph) const {
        const auto& research = r_.research();
        const auto& questions = plan_.find("questions")->as_array();
        const auto ids = ids_of(questions);
        if (ids.size() != questions.size() || static_cast<long long>(ids.size()) > research.integer("max_questions")) contract("the plan has a question twice, or more than research.max_questions");
        for (const auto& one : questions) if (py_strip(one.str("text")).empty()) contract("the plan has an empty question");
        if (questions_.size() && !(*plan_.find("questions") == questions_)) contract("a later plan changed the questions of the first");
        const auto& queries = plan_.find("queries")->as_array();
        if (static_cast<long long>(queries.size()) > research.integer("max_queries_per_round")) contract("the plan has more searches than research.max_queries_per_round");
        for (const auto& query : queries) {
            const auto serves = texts(*query.find("question_ids"));
            const auto text = query.str("text");
            if (py_strip(text).empty() || static_cast<long long>(py_len(text)) > research.integer("max_query_chars")) contract("a planned search is empty or over research.max_query_chars");
            if (std::set<std::string>(serves.begin(), serves.end()).size() != serves.size() || !std::all_of(serves.begin(), serves.end(), [&](const auto& id) { return ids.count(id); }))
                contract("a planned search serves a question that the plan does not have");
            if (const auto* refs = query.find("graph_refs"))
                for (const auto& ref : refs->as_array()) if (!in_graph.count(ref.as_string())) contract("a planned search names something that is not in the graph");
        }
    }

    void trace_plan() {
        trace_.clear();
        if (graph_) held_to_graph([&] { trace_ = graph_->plan(plan_, r_.models.planner.revision); });
    }

    void retrieve(const std::string& text, bool planned, long long index) {
        if (!recall_) return;
        try {
            std::optional<corpus::RerankDecision> decision;
            if (rerank_) decision = corpus::RerankDecision{"retained", "retained:" + sha256_hex(text), {}};
            const std::lock_guard guard(w_.store->mu);
            recall_->ask(text, decision, history_->store_turn(planned, static_cast<int>(number_), static_cast<int>(index)).get());
        } catch (const ModelHeld&) {
            throw;
        } catch (const AiError& e) {  // a store that does not answer never stops the search for sources
            refuse(e);
        } catch (const std::exception& e) {
            refuse(AiError("search_unavailable", std::string("the store: ") + e.what()));
        }
        if (!graph_) return;
        const auto originals = recall_->originals();
        for (const auto& one : originals.as_array()) admit(one);
    }

    // A page of the store gets its place in this run's graph; what earlier runs made of it is not taken over.
    void admit(const Value& original) {
        const auto& origin = *original.find("origin");
        const auto same = [&](const Value& held) { return held.find("origin")->str("document_sha256") == origin.str("document_sha256"); };
        if (std::any_of(retained_.begin(), retained_.end(), same)) return;
        const auto& policy = *r_.reuse;
        if (static_cast<long long>(retained_.size()) >= policy.max_source_documents) throw AiError("bound_exceeded", "more kept pages than retained_evidence.max_source_documents");
        long long bytes = static_cast<long long>(record::text(*original.find("document")).size());
        for (const auto& held : retained_) bytes += static_cast<long long>(record::text(*held.find("document")).size());
        if (bytes > policy.max_snapshot_bytes) throw AiError("bound_exceeded", "the kept pages are over retained_evidence.max_snapshot_bytes");
        const auto page = kept_page(original);
        auto document = graph_document(*page);
        document.provenance.set("retained_source", origin);
        const auto revision = "ghimera-retained-original/1@" + origin.str("document_sha256");
        std::string operation;
        if (work_) {
            operation = work_->retained(original, rows_now());
            if (work_->state(operation) == "acquired") work_->processing(operation);
        }
        held_to_graph([&] {
            const auto id = graph_->document(document, revision);
            if (record::given(r_.graph.graph, "visual_projection")) graph_->show_pictures(id);
        });
        log_->append(ai::step("retained_source", "retained_original_admitted", {{"url", page->url}, {"retained_source", origin}}));
        retained_.push_back(original);
        try {
            if (semantics_) extract(*page, document, revision, true);
        } catch (const AiError& e) {
            log_->append(ai::step("refusal", "retained_semantics_refused", {{"url", page->url}, {"refusal", e.code}, {"retained_failure", origin}}));
            if (work_ && e.code != "graph_contract" && e.code != "graph_sink_failed" && !done(operation)) work_->refused(operation, e.code, rows_now());
            throw;
        }
        if (work_ && !done(operation)) work_->processed(operation, rows_now());
    }
    bool done(const std::string& operation) const { return record::given(work_->operation(operation), "finished_at"); }
    long long rows_now() const { return static_cast<long long>(log_->rows().size()); }

    void assess_kept() {
        stage_ = Stage::discover;
        if (!recall_ || !r_.reuse->assess_before_discovery || !may_answer_early_ || request_.find("seeds")->size() || !recall_->originals().size()) return;
        context_ = "retained_first";
        assessment_ = assess();
        if (!questions_.size() || !complete(assessment_)) return;
        rounds_.push_back(record::read("ResearchRound", fields({{"number", number_}, {"queries", *plan_.find("queries")}, {"discovered_urls", Array{}}, {"assessment", assessment_}, {"collection_stop", "retained_evidence"}})));
        checkpoint();
        may_answer_early_ = false;
        stage_ = Stage::answer;
    }

    SearchAsk ask_for(const Value& query) const {
        SearchAsk ask;
        ask.text = query.str("text");
        ask.language = query.str("language");
        ask.results = static_cast<int>(r_.research().integer("results_per_query"));
        ask.timeout_seconds = r_.record.find("request_timeout_seconds")->as_number();
        ask.max_bytes = r_.record.find("http")->integer("max_response_bytes");
        ask.now = w_.now();
        ask.cancelled = w_.cancelled;
        return ask;
    }

    using Answers = std::vector<SearchHistory::Turn::Answer>;
    // Puts all of them to the engines, research.search_concurrency at a time.
    std::vector<Answers> search(const Array& queries, const std::function<std::function<long long(const SearchProvider&)>(size_t)>& cite = {}) {
        std::vector<Answers> out(queries.size());
        std::vector<std::exception_ptr> failed(queries.size());
        std::atomic<size_t> next{0};
        const auto work = [&] {
            for (size_t i; (i = next++) < queries.size() && !w_.cancelled();) {
                try {
                    const auto turn = history_->turn(static_cast<int>(number_), static_cast<int>(i), queries[i], cite ? cite(i) : std::function<long long(const SearchProvider&)>());
                    auto ask = ask_for(queries[i]);
                    ask.log = turn.get();
                    const auto found = searcher_->find(ask, w_.state, use_, "research:" + run_id_);
                    if (!found.refused.empty() && !w_.cancelled()) refuse(AiError("search_unavailable", found.detail));
                    out[i] = turn->answers();
                } catch (...) {
                    failed[i] = std::current_exception();
                }
            }
        };
        {
            std::vector<std::jthread> more;
            for (long long k = 1; k < std::min<long long>(r_.research().integer("search_concurrency"), static_cast<long long>(queries.size())); ++k) more.emplace_back(work);
            work();
        }
        for (const auto& one : failed) if (one) std::rethrow_exception(one);
        if (w_.cancelled()) throw Interrupted("the run was stopped");
        return out;
    }

    // Searches for the languages that the plan left out. They count against the same limit.
    void add_languages() {
        const auto& planned = plan_.find("queries")->as_array();
        auto with_omitted = planned;
        with_omitted.insert(with_omitted.end(), omitted_.begin(), omitted_.end());
        auto more = balance_queries(language_queries(*plan_.find("questions"), with_omitted, languages_, r_.research().integer("max_query_chars")),
                                    std::max(0LL, r_.research().integer("max_queries_per_round") - static_cast<long long>(planned.size())), languages_);
        added_ = more.queries;
        added_omitted_ = more.omitted;
    }

    void discover() {
        if (trace_.empty()) trace_plan();
        const auto& planned = plan_.find("queries")->as_array();
        add_languages();
        note_omitted(added_omitted_);
        for (const auto& query : added_)
            for (const auto& own : planned) {
                const auto serves = texts(*own.find("question_ids"));
                if (std::find(serves.begin(), serves.end(), query.find("question_ids")->as_array().front().as_string()) == serves.end()) continue;
                if (const auto held = trace_.find(ai::content_digest_of(own)); held != trace_.end()) trace_[ai::content_digest_of(query)] = held->second;
                break;
            }
        if (graph_) std::erase_if(added_, [&](const auto& query) { return !trace_.count(ai::content_digest_of(query)); });
        auto queries = planned;
        queries.insert(queries.end(), added_.begin(), added_.end());
        const auto found = search(queries);
        const auto [engine, revision] = r_.search_identity();
        std::vector<std::string> urls;
        for (size_t i = 0; i < queries.size(); ++i)
            for (const auto& answer : found[i])
                for (const auto& hit : answer.observation.find("response")->find("hits")->as_array()) {
                    const auto url = hit.str("url");
                    if (!hosts_.accept(url)) {
                        refuse(AiError("out_of_scope", "research source policy did not admit this discovered URL"), url);
                        continue;
                    }
                    urls.push_back(url);
                    log_->append(ai::step("discovery", "grounded:" + engine + "@" + revision, {{"url", url}}));
                    if (graph_) held_to_graph([&] { graph_->discovered(url, trace_.at(ai::content_digest_of(queries[i]))); });
                }
        Array all;
        if (number_ == 1)
            for (const auto& seed : texts(*request_.find("seeds"))) {
                if (hosts_.accept(seed)) add_new(all, {seed});
                else refuse(AiError("out_of_scope", "research source policy did not admit this seed URL"), seed);
            }
        add_new(all, urls);
        urls_ = std::move(all);
    }

    // Pages of this round that were fetched before the run was taken up again count for it too.
    void begin_quantum() { quantum_start_ = collection_->spend().fetches - std::exchange(owed_, 0); }
    long long left_of_round() { return r_.research().integer("max_pages_per_round") - (collection_->spend().fetches - quantum_start_); }

    void collect(const std::vector<std::string>& seeds) {
        collection_->ask_about(questions_);
        stop_ = collection_->collect(*scope_, seeds, std::max(0LL, left_of_round()), false);
        if (stop_ == "cancelled") throw Interrupted("the run was stopped");
        if (stop_ != "failed") resolve_names();
    }

    // Looks for pages that cite the ones kept. A search result is a lead to such a page and no proof of a citation.
    std::vector<std::string> cited_by() {
        const auto& rules = r_.collect.references;
        if (!rules || !rules->discover_cited_by) return {};
        const auto rows = log_->rows();
        long long round_began = 0;
        for (const auto* row : rows) if (row->str("event") == "plan") round_began = row->integer("sequence");
        const auto asked_before = [&](const Value& reference) -> long long {
            const auto now = log_->rows();
            for (size_t i = static_cast<size_t>(round_began); i < now.size(); ++i)
                if (const auto* held = now[i]->find("reference_query"); held && *held == reference) return static_cast<long long>(i);
            return -1;
        };
        struct Parent { std::shared_ptr<const ai::KeptPage> page; };
        std::vector<Parent> parents;
        Array queries;
        for (const auto& page : evidence_of(collection_->pages())) {
            const auto text = ai::cited_by_query(*rules, *page);
            if (static_cast<long long>(py_len(text)) > r_.research().integer("max_query_chars")) {
                refuse(AiError("research_contract", "the search for pages that cite this one is over research.max_query_chars"), page->url);
                continue;
            }
            const auto source = ai::reference_source(*page);
            const bool in_this_round = std::any_of(rows.begin() + round_began, rows.end(), [&](const auto* row) { const auto* held = row->find("reference_query"); return held && held->is_object() && *held->find("source") == source; });
            if (!in_this_round && !collection_->claim_cited_by(*page)) continue;
            parents.push_back({page});
            queries.push_back(record::read("SearchQuery", fields({{"text", text}, {"question_ids", sorted_ids()}})));
        }
        const auto found = search(queries, [&](size_t i) {
            return [&, i](const SearchProvider& provider) {
                const auto& page = *parents[i].page;
                const auto [name, revision] = named(provider);
                const auto origin = collection_->reference_origin(page.url);
                const auto text = queries[i].str("text");
                const auto reference = record::read("ReferenceQuery", fields({{"schema", "chimera.reference-query/1"}, {"source", ai::reference_source(page)}, {"parent_hops", collection_->reference_hops(page.url)},
                                                                              {"origin_url", origin ? Value(*origin) : Value()}, {"query", text}, {"provider", name}, {"provider_revision", revision}}));
                if (const auto held = asked_before(reference); held >= 0) return held;
                return log_->append(ai::step("reference_query", "candidate_citing_sources", {{"url", page.url}, {"query", text}, {"reference_query", reference}}));
            };
        });
        std::vector<std::string> accepted;
        for (size_t i = 0; i < parents.size(); ++i) {
            const auto& page = *parents[i].page;
            std::map<std::pair<std::string, std::string>, Value> proofs;  // by address and the words it is scored by
            std::vector<ai::PageLink> links;
            std::set<std::pair<std::string, std::string>> seen;
            for (const auto& answer : found[i]) {
                const auto& observation = answer.observation;
                const auto bytes = record::unpack(observation.find("response")->str("raw"));
                for (const auto& hit : observation.find("response")->find("hits")->as_array()) {
                    const auto url = hit.str("url"), title = hit.str("title"), snippet = hit.str("snippet");
                    if (!is_http_url(url) || url.find('#') != std::string::npos) {
                        refuse(AiError("out_of_scope", "cited-by search hit failed the reference proof contract"), url);
                        continue;
                    }
                    if (!seen.insert({url, title}).second) continue;
                    const auto words = scoring_anchor(url, title, snippet);
                    const auto proof = record::read("SearchReference", fields({{"schema", "chimera.search-reference/1"}, {"target_url", url}, {"anchor", title}, {"snippet", snippet}, {"provider", observation.str("provider")},
                                                                               {"provider_revision", observation.str("provider_revision")}, {"query", queries[i].str("text")}, {"response_sha256", sha256_hex(bytes)},
                                                                               {"query_sequence", answer.citing_row}}));
                    if (!proofs.count({url, words})) links.push_back({url, words, 0});
                    proofs[{url, words}] = proof;
                }
            }
            if (!links.empty() || !found[i].empty()) {
                const auto ranked = collection_->score(page, links);
                const auto origin = collection_->reference_origin(page.url);
                for (size_t k = 0; k < ranked.size() && k < static_cast<size_t>(rules->max_candidates_per_parent); ++k)
                    if (collection_->follow(page, proofs.at({ranked[k].url, ranked[k].anchor}), ranked[k].score, *scope_, collection_->reference_hops(page.url), origin)) accepted.push_back(ranked[k].url);
            }
        }
        Array once;
        add_new(once, accepted);
        return texts(once);
    }
    Value sorted_ids() const {
        Array out;
        for (const auto& one : questions_.as_array()) out.push_back(one.str("id"));
        return out;
    }

    // ── what is known by now ────────────────────────────────────────────────
    void check_citations(const Value& list, const Pages& pages) const {
        for (const auto& citation : list.as_array())
            if (std::none_of(pages.begin(), pages.end(), [&](const auto& page) { return ai::citation_matches(citation, *page); })) throw AiError("unsupported_answer", "a quote is not in the page it names");
    }

    Value assess() {
        const auto all = shown(true);
        const auto request = fields({{"intent", request_.str("intent")}, {"questions", questions_}, {"documents", all.records()}, {"retained_sources", all.notices}});
        auto said = call("assessment", "analyst", "EvidenceRequest", "Assessment", request, [&](ai::AiRole& analyst) { return analyst.assess(subject(all)); });
        const auto& coverage = said.find("coverage")->as_array();
        std::set<std::string> covered;
        for (const auto& one : coverage) covered.insert(one.str("question_id"));
        if (covered != ids_of(questions_) || coverage.size() != covered.size()) contract("the assessment does not cover each question once");
        for (const auto& one : coverage) check_citations(*one.find("citations"), all.pages);
        return said;
    }

    std::set<std::string> documents_now() const {
        std::set<std::string> out;
        for (const auto& page : evidence_of(collection_->pages())) out.insert(page->sha256);
        return out;
    }

    void assess_round() {
        const auto base = [&] { return fields({{"number", number_}, {"queries", *plan_.find("queries")}, {"discovered_urls", urls_}, {"assessment", {}}, {"collection_stop", stop_}}); };
        if (stop_ == "failed") {
            rounds_.push_back(record::read("ResearchRound", base()));
            reason_ = "failed";
            return;
        }
        context_ = "post_collection";
        assessment_ = assess();
        const auto known = ids_of(questions_);
        auto by_language = Value::object(), by_grade = Value::object(), informed = Value::object();
        const auto count = [](Value& table, const std::string& key) { table.set(key, table.integer(key) + 1); };
        for (const auto& page : evidence_of(collection_->pages())) {
            if (before_documents_.count(page->sha256)) continue;
            if (!languages_.empty()) count(by_language, page->language);
            count(by_grade, page->reading.grade());
            std::set<std::string> once;
            for (const auto& id : page->reading.informs) if (known.count(id) && once.insert(id).second) count(informed, id);
        }
        const auto leads = collection_->followed_leads();
        // The searches since this round's plan, counted in the log, which a run that was taken up again has whole.
        long long searches = 0;
        for (const auto* row : log_->rows()) {
            if (row->str("event") == "plan") searches = 0;
            const auto* query = row->find("query_reservation");
            searches += (query && query->str("channel") == "discovery") || (row->str("event") == "fetch" && !row->has("query_ack") && starts_with(row->str("route"), "search:"));
        }
        auto round = base();
        round.set("assessment", assessment_);
        auto left_out = omitted_;
        left_out.insert(left_out.end(), added_omitted_.begin(), added_omitted_.end());
        for (const auto& [key, value] : std::initializer_list<json::Member>{{"language_queries", added_}, {"omitted_queries", left_out}, {"truncated_queries", truncated_}, {"pages_by_language", by_language},
                                                                            {"pages_by_grade", by_grade}, {"informed_questions", informed},
                                                                            {"followed_leads", strings({leads.begin() + static_cast<long>(std::min(before_leads_, leads.size())), leads.end()})}, {"searches_made", searches}})
            round.set(key, value);
        const auto now = documents_now();
        const auto fresh = std::count_if(now.begin(), now.end(), [&](const auto& sha) { return !before_documents_.count(sha); });
        const auto answers = answered(assessment_);
        const auto settled = std::count_if(answers.begin(), answers.end(), [&](const auto& id) { return !before_answers_.count(id); });
        if (r_.section("discovery")) round.set("discovery_progress", fields({{"new_documents", fresh}, {"new_answers", settled}}));
        rounds_.push_back(record::read("ResearchRound", round));
        searcher_->learned(w_.state, "research:" + run_id_, static_cast<int>(fresh), static_cast<int>(settled));
        checkpoint();
        if (questions_.size() && complete(assessment_)) {
            stage_ = Stage::answer;
            return;
        }
        if (idle_after_round()) reason_ = "saturated";
        else next_round();
    }

    // Counts a round that kept no new page, and says whether there were too many of them in a row.
    bool idle_after_round() {
        const auto now = documents_now();
        const bool fresh = std::any_of(now.begin(), now.end(), [&](const auto& sha) { return !before_documents_.count(sha); });
        idle_ = fresh ? 0 : idle_ + 1;
        return idle_ >= most_idle();
    }

    void answer() {
        const auto all = shown(true);
        const auto told = [&](const char* key, const Value& value) {
            return fields({{"intent", request_.str("intent")}, {"questions", questions_}, {"documents", all.records()}, {"retained_sources", all.notices}, {key, value}});
        };
        auto draft = std::exchange(answer_, {});
        if (draft.is_null())
            draft = call("answer", "analyst", "AnswerRequest", "AnswerDraft", told("assessment", assessment_), [&](ai::AiRole& analyst) { return analyst.answer(subject(all), assessment_); });
        std::set<std::string> served;
        long long chars = 0;
        for (const auto& claim : draft.find("claims")->as_array()) {
            for (const auto& id : claim.find("question_ids")->as_array()) served.insert(id.as_string());
            chars += static_cast<long long>(py_len(claim.str("text")));
        }
        if (served != ids_of(questions_)) throw AiError("unsupported_answer", "the answer does not speak to exactly the questions of the run");
        if (chars > r_.research().integer("max_answer_chars")) throw AiError("unsupported_answer", "the answer is over research.max_answer_chars");
        for (const auto& claim : draft.find("claims")->as_array()) check_citations(*claim.find("citations"), all.pages);
        proposed_ = draft;
        auto said = call("review", "reviewer", "ReviewRequest", "AnswerReview", told("answer", draft), [&](ai::AiRole& reviewer) { return reviewer.review(subject(all), draft); });
        proposed_ = {};
        const auto& claims = said.find("claims")->as_array();
        std::set<long long> checked;
        for (const auto& one : claims) checked.insert(one.integer("index"));
        const auto wanted = draft.find("claims")->size();
        if (said.str("answer_digest") != ai::content_digest_of(draft) || !said.find("intent_covered")->as_bool() || claims.size() != wanted || checked.size() != wanted || *checked.begin() != 0 ||
            *checked.rbegin() != static_cast<long long>(wanted) - 1 || std::any_of(claims.begin(), claims.end(), [](const auto& one) { return one.str("verdict") != "supported"; }) ||
            draft.find("confidence")->as_number() < r_.research().find("min_answer_confidence")->as_number())
            throw UnsupportedReview("the reviewer did not support every claim of the answer", std::move(said));
        answer_ = draft;
        review_ = said;
        reason_ = "answered";
    }

    // ── records ─────────────────────────────────────────────────────────────
    Value receipt(const std::string& stop) const {
        // Counted from the log, which holds what every process of the run has spent.
        ai::RunSpend spent;
        spent.restore(log_->rows(), r_.record);
        return fields({{"fetches", spent.fetches.load()}, {"bytes_read", spent.bytes_read.load()}, {"judge_calls", spent.judge_calls.load()}, {"encoding_calls", spent.encoding_calls.load()},
                       {"encoding_chars", spent.encoding_chars.load()}, {"accepted_documents", collection_->pages().size()}, {"elapsed_seconds", elapsed_ + std::max(0.0, w_.clock() - started_)},
                       {"stop_reason", stop}, {"effective_config", r_.record}, {"judge", judge_identity()}});
    }
    Value harvest(const std::string& stop) const {
        Array documents, rows;
        for (const auto& page : collection_->pages()) documents.push_back(ai::document_record(*page));
        for (const auto* row : log_->rows()) rows.push_back(*row);
        auto out = fields({{"schema", retained_.empty() ? "chimera.harvest/1" : "chimera.harvest/2"}, {"goal", goal()}, {"documents", documents}, {"ledger", rows}, {"receipt", receipt(stop)},
                           {"graph", graph_ ? graph_->snapshot() : Value()}});
        if (auto evidence = request_.find("delegation")) out.set("delegation", *evidence);
        if (!retained_.empty()) out.set("retained_sources", retained_);
        return out;
    }
    Value result(const std::string& status, const std::string& reason, const std::string& stop, const Value& answer, const Value& review) const {
        const auto [engine, revision] = r_.search_identity();
        auto open = Value::array();
        if (answer.is_null()) open = sorted_ids();
        auto out = fields({{"schema", recall_ ? "chimera.research-result/3" : "chimera.research-result/2"}, {"status", status}, {"stop_reason", reason}, {"harvest", harvest(stop)}, {"questions", questions_},
                           {"rounds", rounds_}, {"unresolved", open}, {"answer", answer}, {"review", review}, {"planner", r_.models.planner.identity()}, {"analyst", r_.models.analyst.identity()},
                           {"reviewer", r_.models.reviewer.identity()}, {"search_provider", engine}, {"search_revision", revision}, {"search_calls", collection_->spend().search_calls.load()},
                           {"search_observations", history_->observations()}});
        if (recall_) out.set("retrieval", recall_->report());
        return record::read("ResearchResult", out);
    }
    Value partial() const { return result("partial", "rounds_exhausted", "frontier_empty", {}, {}); }
    Value session() const {
        auto state = collection_->state();
        const std::lock_guard guard(read_mu_);
        state.set("semantic_sources", sorted(read_));
        return state;
    }

    std::string keep_file(const std::string& name, const std::string& data, long long most, const std::string& setting) const {
        if (static_cast<long long>(data.size()) > most) throw JournalError("the saved place of the run is over " + setting);
        retained::save(journal_->directory() + "/" + name, data, journal_->compressed(), true);
        return sha256_hex(data);
    }

    void checkpoint() {
        const auto* policy = r_.section("continuation");
        if (!policy) return;
        const auto saved = record::text(record::read("ResearchCheckpoint", fields({{"schema", "ghimera.research-checkpoint/1"}, {"run_id", run_id_}, {"saved_at", w_.now()}, {"request", request_}, {"progress", partial()},
                                                                                   {"session", session()}, {"admitted_hosts", strings(hosts_.hosts())}, {"assessment", assessment_},
                                                                                   {"next_action", questions_.size() && complete(assessment_) ? "answer" : "plan"}})));
        const auto sha256 = keep_file("checkpoint.json", saved, policy->integer("max_checkpoint_bytes"), "continuation.max_checkpoint_bytes");
        if (!pause_at_ || static_cast<long long>(rounds_.size()) < pause_at_) return;
        throw Paused{record::read("CheckpointReceipt", fields({{"schema", "ghimera.checkpoint-receipt/1"}, {"run_id", run_id_}, {"sha256", sha256}, {"size_bytes", saved.size()}, {"completed_rounds", rounds_.size()}}))};
    }

    // What every saved place says about the round it is in.
    Value place(const char* schema) const {
        return fields({{"schema", schema}, {"run_id", run_id_}, {"saved_at", w_.now()}, {"request", request_}, {"progress", partial()}, {"session", session()}, {"admitted_hosts", strings(hosts_.hosts())},
                       {"round_number", number_}, {"current_plan", stage_ == Stage::plan || stage_ == Stage::start ? Value() : plan_}, {"assessment", assessment_}, {"assessment_context", context_},
                       {"discovered_urls", urls_}, {"collection_stop", stop_}, {"before_documents", sorted(before_documents_)}, {"before_answers", sorted(before_answers_)}, {"allow_retained_completion", may_answer_early_}});
    }
    void save_before_model(const std::string& phase, const Value& request, const std::string& input, const Value& identity) {
        const auto most = r_.section("research_recovery")->integer("max_snapshot_bytes");
        auto saved = place("ghimera.research-control-snapshot/1");
        saved.set("max_snapshot_bytes", most);
        saved.set("phase", phase);
        saved.set("model_request", request);
        saved.set("pending_model", fields({{"phase", phase}, {"model", identity}, {"input_sha256", sha256_hex(input)}, {"input_bytes", input.size()}}));
        if (phase == "review") saved.set("current_answer", proposed_);
        keep_file("research-control.json", record::canonical(record::read("ResearchControlSnapshot", saved)), most, "research_recovery.max_snapshot_bytes");
    }
    Value runtime() const {
        return record::read("SourceCompletionRuntime", fields({{"extractor_revision", w_.reader}, {"scorer_name", "shelf_embedding"}, {"scorer_cost", 1}, {"judge", judge_identity()}}));
    }
    void save_before_search(const Value& reservation) {
        const auto most = r_.section("research_recovery")->integer("max_snapshot_bytes");
        auto saved = place("ghimera.research-control-snapshot/2");
        saved.set("max_snapshot_bytes", most);
        saved.set("pending_query", reservation);
        saved.set("runtime_json", record::pack(record::text(runtime())));
        saved.set("quantum_start", stage_ == Stage::cited_by ? quantum_start_ : collection_->spend().fetches.load());
        keep_file("research-control.json", record::canonical(record::read("ResearchQueryControlSnapshot", saved)), most, "research_recovery.max_snapshot_bytes");
    }
    // After each page. The Python core keeps this record inside the store of operations; here it stands beside it.
    void save_place() {
        const auto* policy = r_.recovery("source_completion");
        std::string setting = "research_recovery.source_completion";
        for (const char* other : {"source_acquisition", "source_processing"})
            if (!policy) policy = r_.recovery(other), setting = std::string("research_recovery.") + other;
        const auto most = policy->integer("max_capsule_bytes");
        auto saved = place("ghimera.source-completion-control/1");
        const auto fetched = collection_->spend().fetches.load();
        for (const auto& [key, value] : std::initializer_list<json::Member>{{"max_capsule_bytes", most}, {"runtime", runtime()}, {"scope", scope_->json()}, {"leg", leg_}, {"quantum_start", quantum_start_},
                                                                            {"starting_fetches", fetched}, {"fetch_limit", std::max(1LL, left_of_round())}, {"collection_stop", "frontier_empty"}})
            saved.set(key, value);
        keep_file("source-control.json", record::canonical(record::read("SourceCompletionSnapshot", saved)), most, setting + ".max_capsule_bytes");
    }

    std::string failure() const {
        if (!collection_->failure().empty()) return brief(collection_->failure());
        const auto rows = log_->rows();
        for (size_t i = rows.size(); i-- > 0;)
            if (record::given(*rows[i], "refusal")) {
                const auto& row = *rows[i];
                return brief(row.str("refusal") + " at " + (row.str("url").empty() ? row.str("event") : row.str("url")) + ": " + (row.str("detail").empty() ? row.str("reason") : row.str("detail")));
            }
        return "failed without a recorded refusal row";
    }

    long long most_idle() const {
        const auto* most = r_.research().find("saturation_rounds");
        return most && !most->is_null() ? most->as_int() : 2;
    }

    Value finish() {
        if (!check_query_rows(r_.record, log_->rows()).empty()) throw JournalError("a search of the run has no outcome");
        const std::string stop = reason_ == "answered" ? "goal_satisfied" : reason_ == "failed" || reason_ == "saturated" ? reason_ : "frontier_empty";
        auto row = ai::step("stop", stop);
        if (stop == "failed") row.set("detail", failure());
        log_->append(std::move(row));
        const bool good = reason_ == "answered";
        auto whole = result(good ? "answered" : reason_ == "failed" ? "failed" : "partial", reason_, stop, good ? answer_ : Value(), review_);
        if (journal_) {
            Array documents, retained;
            const auto entry = [](const ai::KeptPage& page) { return fields({{"url", page.url}, {"sha256", page.sha256}, {"native_text_sha256", sha256_hex(page.text)}, {"raw_bytes", page.raw.size()}}); };
            for (const auto& page : collection_->pages()) documents.push_back(entry(*page));
            for (const auto& one : retained_) {
                auto more = entry(*kept_page(one));
                more.set("origin", *one.find("origin"));
                retained.push_back(more);
            }
            journal_->finish(*whole.find("harvest")->find("receipt"), std::move(documents), std::move(retained));
        }
        return whole;
    }

    const Recipe& r_;
    World& w_;
    Pages delegated_;
    Value request_;
    std::string run_id_;
    std::vector<std::string> languages_;
    double started_ = 0, elapsed_ = 0;

    std::unique_ptr<RunJournal> journal_;
    std::unique_ptr<ai::MemoryLog> memory_;
    std::unique_ptr<Again> again_;
    ai::StepLog* log_ = nullptr;
    long long since_ = 0, owed_ = 0;
    std::unique_ptr<SourceWork> work_;
    std::unique_ptr<ModelLog> models_;
    std::map<std::string, std::unique_ptr<AiModel>> clients_;
    std::map<std::string, ai::AiRole> roles_;
    std::optional<CopyIndex> copies_;
    std::optional<ai::EmbeddingClient> passages_, queries_;
    std::optional<ai::RunVectors> vectors_;
    struct Later : ai::PageScorer {  // counts into the collection it serves, so it is made after it
        std::unique_ptr<ai::PageScorer> scorer;
        std::vector<ai::PageLink> score(const ai::Question& q, const ai::KeptPage& p, ai::StepLog& l, ai::RunSpend& s) override { return scorer->score(q, p, l, s); }
    } scorer_;
    std::unique_ptr<ai::Collection> collection_;

    std::unique_ptr<graph::GraphSink> sink_;
    std::unique_ptr<graph::RunLog> proof_log_;
    std::unique_ptr<graph::ResearchGraph> graph_;
    std::optional<graph::SemanticStage> semantics_;
    std::optional<graph::IdentityStage> identity_;
    std::mutex mirrors_mu_;
    std::vector<std::unique_ptr<graph::RunLog>> mirrors_;
    std::unique_ptr<std::counting_semaphore<>> semantic_slots_;
    mutable std::mutex read_mu_;
    std::map<std::string, std::shared_ptr<std::mutex>> turns_;
    std::set<std::string> read_;  // pages whose names and relations were taken, by their place in the graph
    std::map<std::string, std::string> trace_;

    std::optional<corpus::RetainedReader> reader_;
    std::optional<corpus::RunReranking> rerank_;
    std::optional<corpus::Recall> recall_;
    Array retained_;  // pages of the store that stand in the graph
    mutable std::map<std::string, std::shared_ptr<const ai::KeptPage>> originals_;

    std::optional<Searcher> searcher_;
    SearchUse use_;
    std::unique_ptr<SearchHistory> history_;
    SourcePolicy hosts_;

    Stage stage_ = Stage::start;
    bool saved_stage_ = false;
    long long recalled_ = 0;  // planned questions that the store was asked in this round
    std::string reason_;
    Value questions_ = Value::array(), assessment_, plan_, asked_, answer_, review_, proposed_;
    Array rounds_, omitted_, truncated_, added_, added_omitted_;
    Array urls_;
    std::string stop_ = "frontier_empty", context_ = "post_collection", leg_ = "primary";
    std::set<std::string> before_documents_, before_answers_;
    size_t before_leads_ = 0;
    long long number_ = 1, quantum_start_ = 0, pause_at_ = 0, idle_ = 0;
    bool may_answer_early_ = true;
    std::optional<ai::Scope> scope_;
};

std::optional<Saved> saved_at(const Recipe& recipe, const std::string& run_id, const std::string& name, long long most) {
    if (!valid_run_id(run_id)) throw JournalError("this is no name of a run: " + run_id);
    const auto path = recipe.journal->directory + "/" + run_id + "/" + name;
    if (!retained::locate(path)) return std::nullopt;
    const auto data = retained::read(path, most);
    static const std::map<std::string, std::string> shapes{
        {"ghimera.research-checkpoint/1", "ResearchCheckpoint"}, {"ghimera.research-control-snapshot/1", "ResearchControlSnapshot"},
        {"ghimera.research-control-snapshot/2", "ResearchQueryControlSnapshot"}, {"ghimera.source-completion-control/1", "SourceCompletionSnapshot"}};
    auto raw = json::parse(data);
    const auto shape = shapes.find(raw.str("schema"));
    if (shape == shapes.end()) throw JournalError(path + " is no saved place of a run");
    Saved out{sha256_hex(data), record::read(shape->second, raw)};
    const auto& progress = *out.record.find("progress");
    const auto& harvest = *progress.find("harvest");
    const auto& models = recipe.models;
    const auto [engine, revision] = recipe.search_identity();
    if (out.record.str("run_id") != run_id || !(*harvest.find("receipt")->find("effective_config") == recipe.record)) throw JournalError("the saved place is of another run or recipe");
    if (!(*progress.find("planner") == models.planner.identity()) || !(*progress.find("analyst") == models.analyst.identity()) || !(*progress.find("reviewer") == models.reviewer.identity()) ||
        progress.str("search_provider") != engine || progress.str("search_revision") != revision)
        throw JournalError("the run was begun with other models or another search engine");
    out.rows = static_cast<long long>(harvest.find("ledger")->size());
    return out;
}

}  // namespace

std::optional<Saved> saved_checkpoint(const Recipe& recipe, const std::string& run_id) {
    const auto* policy = recipe.section("continuation");
    return policy ? saved_at(recipe, run_id, "checkpoint.json", policy->integer("max_checkpoint_bytes")) : std::nullopt;
}

std::optional<Saved> last_saved(const Recipe& recipe, const std::string& run_id) {
    auto last = saved_checkpoint(recipe, run_id);
    const auto later = [&](std::optional<Saved> other) { if (other && (!last || other->rows >= last->rows)) last = std::move(other); };
    if (const auto* policy = recipe.section("research_recovery")) {
        long long most = 0;
        for (const char* name : {"source_completion", "source_acquisition", "source_processing"})
            if (const auto* one = recipe.recovery(name); one && !most) most = one->integer("max_capsule_bytes");
        later(saved_at(recipe, run_id, "research-control.json", policy->integer("max_snapshot_bytes")));
        if (most) later(saved_at(recipe, run_id, "source-control.json", most));
    }
    return last;
}

ResearchRun::ResearchRun(const Recipe& recipe, World world) : recipe_(recipe), world_(std::move(world)) {}
ResearchRun::~ResearchRun() = default;

Value ResearchRun::run(const Value& request, const std::string& run_id, long long pause_after) {
    if (!valid_run_id(run_id)) throw JournalError("this is no name of a run: " + run_id);
    if (pause_after && !recipe_.section("continuation")) throw SpecError("a run is paused only with [continuation] in its recipe");
    Session session(recipe_, world_, read_request(recipe_, request), run_id);
    session.open();
    return session.drive(pause_after);
}

Value ResearchRun::begin_again(const Value& request, const std::string& run_id, long long pause_after) {
    if (pause_after && !recipe_.section("continuation")) throw SpecError("a run is paused only with [continuation] in its recipe");
    Session session(recipe_, world_, read_request(recipe_, request), run_id);
    session.reopen();
    return session.drive(pause_after);
}

Value ResearchRun::go_on(const Saved& from, const std::string& run_id, long long pause_after) {
    if (pause_after && !recipe_.section("continuation")) throw SpecError("a run is paused only with [continuation] in its recipe");
    Session session(recipe_, world_, *from.record.find("request"), run_id);
    session.reopen(from);
    return session.drive(pause_after);
}

}  // namespace ghn::research
