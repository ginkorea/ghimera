// A made-up world for whole research runs: two sites, a search engine and models that answer from what they are shown.
#pragma once
#include <atomic>
#include <filesystem>
#include <functional>
#include <map>
#include <mutex>
#include <sstream>
#include <string>
#include <vector>

#include "collect_fakes.hpp"
#include "fake_service.hpp"
#include "fetch.hpp"
#include "research_command.hpp"
#include "result_archive.hpp"
#include "url.hpp"
#include "util.hpp"

std::string temp_dir();

// [document_extraction] for what this program reads itself.
inline ghn::json::Value document_extraction() {
    return ghn::toml_to_json("schema = \"chimera.document-extraction/1\"\nworker_python = \"/unused\"\nwork_directory = \"/unused\"\nmax_input_bytes = 1000000\nmax_output_bytes = 1000000\nmax_diagnostic_bytes = 1000\n"
                             "max_text_chars = 100000\nmax_links = 100\nmax_workers = 1\ntimeout_seconds = 20.0\ncleanup_timeout_seconds = 1.0\nmax_pages = 10\nmax_archive_entries = 100\nmax_expanded_bytes = 1000000\nmax_compression_ratio = 100.0\ncpu_threads = 1\n"
                             "pdf_pipeline = \"native\"\nartifacts = []\ndo_ocr = false\ndo_table_structure = false\nlanguages = [\"en\", \"ja\"]\nlanguage_max_chars = 8000\nlanguage_min_chars = 10\nlanguage_min_confidence = 0.5\nlanguage_min_margin = 0.1\n");
}

struct ResearchDesk : ghn::Transport {
    using Value = ghn::json::Value;
    std::string dir;
    std::map<std::string, std::string> pages;
    std::map<std::string, ghn::Response> answers;  // for what is not simply a page
    std::vector<std::string> asked;
    std::vector<ghn::FetchRequest> requests;
    ghn::AttendedBrowser::Connect browser = {};
    std::mutex mu;
    FakeWire wire;
    bool refuses_answers = false;
    std::function<void(const std::string& task)> before = [](const std::string&) {};  // plan, verdict, assessment, answer, review, search, page
    std::string found_later = "lead";  // what only the second round's search finds
    std::atomic<double> clock = 1800000000.0;
    Value recipe;

    explicit ResearchDesk(std::string at = temp_dir()) : dir(std::move(at)) {
        pages["https://example.org/robots.txt"] = "User-agent: *\nDisallow: /private\n";
        page("start", "The harbour bureau spoke about new ports today.", "<a href='https://example.org/more'>more about the ports of the bureau</a>");
        page("more", "Ports are described by the bureau in this longer report about ports.");
        page("lead", "The lead said that the ports open in spring.");
        const auto all = ghn::json::parse(ghn::read_file(std::string(GHN_FIXTURES) + "/research_golden.json"));
        recipe = *all.find("runs")->as_array().at(0).find("recipe");
        const auto& other = *all.find("runs")->as_array().at(1).find("recipe");
        for (const char* key : {"continuation", "research_recovery", "source_work"}) recipe.set(key, *other.find(key));
        table("journal").set("directory", dir + "/runs");
        table("research").set("max_source_hosts", 4);
        std::filesystem::create_directories(dir + "/runs");
        std::filesystem::permissions(dir + "/runs", std::filesystem::perms::owner_all);
        std::filesystem::permissions(dir, std::filesystem::perms::owner_all);
        ghn::write_file_atomic(dir + "/decisions.toml", "schema = \"ghimera.decisions/1\"\n[[decision]]\nid = \"t\"\nsources = [\"web_news\"]\nhosts = [\"example.org\"]\ndecision = \"collect\"\nrobots = \"obey\"\n");
        ghn::write_file_atomic(dir + "/question.json", R"({"intent": "How did the harbour bureau describe new ports", "seeds": [], "languages": ["en"]})");
        wire.answer = [this](const FakeWire::Call& call) { return answer(call); };
    }

    Value& table(const std::string& name) {
        for (auto& [key, value] : recipe.members()) if (key == name) return value;
        throw std::runtime_error("the recipe has no " + name);
    }
    // A person may decide on a lost model call, as ghimera.research-recovery/3 allows.
    void table_recovery() {
        table("research_recovery") = ghn::ai::fields({{"schema", "ghimera.research-recovery/3"}, {"max_snapshot_bytes", 10000000}, {"clock_policy", "include_downtime"}, {"tail_policy", "acknowledged_model_return"},
                                                      {"model_reconciliation", ghn::ai::fields({{"schema", "ghimera.model-reconciliation-policy/1"}, {"max_decisions_per_run", 2}, {"max_decision_bytes", 65536}})}});
    }
    void page(const std::string& name, const std::string& text, const std::string& links = "") {
        std::string body;
        for (int i = 0; i < 6; ++i) body += "<p>" + text + "</p>";
        pages["https://example.org/" + name] = "<html lang='en'><head><title>Page " + name + "</title></head><body><article><h1>Page " + name + "</h1>" + body + links + "</article></body></html>";
    }
    ghn::Response get(const ghn::FetchRequest& request) override {
        const bool real = !request.url.ends_with("/robots.txt");
        if (real) before("page");
        std::lock_guard lock(mu);
        if (real) asked.push_back(request.url);
        requests.push_back(request);
        if (const auto own = answers.find(request.url); own != answers.end()) {
            auto r = own->second;
            r.url = r.final_url = request.url;
            return r;
        }
        ghn::Response r;
        const auto found = pages.find(request.url);
        r.status = found == pages.end() ? 404 : 200;
        r.body = found == pages.end() ? "" : found->second;
        r.headers["content-type"] = real ? "text/html; charset=utf-8" : "text/plain";
        r.url = r.final_url = request.url;
        return r;
    }
    std::string impersonation(const std::string&) const override { return "none"; }

    ghn::ServiceResponse answer(const FakeWire::Call& call) {
        using ghn::ai::fields;
        using ghn::json::Array;
        if (call.policy.endpoint.ends_with("/embeddings")) return vectors_for(call.request.body, call.policy.endpoint.find(":10/") != std::string::npos);
        const auto hit = [](const std::string& name) { return fields({{"url", "https://example.org/" + name}, {"title", "Page " + name}, {"content", "the bureau and its ports"}}); };
        if (call.policy.endpoint.ends_with("/search")) {
            before("search");
            return FakeWire::json(ghn::json::dump(fields({{"results", Array{hit(call.request.query.find("lead") == std::string::npos ? "start" : found_later)}}})));
        }
        const auto body = ghn::json::parse(call.request.body);
        const auto said = ghn::json::parse(body.find("messages")->as_array().back().str("content"));
        const auto task = said.str("task");
        before(task);
        const auto quoting = [&](const std::string& words) -> Array {
            for (const auto& window : said.find("evidence")->find("windows")->as_array())
                if (window.find("citation")->str("quote").find(words) != std::string::npos) return {*window.find("citation")};
            return {};
        };
        const auto bureau = quoting("bureau"), lead = quoting("lead said");
        const auto covered = [](const char* id, const Array& cites) { return fields({{"question_id", id}, {"status", cites.empty() ? "unresolved" : "answered"}, {"reason", "seen"}, {"citations", cites}}); };
        Value reply;
        if (task == "plan") {
            const bool first = said.find("questions")->size() == 0;
            reply = fields({{"questions", Array{fields({{"id", "q1"}, {"text", "What did the bureau say?"}}), fields({{"id", "q2"}, {"text", "When do they open?"}})}},
                            {"queries", Array{fields({{"text", first ? "harbour bureau ports" : "the lead on ports"}, {"question_ids", Array{first ? "q1" : "q2"}}, {"language", "en"}})}}});
        } else if (task == "verdict")
            reply = fields({{"decision", "accept"}, {"kind", "news"}, {"publisher", "unknown"}, {"language", "en"}, {"reason", "read"}, {"relevance", "direct"}, {"informs", Array{"q1"}}});
        else if (task == "assessment") reply = fields({{"coverage", Array{covered("q1", bureau), covered("q2", lead)}}});
        else if (task == "answer") {
            const auto claim = [](const char* text, const char* id, const Array& cites) { return fields({{"text", text}, {"question_ids", Array{id}}, {"citations", cites}}); };
            reply = fields({{"claims", Array{claim("The bureau spoke about new ports.", "q1", bureau), claim("The ports open in spring.", "q2", lead)}}, {"confidence", 0.9}});
        } else
            reply = fields({{"answer_digest", *said.find("answer_digest")}, {"intent_covered", !refuses_answers}, {"reason", "checked"},
                            {"claims", Array{fields({{"index", 0}, {"verdict", "supported"}, {"reason", "quoted"}}), fields({{"index", 1}, {"verdict", "supported"}, {"reason", "quoted"}})}}});
        return completed(body.str("model"), reply);
    }
    static ghn::ServiceResponse completed(const std::string& model, const Value& reply) {
        using ghn::ai::fields;
        return FakeWire::json(ghn::json::dump(fields({{"id", "x"}, {"model", model},
            {"choices", ghn::json::Array{fields({{"index", 0}, {"message", fields({{"role", "assistant"}, {"content", ghn::json::dump(reply)}})}, {"finish_reason", "stop"}})}},
            {"usage", fields({{"prompt_tokens", 10}, {"completion_tokens", 5}, {"total_tokens", 15}})}})));
    }

    ghn::research::CommandWorld world() {
        return {this, &wire, [this](double seconds) { clock += seconds; }, [this] { return clock.load(); }, browser};
    }
    ghn::research::JobOptions options() const { return {{dir + "/decisions.toml"}, {}, "web_news", "", "", false}; }
    std::string write_recipe() {
        ghn::write_file_atomic(dir + "/recipe.json", ghn::json::dump(recipe));
        return dir + "/recipe.json";
    }
};

// Whole jobs from their files, as the command runs them.
struct Jobs : ResearchDesk {
    using ResearchDesk::ResearchDesk;
    std::string said, complaint;
    std::vector<std::string> more;
    std::function<bool()> cancelled = {};

    Value job(const std::string& schema = "ghimera.collector-command/2", Value execution = ghn::ai::fields({{"schema", "ghimera.command-execution/1"}, {"operation", "run"}})) {
        auto out = ghn::ai::fields({{"schema", schema}, {"config_path", write_recipe()}, {"output_directory", dir + "/out"}, {"run_id", "r1"}, {"max_input_bytes", 1000000}, {"max_result_bytes", 50000000}});
        if (execution.is_null() || execution.str("operation") == "run") out.set("request_path", dir + "/question.json");
        if (!execution.is_null()) out.set("execution", execution);
        return out;
    }
    int run(const Value& job) {
        ghn::write_file_atomic(dir + "/job.json", ghn::json::dump(job));
        std::ostringstream out, err;
        std::vector<std::string> arguments{"--job", dir + "/job.json", "--max-job-bytes", "100000", "--decisions", dir + "/decisions.toml"};
        arguments.insert(arguments.end(), more.begin(), more.end());
        const int code = ghn::research::research_command(arguments, out, err, cancelled, world());
        said = out.str(), complaint = err.str();
        return code;
    }
    Value receipt() const { return ghn::json::parse(said); }
    ghn::research::Sealed sealed() const { return ghn::research::read_archive(dir + "/out", 50000000); }
    std::string word() const { return complaint.substr(0, complaint.find('\n')); }
};
