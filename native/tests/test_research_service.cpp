// Research questions through the service: POST /runs and what a person can do with a run, on a made-up world.
#include <chrono>
#include <thread>

#include "record_json.hpp"
#include "record_shapes.hpp"
#include "research_fakes.hpp"
#include "research.hpp"
#include "research_service.hpp"
#include "result_archive.hpp"
#include "strict.hpp"
#include "testing.hpp"

using namespace ghn;
using namespace ghn::research;
using ghn::ai::fields;

namespace {

struct Port : ResearchDesk {
    json::Value table = fields({{"schema", "ghimera.collection-service/1"}, {"max_jobs", 4}, {"max_active_jobs", 1}, {"max_manifest_bytes", 65536}, {"rounds_per_checkpoint", 1},
                                {"handoff_retry_seconds", 0.01}, {"max_handoff_attempts", 2}, {"shutdown_grace_seconds", 0.01}});
    std::unique_ptr<RunService> service;
    std::atomic<int> legs = 0;
    int status = 0;

    ~Port() { service.reset(); }  // before the world it works in
    void open() {
        service.reset();
        table.set("directory", dir + "/service");
        table.set("command", fields({{"schema", "ghimera.collector-command/2"}, {"config_path", write_toml()}, {"request_path", "/unused"}, {"output_directory", "/unused"}, {"run_id", "template"},
                                     {"max_input_bytes", 1000000}, {"max_result_bytes", 50000000}, {"execution", fields({{"schema", "ghimera.command-execution/1"}, {"operation", "run"}})}}));
        service = std::make_unique<RunService>(table, options(), [this](const json::Value& job, const std::string&, const std::function<bool()>& stopped) {
            ++legs;
            return run_job(job, options(), stopped, world());
        }, &wire);
    }
    // The service reads recipes as people write them.
    std::string write_toml() {
        write_file_atomic(dir + "/recipe.toml", toml_tables(recipe));
        return dir + "/recipe.toml";
    }
    json::Value ask(const std::string& method, const std::string& target, const json::Value& body = {}) {
        const auto reply = service->answer({method, target, body.is_null() ? "" : json::dump(body)});
        if (!reply) return {};
        status = reply->status;
        return json::parse(reply->body);
    }
    std::string submit(const std::string& intent = "How did the harbour bureau describe new ports") {
        const auto job = ask("POST", "/runs", fields({{"intent", intent}, {"languages", json::Array{"en"}}}));
        CHECK_EQ(status, 202);
        return job.str("run_id");
    }
    json::Value reach(const std::string& id, const std::string& phase) {
        json::Value job;
        for (int i = 0; i < 1000; ++i) {
            job = ask("GET", "/runs/" + id);
            if (job.str("phase") == phase) return job;
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        CHECK_EQ(job.str("phase") + " " + job.str("failure") + " " + job.str("recovery_hold"), phase);
        return job;
    }
    static std::string toml_value(const json::Value& value) {
        if (value.is_object()) {
            std::string out;
            for (const auto& [key, one] : value.members()) if (!one.is_null()) out += (out.empty() ? "" : ", ") + key + " = " + toml_value(one);
            return "{" + out + "}";
        }
        if (!value.is_array()) return value.is_string() ? json::quote(value.as_string()) : json::dump(value);
        std::string out;
        for (const auto& one : value.as_array()) out += (out.empty() ? "" : ", ") + toml_value(one);
        return "[" + out + "]";
    }
    static std::string toml_tables(const json::Value& recipe) {
        std::string out;
        for (const auto& [key, value] : recipe.members()) if (!value.is_null()) out += key + " = " + toml_value(value) + "\n";
        return out;
    }
};

json::Value recovery(const char* number, const char* on_restart) { return fields({{"schema", std::string("ghimera.service-recovery/") + number}, {"on_restart", on_restart}, {"max_adoption_attempts", 1}}); }

}  // namespace

TEST(a_question_sent_to_the_service_is_run_round_by_round_and_its_result_sealed) {
    Port p;
    p.open();
    const auto id = p.submit();
    const auto job = p.reach(id, "completed");
    const auto report = p.ask("GET", "/runs/" + id + "/coverage");
    CHECK_EQ(report.str("schema"), "ghimera.coverage/1");
    CHECK(report.find("stages")->integer("extracted") > 0);
    CHECK(ghn::json::dump(report).find("example.org") == std::string::npos);
    CHECK_EQ(job.find("archive")->str("status"), "answered");
    CHECK_EQ(job.find("checkpoint")->integer("completed_rounds"), 2);
    CHECK_EQ(p.legs.load(), 3);  // two rounds, and the answer
    CHECK_EQ(job.integer("handoff_attempts"), 1);
    CHECK_EQ(read_archive(p.dir + "/service/" + id + ".output", 50000000).receipt.str("run_id"), id);
    p.ask("POST", "/runs/" + id + "/cancel");
    CHECK_EQ(p.status, 409);
    p.ask("GET", "/runs/unknown");
    CHECK_EQ(p.status, 409);
    p.ask("POST", "/runs", fields({{"intent", " "}}));
    CHECK_EQ(p.status, 409);
    p.ask("DELETE", "/runs/" + id);
    CHECK_EQ(p.status, 404);
    CHECK(!p.service->answer({"GET", "/v1/metrics", ""}));
    const auto health = p.service->health();
    CHECK_EQ(health.find("states")->integer("completed"), 1);
    CHECK_EQ(health.integer("retained_archive_bytes"), job.find("archive")->integer("result_bytes"));

    p.open();  // the next process knows it
    CHECK(p.ask("GET", "/runs/" + id) == job);
    for (int i = 0; i < 3; ++i) p.submit();
    p.ask("POST", "/runs", fields({{"intent", "one too many"}}));
    CHECK_EQ(p.status, 409);
}

TEST(a_run_in_the_service_pauses_resumes_and_is_cancelled) {
    std::string id;
    std::atomic<bool> wait = true;
    Port p;
    p.before = [&](const std::string& what) {
        while (wait) std::this_thread::sleep_for(std::chrono::milliseconds(1));
        if (what == "assessment" && p.legs == 1) {
            const auto reply = p.service->answer({"POST", "/runs/" + id + "/pause", ""});
            CHECK(reply && reply->status == 202);
        }
    };
    p.open();
    id = p.submit();
    const auto behind = p.submit();
    CHECK_EQ(p.ask("POST", "/runs/" + behind + "/cancel").str("phase"), "cancelled");
    wait = false;
    p.reach(id, "paused");
    CHECK_EQ(p.legs.load(), 1);
    p.ask("POST", "/runs/" + id + "/resume");
    CHECK_EQ(p.status, 202);
    p.reach(id, "completed");

    wait = true;
    const auto other = p.submit();
    p.reach(other, "running");
    std::thread cancelling([&] { CHECK_EQ(json::parse(p.service->answer({"POST", "/runs/" + other + "/cancel", ""})->body).str("phase"), "cancelled"); });
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    wait = false;
    cancelling.join();
    CHECK_EQ(p.reach(other, "cancelled").str("failure"), "");
    CHECK(!std::filesystem::exists(p.dir + "/service/" + other + ".output/receipt.json"));
}

TEST(a_run_cut_off_with_the_service_is_held_until_a_person_lets_it_go_on) {
    Port p;
    p.table.set("schema", "ghimera.collection-service/2");
    p.table.set("recovery", recovery("1", "hold"));
    std::atomic<bool> there = false, cut = true;
    p.before = [&](const std::string& what) {
        if (what == "answer" && cut) { there = true; std::this_thread::sleep_for(std::chrono::milliseconds(200)); }
    };
    p.open();
    const auto id = p.submit();
    while (!there) std::this_thread::sleep_for(std::chrono::milliseconds(1));
    p.open();  // stops the first one, and starts again
    cut = false;
    auto job = p.reach(id, "held");
    CHECK_EQ(job.str("failure") + " " + job.str("recovery_hold"), "interrupted manual_required");
    CHECK_EQ(job.str("schema"), "ghimera.collection-job/2");
    p.ask("POST", "/runs/" + id + "/resume");
    CHECK_EQ(p.status, 409);
    const auto pages = p.asked.size();
    CHECK_EQ(p.ask("POST", "/runs/" + id + "/recover").str("phase"), "recovering");
    CHECK_EQ(p.status, 202);
    job = p.reach(id, "completed");
    CHECK_EQ(job.integer("adoption_attempts"), 1);
    CHECK_EQ(job.find("archive")->str("status"), "answered");
    CHECK_EQ(p.asked.size(), pages);
}

TEST(a_run_cut_off_with_the_service_goes_on_by_itself_while_attempts_and_settings_allow) {
    Port p;
    p.table.set("schema", "ghimera.collection-service/2");
    p.table.set("recovery", recovery("1", "adopt_acknowledged"));
    std::atomic<bool> there = false, cut = true;
    p.before = [&](const std::string& what) { if (what == "answer" && cut) { there = true; std::this_thread::sleep_for(std::chrono::milliseconds(200)); } };
    p.open();
    const auto id = p.submit();
    while (!there) std::this_thread::sleep_for(std::chrono::milliseconds(1));
    p.service.reset();
    const auto file = p.dir + "/service/" + id + ".json";
    const auto held = read_file(file);

    auto spent = json::parse(held);  // as if an attempt was used up already
    spent.set("adoption_attempts", 1);
    spent.set("snapshot_sha256", std::string(64, 'a'));
    write_file_atomic(file, record::text(record::read("CollectionJob", spent)), 0600);
    cut = false;
    p.open();
    CHECK_EQ(p.ask("GET", "/runs/" + id).str("recovery_hold"), "attempts_exhausted");

    p.service.reset();
    write_file_atomic(file, held, 0600);
    const auto recipe = p.recipe;
    p.recipe.set("max_links_per_page", 3);
    p.open();
    CHECK_EQ(p.ask("GET", "/runs/" + id).str("recovery_hold"), "recipe_changed");

    p.service.reset();
    write_file_atomic(file, held, 0600);
    p.recipe = recipe;
    p.open();
    CHECK_EQ(p.reach(id, "completed").integer("adoption_attempts"), 1);
}

TEST(a_model_call_nobody_knows_the_end_of_is_decided_through_the_service) {
    Port p;
    p.table.set("schema", "ghimera.collection-service/2");
    auto policy = recovery("3", "adopt_acknowledged");
    policy.set("model_reconciliation", "caller_only");
    p.table.set("recovery", policy);
    p.table_recovery();
    std::atomic<bool> cut = true;
    p.before = [&](const std::string& what) { if (what == "answer" && cut) throw Interrupted("the power went"); };
    p.open();
    const auto id = p.submit();
    p.reach(id, "held");
    cut = false;
    p.open();
    CHECK_EQ(p.reach(id, "held").str("recovery_hold"), "not_admissible");
    const auto recipe = Recipe::read(p.recipe);
    const auto saved = last_saved(recipe, id)->sha256;
    p.ask("POST", "/runs/" + id + "/observe-model-unknown", fields({{"schema", "ghimera.model-observation-request/1"}, {"snapshot_sha256", std::string(64, 'b')}}));
    CHECK_EQ(p.status, 409);
    const auto observed = p.ask("POST", "/runs/" + id + "/observe-model-unknown", fields({{"schema", "ghimera.model-observation-request/1"}, {"snapshot_sha256", saved}}));
    CHECK_EQ(p.status, 200);
    CHECK_EQ(observed.str("outcome"), "unknown");
    CHECK_EQ(p.ask("GET", "/runs/" + id + "/model-attempts").size(), size_t{0});
    const auto attempt = p.ask("POST", "/runs/" + id + "/reconcile-model", fields({{"schema", "ghimera.model-reconciliation/1"}, {"action", "abandon_and_authorize_new_attempt"}, {"operation_id", "op-1"},
                                                                                   {"caller", "the operator"}, {"reason", "the power went"}, {"observed", observed}, {"observed_sha256", record::digest(observed)}}));
    CHECK_EQ(p.status, 200);
    CHECK(p.ask("GET", "/runs/" + id + "/model-attempts").as_array().at(0) == attempt);
    CHECK_EQ(p.ask("GET", "/runs/" + id).str("schema"), "ghimera.collection-job/4");
    auto other = attempt;
    other.set("judge_reservation", 999);
    p.ask("POST", "/runs/" + id + "/recover", other);
    CHECK_EQ(p.status, 409);
    CHECK_EQ(p.ask("POST", "/runs/" + id + "/recover", attempt).str("recovery_hold"), "");
    CHECK_EQ(p.status, 202);
    CHECK_EQ(p.reach(id, "completed").find("archive")->str("status"), "answered");
}

TEST(a_finished_run_goes_into_the_store_and_the_queue_and_only_that_is_tried_again) {
    Port p;
    const auto all = json::parse(read_file(std::string(GHN_FIXTURES) + "/research_golden.json"));
    auto store = *all.find("runs")->as_array().at(2).find("store")->find("config");
    store.set("directory", p.dir + "/store");
    store.erase("encoding_recovery");
    corpus::Corpus(corpus::read_corpus_config(store), true);
    const auto queue = json::parse(R"({"schema":"ghimera.delivery-outbox/1","directory":"DIR/queue","target":{"schema":"ghimera.delivery-target/1","id":"far","revision":"1"},"max_items":10,"max_item_bytes":10000000,
        "max_total_item_bytes":100000000,"max_ack_bytes":4096,"max_attempt_records":100,"max_attempts":3,"max_claims_per_dispatch":5,"dispatch_concurrency":1,"delivery_timeout_seconds":5.0,"claim_seconds":60.0,
        "retry_delay_seconds":1.0,"database_timeout_seconds":5.0})");
    auto outbox = queue;
    outbox.set("directory", p.dir + "/queue");
    DeliveryOutbox(read_outbox(outbox, "outbox"), true);
    p.table.set("corpus", store);
    p.table.set("outbox", outbox);
    std::atomic<bool> down = true;
    const auto usual = p.wire.answer;
    p.wire.answer = [&](const FakeWire::Call& call) { return down && call.policy.endpoint.find(":10/") != std::string::npos ? FakeWire::json("", 503) : usual(call); };
    p.open();
    const auto id = p.submit();
    json::Value job;
    for (int i = 0; i < 1000 && !(job.is_object() && job.integer("handoff_attempts") == 2 && job.str("failure") == "handoff_failed"); ++i) job = p.ask("GET", "/runs/" + id), std::this_thread::sleep_for(std::chrono::milliseconds(10));
    CHECK_EQ(job.str("phase") + " " + job.str("failure"), "handoff_pending handoff_failed");
    const auto pages = p.asked.size();
    down = false;
    p.ask("POST", "/runs/" + id + "/resume");
    CHECK_EQ(p.status, 202);
    job = p.reach(id, "completed");
    CHECK_EQ(p.asked.size(), pages);
    CHECK_EQ(job.find("corpus")->integer("added_documents"), 3);
    DeliveryOutbox held(read_outbox(outbox, "outbox"));
    CHECK_EQ(held.state(job.str("delivery_id")).status, "pending");
    CHECK(held.result(job.str("delivery_id")).starts_with("{\"schema\":\"ghimera.persistent-collection/1\",\"result\":{"));
    const auto found = p.ask("POST", "/corpus/query", fields({{"text", "new ports of the bureau"}, {"top_k", 2}}));
    CHECK_EQ(p.status, 200);
    CHECK_EQ(found.str("schema"), "ghimera.corpus-query/1");
    CHECK(found.find("hits")->size() > 0);
}

TEST(a_caller_of_the_service_names_no_files_of_this_machine) {
    Port p;
    const auto own = temp_dir();
    p.recipe.set("local_inputs", fields({{"schema", "ghimera.local-inputs/1"}, {"allowed_roots", json::Array{own}}, {"max_input_bytes", 100000}}));
    p.recipe.set("document_extraction", document_extraction());
    p.open();
    const auto said = p.ask("POST", "/runs", fields({{"intent", "What do my notes say?"}, {"local_documents", json::Array{fields({{"path", own + "/notes.pdf"}, {"sha256", std::string(64, 'a')}, {"content_type", "application/pdf"}})}}}));
    CHECK_EQ(p.status, 409);
    CHECK_EQ(p.service->health().find("states")->integer("queued") + p.legs.load(), 0);
}

TEST(settings_of_the_research_service_that_do_not_fit_are_refused) {
    const auto refused = [](const std::function<void(Port&)>& change, const std::string& why) {
        Port p;
        change(p);
        try { p.open(); CHECK_EQ("accepted", why); }
        catch (const SpecError& e) { if (std::string(e.what()).find(why) == std::string::npos) CHECK_EQ(std::string(e.what()), why); }
    };
    refused([](Port& p) { p.table.set("recovery", recovery("1", "hold")); }, "ghimera.collection-service/2");
    refused([](Port& p) { p.table.set("max_active_jobs", 9); }, "max_active_jobs");
    refused([](Port& p) { p.recipe.erase("continuation"); }, "[continuation]");
    refused([](Port& p) { p.table.set("schema", "ghimera.collection-service/2"), p.table.set("recovery", recovery("2", "hold")); }, "needs boundary = \"source_completion\"");
    refused([](Port& p) {
        auto policy = recovery("7", "hold");
        policy.set("boundary", "source_processing");
        p.table.set("schema", "ghimera.collection-service/2"), p.table.set("recovery", policy);
    }, "has no source_processing");
}

TEST(profile_research_admission_is_bounded_and_replayable_after_restart) {
    Port p;
    p.open();
    auto catalog = profiles::compile(profiles::read(std::string(GHN_FIXTURES) + "/../../../examples/profiles.toml"));
    auto plan = catalog.plans.at("investigate");
    auto wider = plan;
    wider.limits.set("max_questions", 10);
    CHECK_THROWS(p.service->preview(wider));
    wider = plan;
    wider.research.find("request")->set("seeds", json::Array{"https://example.org:8080/start"});
    CHECK_THROWS(p.service->preview(wider));
    const auto fingerprint = p.service->preview(plan);
    CHECK_EQ(fingerprint.size(), 64U);
    const auto job = p.service->submit_profile(plan, "event");
    const auto id = job.str("run_id");
    const auto snapshot = json::parse(read_file(p.dir + "/service/" + id + ".profile"));
    CHECK_EQ(snapshot.find("research")->str("source_policy"), "configured_only");
    CHECK_EQ(snapshot.find("research")->integer("max_pages_per_round"), 3);
    CHECK(snapshot.find("extraction")->find("profiles")->as_array().front().has("comments"));
    p.reach(id, "completed");
    CHECK(p.service->contains_origin(id, "https://example.org"));
    CHECK(!p.service->contains_origin(id, "https://other.test"));
    const auto legs = p.legs.load();
    CHECK(!p.service->retire(id, false).find("applied")->as_bool());
    CHECK_EQ(p.service->health().integer("jobs"), 1);
    CHECK(p.service->retire(id, true).find("applied")->as_bool());
    CHECK_EQ(p.service->health().integer("jobs"), 0);
    CHECK(p.service->contains_origin(id, "https://example.org"));
    p.open();
    CHECK_EQ(p.service->health().integer("retired"), 1);
    CHECK_EQ(p.service->submit_profile(plan, "event").str("phase"), "completed");
    CHECK_EQ(p.legs.load(), legs);
    const auto decisions = p.dir + "/decisions.toml";
    write_file_atomic(decisions, read_file(decisions) + "# revised policy\n");
    CHECK_THROWS(p.service->submit_profile(plan, "new-event", fingerprint));
    plan.research.find("request")->set("intent", "Another question");
    CHECK_THROWS(p.service->submit_profile(plan, "event"));
    p.ResearchDesk::table("research").set("source_policy", "configured_only");
    p.ResearchDesk::table("research").set("allowed_hosts", json::Array{"other.test"});
    p.open();
    CHECK_THROWS(p.service->preview(plan));
}
