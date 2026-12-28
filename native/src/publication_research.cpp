#include "publication_research.hpp"

#include <algorithm>
#include <set>
#include <string_view>

#include "browser_records.hpp"
#include "corpus.hpp"
#include "delegated_evidence.hpp"
#include "private_store.hpp"
#include "record_json.hpp"
#include "record_shapes.hpp"
#include "research_check.hpp"
#include "research_records.hpp"
#include "result_archive.hpp"
#include "state.hpp"

namespace ghn::publication {
namespace fs = std::filesystem;
using ai::fields;
using json::Value;

namespace {
const Value& part(const Value& object, std::string_view field) {
    auto* result = object.find(field);
    require(result, "incomplete_research");
    return *result;
}

void check_material(const Value& doc, const Manifest& m) {
    require(!record::given(doc, "local_input") && !record::given(doc, "human_browser") &&
                !record::given(doc, "source_session") && !record::given(doc, "source_refresh") &&
                !record::given(doc, "challenge_use") && !record::given(part(doc, "verdict"), "model_call"),
            "private_source_context");
    if (const auto* images = doc.find("images")) {
        require(!images->size() || m.approval.media, "media_disclosure_denied");
        for (const auto& image : images->as_array())
            OriginalDisclosure{}.accept(record::unpack(image.str("raw")));
    }
    OriginalDisclosure{}.accept(record::unpack(doc.str("raw")));
    if (record::given(doc, "rendered")) {
        const auto& render = part(doc, "rendered");
        require(render.str("source_sha256") == doc.str("sha256") && render.str("source_url") == doc.str("url"),
                "render_mismatch");
        browser::check_render(render);
        OriginalDisclosure{}.accept(record::unpack(render.str("html")));
        for (const auto& resource : part(render, "resources").as_array()) {
            require(!record::given(resource, "source_session"), "private_source_context");
            if (record::given(resource, "transport"))
                require(!record::given(part(resource, "transport"), "proxy_endpoint"), "private_locator");
            OriginalDisclosure{}.accept(record::unpack(resource.str("body")));
        }
    }
    if (const auto* transport = doc.find("transport"))
        require(!record::given(*transport, "proxy_endpoint"), "private_locator");
    if (const auto* occurrences = doc.find("occurrences"))
        for (const auto& copy : occurrences->as_array())
            check_material(copy, m);
}

// The research receipt covers the complete private result. Only origin
// commitments and citable material belong in its public projection.
Value source_page(const Value& document) {
    auto page = document;
    auto clear_model = [](Value& item) {
        if (auto* reading = item.find("verdict")) reading->set("model_call", nullptr);
    };
    clear_model(page);
    if (auto* copies = page.find("occurrences"))
        for (auto& copy : copies->as_array())
            clear_model(copy);
    return page;
}

Value project(const Value& job, const Value& request, const Value& result, bool profile) {
    const auto& harvest = part(result, "harvest");
    auto documents = Value::array();
    for (const auto& doc : part(harvest, "documents").as_array())
        documents.push(source_page(doc));
    auto claims = Value::array();
    if (record::given(result, "answer")) claims = part(part(result, "answer"), "claims");
    auto coverage = Value::array();
    for (const auto& round : part(result, "rounds").as_array())
        if (record::given(round, "assessment"))
            coverage.push(
                fields({{"round", part(round, "number")}, {"coverage", part(part(round, "assessment"), "coverage")}}));
    auto out = fields({{"schema", "ghimera.research-evidence/1"},
                       {"run_id", job.str("run_id")},
                       {"profile", profile},
                       {"recipe_sha256", job.str("recipe_sha256")},
                       {"policy_sha256", job.str("policy_sha256")},
                       {"request_sha256", ai::content_digest_of(request)},
                       {"seal", part(job, "archive")},
                       {"goal", part(harvest, "goal")},
                       {"documents", std::move(documents)},
                       {"questions", part(result, "questions")},
                       {"assessments", std::move(coverage)},
                       {"claims", std::move(claims)},
                       {"status", result.str("status")},
                       {"stop_reason", result.str("stop_reason")}});
    if (const auto* held = harvest.find("retained_sources")) {
        auto saved = Value::array();
        for (const auto& record : held->as_array())
            saved.push(fields({{"document", part(record, "document")}, {"origin", part(record, "origin")}}));
        out.set("retained_sources", std::move(saved));
    }
    if (record::given(harvest, "delegation")) out.set("delegation", part(harvest, "delegation"));
    out.set("sha256", ai::content_digest_of(out));
    return out;
}

std::optional<Member> referenced_original(const Value& parcel, const Manifest& m) {
    if (!parcel.has("delegation")) return {};
    const auto& evidence = part(parcel, "delegation");
    const auto& request = part(evidence, "request");
    const auto* artifact = request.find("artifact");
    if (!artifact || !part(evidence, "records").size()) return {};
    for (auto key : {"deliver_original", "retain_original", "research_original"})
        require(part(*artifact, key).as_bool(), "container_denied");
    if (!artifact->has("sha256")) return {};
    const auto sha = artifact->str("sha256");
    require(digest(sha) && m.approval.media, "media_disclosure_denied");
    return Member{"original", "originals/" + sha, sha, artifact->integer("size", -1), {}, 0};
}

void check_assessments(const Value& parcel, const research::Pages& pages, Counts& counts) {
    std::set<std::string> questions;
    for (const auto& raw : part(parcel, "questions").as_array()) {
        const auto question = record::read("Question", raw);
        require(questions.insert(question.str("id")).second, "duplicate_question");
    }
    auto check = [&](const Value& statement) {
        for (const auto& citation : part(statement, "citations").as_array()) {
            require(std::any_of(pages.begin(), pages.end(),
                                [&](const auto& page) {
                                    return page->sha256 == citation.str("document_sha256") &&
                                           ai::citation_matches(citation, *page);
                                }),
                    "unverified_citation");
            ++counts.citations;
        }
    };
    long long previous = 0;
    for (const auto& round : part(parcel, "assessments").as_array()) {
        const auto& number = part(round, "round");
        require(round.size() == 2 && number.is_int() && number.as_int() > previous, "assessment_order");
        previous = number.as_int();
        std::set<std::string> covered;
        for (const auto& raw : part(round, "coverage").as_array()) {
            const auto statement = record::read("Coverage", raw);
            require(covered.insert(statement.str("question_id")).second, "coverage_mismatch");
            check(statement);
        }
        require(covered == questions, "coverage_mismatch");
    }
    const auto& claims = part(parcel, "claims").as_array();
    const bool answered = parcel.str("status") == "answered";
    const auto reason = parcel.str("stop_reason");
    require(answered == !claims.empty() && answered == (reason == "answered") &&
                (answered || reason == "rounds_exhausted" || reason == "failed" || reason == "saturated"),
            "answer_mismatch");
    std::set<std::string> about;
    for (const auto& raw : claims) {
        require(part(raw, "citations").size() > 0, "missing_citation");
        const auto claim = record::read("Claim", raw);
        for (const auto& id : part(claim, "question_ids").as_array())
            about.insert(id.as_string());
        check(claim);
    }
    require(!answered || about == questions, "answer_mismatch");
}

Counts inspect(const Manifest& m, Value parcel, const Locate& locate) {
    unique_fields(parcel);
    check_disclosure(parcel);
    auto proof = parcel.str("sha256");
    require(parcel.erase("sha256") && proof == ai::content_digest_of(parcel), "research_mismatch");
    const auto entries = 14u + parcel.has("retained_sources") + parcel.has("delegation");
    require(parcel.size() == entries && part(parcel, "profile").is_bool(), "research_fields");
    const auto seal = record::read("ArchiveReceipt", part(parcel, "seal"));
    require(parcel.str("schema") == m.format && parcel.str("run_id") == m.subject &&
                digest(parcel.str("recipe_sha256")) && digest(parcel.str("policy_sha256")) &&
                digest(parcel.str("request_sha256")) && seal.str("run_id") == m.subject &&
                seal.str("schema") == "chimera.research-archive/1" && digest(seal.str("result_sha256")) &&
                seal.integer("result_bytes") > 0 && seal.str("status") == parcel.str("status") &&
                seal.integer("documents") == static_cast<long long>(part(parcel, "documents").size()),
            "research_scope_mismatch");
    const auto approved = parcel.has("delegation")
                              ? part(part(parcel, "delegation"), "request").str("research_sha256")
                              : parcel.str(part(parcel, "profile").as_bool() ? "policy_sha256" : "recipe_sha256");
    require(m.revision == approved, "research_scope_mismatch");
    Counts counts;
    counts.records = 1;
    research::Pages direct;
    auto add = [&](const Value& raw, const Value* origin = nullptr) {
        auto doc = record::read("Document", raw);
        check_material(doc, m);
        if (origin) {
            const auto provenance = record::read("GraphRetainedOrigin", *origin);
            require(ai::record_digest(doc) == provenance.str("document_sha256"), "retained_source_mismatch");
        }
        corpus::read_original(doc);
        direct.push_back(std::make_shared<const ai::KeptPage>(ai::page_of(doc)));
    };
    for (const auto& doc : part(parcel, "documents").as_array())
        add(doc);
    if (const auto* saved = parcel.find("retained_sources"))
        for (const auto& member : saved->as_array()) {
            require(member.size() == 2, "research_fields");
            add(part(member, "document"), &part(member, "origin"));
        }
    auto pages = research::evidence_of(direct);
    counts.originals = pages.size();
    const auto goal = record::read("Goal", part(parcel, "goal"));
    const auto member = referenced_original(parcel, m);
    require(m.objects.size() == (member ? 2 : 1), "object_inventory_mismatch");
    require(parcel.has("delegation") == goal.has("delegation_sha256"), "delegation_mismatch");
    if (auto* evidence = parcel.find("delegation")) {
        auto intent = fields({{"intent", goal.str("text")},
                              {"seeds", part(goal, "seeds")},
                              {"languages", part(part(*evidence, "request"), "languages")}});
        require(evidence->str("sha256") == goal.str("delegation_sha256"), "delegation_mismatch");
        fs::path root;
        if (member) {
            require(m.objects.back() == *member, "reference_mismatch");
            auto file = locate(*member);
            OriginalDisclosure disclosure;
            require(file.filename() == member->sha256 &&
                        read_member(file, member->bytes, [&](auto block) { disclosure.accept(block); }) ==
                            member->sha256,
                    "reference_mismatch");
            root = file.parent_path();
            ++counts.originals;
        }
        for (const auto& [_, original] : part(*evidence, "originals").members())
            OriginalDisclosure{}.accept(record::unpack(original.as_string()));
        auto extra = delegation::verify(*evidence, m.subject, intent, root.c_str());
        counts.originals += part(*evidence, "originals").size();
        counts.relationships += part(*evidence, "relationships").size();
        pages.insert(pages.end(), extra.begin(), extra.end());
    }
    check_assessments(parcel, pages, counts);
    return counts;
}

// Delegation narrows max_pages_per_round by the provider calls already
// charged. Publish under the reviewed question and bind the effective recipe separately.
std::string revision(const Value& job, const Value& request, bool profile) {
    if (request.has("delegation")) return part(part(request, "delegation"), "request").str("research_sha256");
    return job.str(profile ? "policy_sha256" : "recipe_sha256");
}

std::string admission(const Value& job, const Value& request, const Manifest& grant) {
    return ai::content_digest_of(fields({{"run", job.str("run_id")},
                                         {"approval", grant.approval.sha256},
                                         {"policy", job.str("policy_sha256")},
                                         {"request", ai::content_digest_of(request)},
                                         {"revision", job.str("recipe_sha256")}}));
}
}  // namespace

Counts verify_research(const Manifest& m, const Locate& locate) {
    const auto& body = m.objects.front();
    require(body.name == m.subject + ".evidence.json.gz" && body.original_bytes > 0 && body.original_bytes <= max_line,
            "invalid_result");
    std::string text;
    auto compressed = read_gzip(locate(body), body.bytes, body.original_bytes, [&](auto block) { text.append(block); });
    require(compressed == body.sha256 && static_cast<long long>(text.size()) == body.original_bytes &&
                sha256_hex(text) == body.original_sha256,
            "research_mismatch");
    return inspect(m, json::parse(text), locate);
}

void verify_study_source(const Policy& policy, const Manifest& m, bool retiring) {
    policy.check_research(!retiring);
    const auto& id = m.subject;
    const auto& member = m.objects.front();
    const auto root = policy.research;
    require(identifier(id) && member.name == id + ".evidence.json.gz", "invalid_research");
    const auto archived = root / (id + ".retired");
    const auto live = root / (id + ".json");
    const bool retired = fs::is_regular_file(fs::symlink_status(archived));
    require(!retiring || retired, "awaiting_retirement");
    require(!retired || !fs::exists(fs::symlink_status(live)), "conflicting_jobs");
    const auto job = record::parse("CollectionJob", read_private_file(retired ? archived : live, max_line));
    const auto request = record::parse("ResearchRequest", read_private_file(root / (id + ".request"), max_line));
    require(job.str("run_id") == id &&
                (job.str("phase") == "completed" || (!retired && job.str("phase") == "handoff_pending")) &&
                read_private_file(root / (id + ".publication"), 64) == admission(job, request, m),
            "research_admission_conflict");
    const auto sealed = research::read_archive(root / (id + ".output"), max_line);
    require(sealed.receipt == part(job, "archive"), "research_mismatch");
    const auto& config = part(part(part(sealed.result, "harvest"), "receipt"), "effective_config");
    require(record::digest(config) == job.str("recipe_sha256"), "research_revision_mismatch");
    const bool profile = fs::is_regular_file(fs::symlink_status(root / (id + ".profile")));
    require(revision(job, request, profile) == m.revision, "research_revision_mismatch");
    // A complete bundle audit checks its relocated journal in Bundle::verify_research.
    if (retiring) {
        try {
            research::check_retained(id, request, sealed.result, part(config, "journal").str("directory"),
                                     policy.originals);
        } catch (const std::exception&) {
            throw Refusal("check_bindings_and_journal");
        }
    }
    const auto raw = record::text(project(job, request, sealed.result, profile));
    require(sha256_hex(raw) == member.original_sha256 && sha256_hex(gzip_deterministic(raw)) == member.sha256,
            "research_mismatch");
}

Research::Research(Policy p, const std::string& directory) : policy_(std::move(p)) {
    require(directory == policy_.research, "research_volume_mismatch");
    policy_.check_research();
    state_ = std::make_unique<State>(policy_.state);
    Ledger(*state_).check(policy_);
}
Research::~Research() = default;

fs::path Research::pin(const std::string& id) const {
    require(identifier(id), "invalid_research");
    return policy_.research / (id + ".publication");
}

void Research::reserve(const Value& job, const Value& request, bool profile) {
    auto id = job.str("run_id");
    if (auto reason = policy_.pressure("research"); !reason.empty()) throw Refusal(reason);
    auto grant = policy_.select("research", "research", id, revision(job, request, profile));
    if (!grant) return;
    policy_.check_storage();
    policy_.check_research();
    require(!Ledger(*state_).full(policy_.limits, grant->destination), "publication_backpressure");
    const auto proof = admission(job, request, *grant);
    if (!create_exclusive(pin(id), proof))
        require(read_private_file(pin(id), 64) == proof, "research_admission_conflict");
}

void Research::handoff(const Value& job, const Value& request, const Value& result) {
    const auto id = job.str("run_id");
    if (!fs::exists(fs::symlink_status(pin(id)))) return;
    const bool profile = fs::exists(policy_.research / (id + ".profile"));
    auto grant = policy_.select("research", "research", id, revision(job, request, profile));
    require(grant && read_private_file(pin(id), 64) == admission(job, request, *grant), "research_admission_conflict");
    policy_.check_storage();
    policy_.check_research();
    const auto& config = part(part(part(result, "harvest"), "receipt"), "effective_config");
    require(record::digest(config) == job.str("recipe_sha256"), "research_revision_mismatch");
    const auto journal = part(config, "journal").str("directory");
    research::check_retained(id, request, result, journal, policy_.originals);
    auto parcel = project(job, request, result, profile);
    auto text = record::text(parcel);
    require(text.size() <= max_line, "research_too_large");
    auto bytes = gzip_deterministic(text);
    auto& m = *grant;
    m.format = "ghimera.research-evidence/1";
    m.records = 1;
    m.objects.push_back({"result", id + ".evidence.json.gz", sha256_hex(bytes), static_cast<long long>(bytes.size()),
                         sha256_hex(text), static_cast<long long>(text.size())});
    if (auto member = referenced_original(parcel, m)) m.objects.push_back(*member);
    auto locate = policy_.local(m);
    inspect(m, std::move(parcel), locate);
    const auto path = locate(m.objects.front());
    if (!create_exclusive(path, bytes)) require(read_private_file(path, bytes.size()) == bytes, "research_conflict");
    state_->transaction([&] {
        auto key = Ledger(*state_).enqueue(m, policy_);
        auto prior = state_->control_get("publication-research", id);
        require(!prior || *prior == key, "research_conflict");
        if (!prior) state_->control_set("publication-research", id, key);
    });
}

bool Research::settled(const std::string& id) const {
    auto ticket = state_->control_get("publication-research", id);
    if (!ticket) return !fs::exists(fs::symlink_status(pin(id)));
    return Ledger(*state_).ticket(*ticket).status == "verified";
}
}  // namespace ghn::publication
