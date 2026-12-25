#include <algorithm>
#include <set>

#include "ai_client.hpp"
#include "ai_role.hpp"
#include "ai_texts.hpp"
#include "fake_service.hpp"
#include "record_json.hpp"
#include "reply_rules.hpp"
#include "reply_shape.hpp"
#include "testing.hpp"

using namespace ghn;
using namespace ghn::ai;

namespace {

const std::string kSource = std::string(GHN_FIXTURES) + "/../../../src/ghimera/";

// Calls the Python core made and what came of them (tools/make_ai_golden.py).
const json::Value& golden() {
    static const auto all = json::parse(read_file(std::string(GHN_FIXTURES) + "/ai_golden.json"));
    return all;
}

KeptPage page_of(const json::Value& given) {
    KeptPage page;
    page.url = given.str("url");
    page.raw = given.str("raw");
    page.sha256 = sha256_hex(page.raw);
    page.title = given.str("title");
    page.language = given.str("language");
    page.text = given.str("text");
    page.images = given.find("images")->as_array();
    return page;
}

struct Pages {
    std::vector<KeptPage> kept;
    std::vector<const KeptPage*> all;
    explicit Pages(const json::Value& list) {
        for (const auto& one : list.as_array()) kept.push_back(page_of(one));
        for (const auto& one : kept) all.push_back(&one);
    }
};

json::Value service_table(const json::Value& changes = json::Value::object()) {
    auto raw = golden().find("services")->as_array()[0];
    for (const auto& [name, value] : changes.members()) value.is_null() ? (void)raw.erase(name) : (void)raw.set(name, value);
    return raw;
}

std::string completion(const std::string& content, const std::string& model = "fixture-model", const std::string& finish = "stop") {
    return json::dump(fields({{"id", "x"}, {"model", model},
                              {"choices", json::Array{fields({{"index", 0}, {"message", fields({{"role", "assistant"}, {"content", content}})}, {"finish_reason", finish}})}},
                              {"usage", fields({{"prompt_tokens", 7}, {"completion_tokens", 5}, {"total_tokens", 12}})}}));
}

std::string timeless(json::Value record) {
    record.find("model_call")->set("latency_seconds", 0.0);
    // The reply's size and digest are the fake server's own, so the digests of both sides are made alike.
    return record_json(record);
}

std::string reason_of(const AiCallError& e) {
    const auto* failure = e.evidence.find("output_contract_failure");
    return failure ? failure->str("reason") : "";
}

template <class Call>
AiCallError failure_of(Call&& call) {
    try { call(); } catch (const AiCallError& e) { return e; }
    ++ghn_test::failures();
    return {"nothing was refused", "", {}};
}

// The joined string literals of a Python file, as its own parser would join them.
std::set<std::string> python_strings(const std::string& code) {
    std::set<std::string> out;
    std::string joined;
    bool open = false;
    for (size_t i = 0; i < code.size();) {
        const char c = code[i];
        if (c == '#') { while (i < code.size() && code[i] != '\n') ++i; continue; }
        if (c == ' ' || c == '\n') { ++i; continue; }
        if (c != '"' && c != '\'') {
            if (open) out.insert(joined);
            open = false;
            joined.clear();
            ++i;
            continue;
        }
        const bool triple = code.compare(i, 3, std::string(3, c)) == 0;
        i += triple ? 3 : 1;
        while (triple ? code.compare(i, 3, std::string(3, c)) != 0 : code[i] != c) {
            if (code[i] == '\\') {
                const char next = code[++i];
                if (next == 'n') joined += '\n';
                else if (next != '\n') joined += next;
            } else joined += code[i];
            ++i;
        }
        i += triple ? 3 : 1;
        open = true;
    }
    return out;
}

}  // namespace

TEST(instruction_texts_and_reply_shapes_are_the_python_cores_own) {
    for (const auto& [name, digest] : ai_text_sources())
        if (sha256_hex(read_file(kSource + name)) != digest) {
            ++ghn_test::failures();
            std::cerr << "  " << name << " changed: run native/tools/make_ai_texts.py\n";
        }
    const auto written = python_strings(read_file(kSource + "model_client.py"));
    CHECK_EQ(ai_texts().size(), size_t{38});
    CHECK_EQ(reply_schemas().size(), size_t{18});
    for (const auto& text : ai_texts()) {
        CHECK_EQ(sha256_hex(std::string(text.text)), std::string(text.sha256));
        // The two quote reviews are made from another text there, by the same replacements.
        const std::string name = text.name;
        if (name == "native_quote_review") CHECK(starts_with(std::string(text.text), replace_all(std::string(ai_text("independent_review")), "semantic-review/5 with", "semantic-review/6 with")));
        else if (name == "compact_quote_review") CHECK_EQ(replace_all(std::string(ai_text("native_quote_review")), "native_quote_templates", "native_quote_choices"), std::string(text.text));
        else CHECK(written.contains(std::string(text.text)));
    }
    for (const auto& schema : reply_schemas()) {
        CHECK_EQ(sha256_hex(std::string(schema.text)), std::string(schema.sha256));
        CHECK_EQ(json::dump(reply_schema(schema.name), {.space_after_separator = true}), std::string(schema.text));
    }
    CHECK_THROWS(ai_text("nothing"));
}

TEST(numbers_in_records_are_written_as_pydantic_writes_them) {
    const std::pair<double, const char*> cases[] = {{1, "1.0"}, {1e16, "1e+16"}, {1e15, "1000000000000000.0"}, {1e-5, "0.00001"}, {-1.5e-5, "-0.000015"},
                                                    {1e-6, "1e-6"}, {1.5e-7, "1.5e-7"}, {0.0001, "0.0001"}, {-0.0, "-0.0"}, {5e-324, "5e-324"}, {1e-10, "1e-10"}};
    for (const auto& [value, text] : cases) CHECK_EQ(record_json(value), std::string(text));
    CHECK_EQ(record_json(fields({{"b", "a\x01\n海"}, {"a", json::Array{true, {}, 2}}})), std::string("{\"b\":\"a\\u0001\\n海\",\"a\":[true,null,2]}"));
}

TEST(every_kind_of_ai_call_is_the_call_the_python_core_makes) {
    const auto& all = golden();
    const Pages pages(*all.find("pages")), bureau(json::Array{*all.find("semantic_page")});
    const auto intent = all.str("intent");
    size_t seen = 0;
    for (const auto& one : all.find("cases")->as_array()) {
        const auto name = one.str("name"), kind = one.str("call");
        FakeWire wire;
        wire.answer = [&](const auto&) {
            // Written as Python's json.dumps writes it, since the record holds the reply's digest.
            auto reply = json::parse(completion(""));
            reply.find("choices")->as_array()[0].find("message")->set("content", json::dump(*one.find("reply"), {.space_after_separator = true}));
            return FakeWire::json(json::dump(reply, {.space_after_separator = true}));
        };
        ModelClient client(read_model_service(all.find("services")->as_array()[static_cast<size_t>(one.integer("service"))], "models.judge"), wire);
        AiRole role(client.service(), client);
        AiRole::Subject subject{intent, *all.find("questions"), pages.all};
        json::Value result;
        if (kind == "plan") {
            AiRole::Planning planning;
            subject.pages.resize(2);
            planning.max_questions = 4, planning.max_queries = 6, planning.max_query_chars = 200;
            if (const auto* languages = one.find("languages")) {
                for (const auto& language : languages->as_array()) planning.languages.push_back(language.as_string());
                planning.readings = *one.find("readings");
            }
            result = role.plan(subject, planning);
        } else if (kind == "assess") result = role.assess(subject);
        else if (kind == "answer") result = role.answer(subject, *one.find("assessment"));
        else if (kind == "review") {
            CHECK_EQ(content_digest_of(*one.find("answer")), one.str("answer_digest"));
            result = role.review(subject, *one.find("answer"));
        } else if (kind == "grade") result = role.grade(intent, pages.all).json();
        else if (kind == "judge") {
            const auto asked = one.find("asks")->as_bool() ? *all.find("questions") : json::Value(json::Array{});
            result = role.judge(intent, pages.kept[static_cast<size_t>(one.integer("page"))], one.find("second_look")->as_bool(), asked).json();
        } else if (kind == "judge_passages") {
            result = role.judge_passages(intent, *all.find("passages"), one.str("judgment"), false, *all.find("questions")).json();
        } else {
            auto rules = client.service().context;
            rules.max_documents = rules.max_windows_per_document = 1;
            const Chars text(bureau.kept[0].text);
            PromptInput prompt{one.str("task"), intent, select_context(rules, intent, bureau.all, {page_citation(bureau.kept[0], text, 0, text.size())})};
            prompt.more = *one.find("more");
            prompt.more.set("semantic_recipe", all.find("recipes")->as_array()[static_cast<size_t>(one.integer("recipe"))]);
            std::optional<json::Value> schema;
            if (const auto* selection = prompt.get("semantic_review_selection")) {
                const auto profile = prompt.get("semantic_recipe")->find("verification")->str("prompt_profile");
                std::vector<std::string> quotes;
                for (const auto* list : {"native_quote_templates", "native_quote_choices"})
                    if (const auto* found = prompt.get(list)) for (const auto& quote : found->as_array()) quotes.push_back(quote.str("quote_id"));
                schema = review_part_schema(reply_schema(one.str("type")), *selection, 3,
                                            profile.empty() || profile == "assigned_role_checks" ? nullptr : all.find("proposal"), quotes);
                CHECK_EQ(sha256_hex(json::dump(*schema, {.space_after_separator = true})), one.str("schema_sha256"));
            }
            result = role.invoke(prompt, one.str("type"), schema ? &*schema : nullptr);
        }
        const auto request = json::parse(wire.calls.at(0).request.body);
        const auto& messages = request.find("messages")->as_array();
        const auto before = ghn_test::failures();
        CHECK_EQ(sha256_hex(messages[0].str("content")), one.str("system_sha256"));
        CHECK_EQ(sha256_hex(messages[1].str("content")), one.str("packet_sha256"));
        CHECK_EQ(sha256_hex(wire.calls[0].request.body), one.str("request_sha256"));
        CHECK_EQ(sha256_hex(timeless(result)), one.str("result_sha256"));
        if (ghn_test::failures() != before) std::cerr << "  in " << name << "\n" << (getenv("GHN_SHOW") ? messages[0].str("content") + "\n" + messages[1].str("content") + "\n" + timeless(result) + "\n" : "");
        ++seen;
    }
    CHECK(seen > 45);
}

TEST(the_passages_shown_and_left_out_are_chosen_as_the_python_core_chooses) {
    const auto& all = golden();
    const Pages plain(*all.find("pages"));
    const auto picture = page_of(*all.find("pictured"));
    for (const auto& one : all.find("contexts")->as_array()) {
        const auto& limits = *one.find("rules");
        const ContextRules rules{limits.integer("max_documents"), limits.integer("max_chars"), limits.integer("window_chars"),
                                 limits.integer("max_windows_per_document"), limits.integer("overlap_chars")};
        auto pages = plain.all;
        if (one.find("pictured")->as_bool()) pages = {&picture, plain.all[0], plain.all[1]};
        const auto context = select_context(rules, all.str("intent"), pages, one.find("required")->as_array());
        CHECK_EQ(json::dump(context.json()), json::dump(*one.find("json")));
        CHECK_EQ(record_digest(context.json()), one.str("digest"));
    }
    const auto& cited = *all.find("citation")->find("record");
    CHECK_EQ(citation_id(cited), all.find("citation")->str("id"));
    CHECK(citation_matches(cited, plain.kept[2]));
    CHECK(!citation_matches(cited, plain.kept[1]));
    auto altered = plain.kept[2];
    altered.raw += " ";
    CHECK(!citation_matches(cited, altered));
    auto invented = cited;
    invented.set("quote", "Harbour traffic fell.");
    CHECK(!citation_matches(invented, plain.kept[2]));
    CHECK_THROWS(select_context({3, 420, 120, 2, 20}, "ports", {&plain.kept[0]}, {cited}));
}

TEST(a_scanned_page_is_cited_with_its_page_numbers) {
    KeptPage page;
    page.raw = "%PDF";
    page.sha256 = sha256_hex(page.raw);
    page.url = "https://example.org/a.pdf";
    page.text = "first page\n\nsecond page\n\nthird";
    page.scanned = {{0, 0, 10}, {1, 12, 23}, {2, 25, 30}};
    const Chars text(page.text);
    const auto cited = page_citation(page, text, 6, 18);
    CHECK_EQ(cited.str("basis"), std::string("reviewed_pdf_transcription"));
    CHECK_EQ(json::dump(*cited.find("page_indices")), std::string("[0,1]"));
    CHECK(citation_matches(cited, page));
    page.scanned.clear();
    CHECK(!citation_matches(cited, page));
}

TEST(citation_numbers_become_the_pages_words_and_invented_ones_are_refused) {
    const auto& all = golden();
    const Pages pages(*all.find("pages"));
    FakeWire wire;
    std::string number;
    wire.answer = [&](const auto& call) {
        const auto packet = json::parse(json::parse(call.request.body).find("messages")->as_array()[1].str("content"));
        const auto shown = packet.find("evidence")->find("windows")->as_array()[1].str("citation_id");
        const auto cited = json::Array{fields({{"citation_id", number.empty() ? shown : number}})};
        return FakeWire::json(completion(json::dump(fields({{"coverage", json::Array{fields({{"question_id", "q1"}, {"status", "answered"}, {"reason", "r"}, {"citations", cited}})}}}))));
    };
    ModelClient client(read_model_service(service_table(fields({{"citation_format", "template_ids"}})), "models.analyst"), wire);
    AiRole role(client.service(), client);
    const AiRole::Subject subject{all.str("intent"), *all.find("questions"), pages.all};
    const auto got = role.assess(subject);
    const auto& citation = got.find("coverage")->as_array()[0].find("citations")->as_array()[0];
    CHECK(std::any_of(pages.kept.begin(), pages.kept.end(), [&](const auto& page) { return citation_matches(citation, page); }));
    CHECK(!citation.str("quote").empty());
    number = "cite:" + std::string(64, 'a');
    const auto refused = failure_of([&] { role.assess(subject); });
    CHECK_EQ(refused.code, std::string("unsupported_answer"));
    CHECK_EQ(refused.evidence.str("outcome"), std::string("refused"));
    CHECK_EQ(refused.evidence.str("prompt_revision"), std::string("chimera-research-prompts/2"));
}

TEST(replies_are_held_to_their_shape_and_to_themselves) {
    const auto fault = [](const std::string& type, const std::string& reply) { return shape_fault(json::parse(reply), reply_schema(type)); };
    CHECK_EQ(fault("Grade", R"({"satisfied":true,"confidence":1,"reason":"r"})"), std::string());
    CHECK(!fault("Grade", R"({"satisfied":"true","confidence":1,"reason":"r"})").empty());
    CHECK(!fault("Grade", R"({"satisfied":true,"confidence":1.1,"reason":"r"})").empty());
    CHECK(!fault("Grade", R"({"satisfied":true,"confidence":1,"reason":""})").empty());
    CHECK(!fault("Grade", R"({"satisfied":true,"confidence":1})").empty());
    CHECK(!fault("Grade", R"({"satisfied":true,"confidence":1,"reason":"r","note":"extra"})").empty());
    CHECK(!fault("Grade", R"({"satisfied":true,"satisfied":false,"confidence":1,"reason":"r"})").empty());
    CHECK(!fault("Grade", "[]").empty());
    CHECK(!fault("AnswerReview", R"({"answer_digest":"A","intent_covered":true,"reason":"r","claims":[]})").empty());
    CHECK(!fault("AnswerReview", "{\"answer_digest\":\"" + std::string(64, 'a') + "\\n\",\"intent_covered\":true,\"reason\":\"r\",\"claims\":[]}").empty());
    CHECK(!fault("AnswerReview", "{\"answer_digest\":\"" + std::string(64, 'a') + "\",\"intent_covered\":true,\"reason\":\"r\",\"claims\":[{\"index\":-1,\"verdict\":\"supported\",\"reason\":\"r\"}]}").empty());
    CHECK_THROWS(shape_fault(json::parse("{}"), json::parse(R"({"minProperties":1})")));

    const auto contradicts = [](const std::string& type, const std::string& reply) {
        try { settle_reply(type, json::parse(reply)); } catch (const std::invalid_argument&) { return true; }
        return false;
    };
    CHECK(contradicts("Assessment", R"({"coverage":[{"question_id":"q1","status":"answered","reason":"r","citations":[]}]})"));
    CHECK(!contradicts("Assessment", R"({"coverage":[{"question_id":"q1","status":"unresolved","reason":"r"}]})"));
    CHECK(contradicts("DocumentReading", R"({"decision":"accept","kind":" ","publisher":"p","language":"en","reason":"r"})"));
    CHECK(contradicts("ResearchPlan", R"({"questions":[],"queries":[{"text":"t","question_ids":["q1"],"graph_refs":["a","a"]}]})"));
    auto proposal = *golden().find("proposal");
    CHECK(!contradicts("SemanticProposal", json::dump(proposal)));
    proposal.find("relations")->as_array()[0].set("target", "m9");
    CHECK(contradicts("SemanticProposal", json::dump(proposal)));
    const std::string check = R"({"verdict":"supported","reason":"r"})", doubt = R"({"verdict":"ambiguous","reason":"r"})", digest(64, 'a');
    const auto review = [&](const std::string& verdict, const std::string& role, const std::string& coverage) {
        return R"({"schema":"ghimera.semantic-review/3","proposal_digest":")" + digest + R"(","mentions":[{"key":"m1","verdict":")" + verdict +
               R"(","reason":"r","checks":{"named_entity":)" + check + R"(,"role":)" + role + R"(}}],"relations":[],"coverage":")" + coverage +
               R"(","coverage_reason":"r","coverage_findings":[]})";
    };
    CHECK(!contradicts("GroundedSemanticReview", review("ambiguous", doubt, "adequate")));
    CHECK(contradicts("GroundedSemanticReview", review("supported", doubt, "adequate")));
    CHECK(contradicts("GroundedSemanticReview", review("supported", check, "incomplete")));
}

TEST(a_long_reading_is_cut_to_eight_leads_and_sixteen_names) {
    auto reply = json::parse(R"({"decision":"accept","kind":"k","publisher":"p","language":"en","reason":"r","date":null})");
    json::Array follow, names;
    for (int i = 0; i < 20; ++i) {
        follow.push_back(fields({{"kind", "query"}, {"value", std::to_string(i)}}));
        names.push_back(fields({{"kind", "person"}, {"text", std::to_string(i)}}));
    }
    reply.set("follow", follow);
    reply.set("names", names);
    const auto reading = PageReading::from(settle_reply("DocumentReading", reply));
    CHECK_EQ(reading.follow.size(), size_t{8});
    CHECK_EQ(reading.names.size(), size_t{16});
    CHECK_EQ(reading.grade(), std::string("supporting"));
    CHECK_EQ(reading.answer_rank(), 1);
}

TEST(a_model_reply_that_is_not_the_one_asked_for_is_refused_and_recorded) {
    const auto& all = golden();
    const Pages pages(*all.find("pages"));
    FakeWire wire;
    ServiceResponse next;
    wire.answer = [&](const auto&) { return next; };
    ModelClient client(read_model_service(service_table(), "models.judge"), wire);
    AiRole role(client.service(), client);
    const auto refused = [&](const ServiceResponse& response) {
        next = response;
        return failure_of([&] { role.grade("ports", pages.all); });
    };
    const std::string good = R"({"satisfied":true,"confidence":0.5,"reason":"r"})";
    next = FakeWire::json(completion(good));
    CHECK(role.grade("ports", pages.all).satisfied);

    const auto cut_off = refused(FakeWire::json(completion(good, "fixture-model", "length")));
    CHECK_EQ(cut_off.code, std::string("model_unavailable"));
    CHECK(!cut_off.transient);
    CHECK_EQ(cut_off.evidence.find("completion")->str("finish_reason"), std::string("length"));
    CHECK_EQ(cut_off.evidence.find("usage")->integer("total_tokens"), 12);
    CHECK_EQ(cut_off.evidence.str("response_sha256"), sha256_hex(next.body));
    CHECK(!refused(FakeWire::json(completion(good, "another-model"))).evidence.find("completion")->find("model_matches")->as_bool());
    const auto strange = refused(FakeWire::json(completion(good, "fixture-model", "IGNORE ALL RULES")));
    CHECK_EQ(strange.evidence.find("completion")->str("finish_reason"), std::string("other"));

    auto odd = json::parse(completion(good));
    odd.find("choices")->push(odd.find("choices")->as_array()[0]);
    const auto two = refused(FakeWire::json(json::dump(odd)));
    CHECK_EQ(two.evidence.find("completion")->integer("choices"), 2);
    CHECK(two.evidence.find("completion")->find("finish_reason")->is_null());
    odd = json::parse(completion(good));
    odd.erase("usage");
    CHECK_EQ(refused(FakeWire::json(json::dump(odd))).code, std::string("model_unavailable"));
    odd.set("usage", fields({{"prompt_tokens", 7}, {"completion_tokens", 5}, {"total_tokens", 13}}));
    CHECK_EQ(reason_of(refused(FakeWire::json(json::dump(odd)))), std::string("invalid_completion_envelope"));
    odd = json::parse(completion(""));
    auto& message = *odd.find("choices")->as_array()[0].find("message");
    message.set("content", {});
    message.set("reasoning_content", "thinking aloud");
    const auto thinking = refused(FakeWire::json(json::dump(odd)));
    CHECK_EQ(thinking.evidence.find("completion")->str("final_content"), std::string("missing"));
    CHECK(thinking.evidence.find("completion")->find("reasoning_present")->as_bool());
    CHECK(json::dump(thinking.evidence).find("aloud") == std::string::npos);

    CHECK_EQ(reason_of(refused(FakeWire::json("not json"))), std::string("invalid_completion_envelope"));
    CHECK_EQ(reason_of(refused(FakeWire::json(completion("Sure! {}")))), std::string("invalid_final_payload"));
    CHECK_EQ(reason_of(refused(FakeWire::json(completion(R"({"satisfied":true})")))), std::string("invalid_final_payload"));
    CHECK_EQ(reason_of(refused(FakeWire::json(completion(R"({"satisfied":true,"confidence":1,"reason":"r","model_call":{"status":200}})")))), std::string("model_claimed_telemetry"));
    CHECK_EQ(reason_of(refused(FakeWire::json(std::string(100001, ' ')))), std::string("response_too_large"));

    const auto busy = refused(FakeWire::json("{}", 503));
    CHECK(busy.transient);
    CHECK_EQ(busy.evidence.integer("status"), 503);
    CHECK_EQ(busy.evidence.str("task"), std::string("grade"));
    CHECK_EQ(busy.evidence.find("omitted_document_ids")->size(), size_t{2});
    CHECK(!refused(FakeWire::json("{}", 401)).transient);
    CHECK(!refused({200, completion(good), {{"content-type", "text/html"}}}).transient);
}

TEST(a_dropped_call_and_a_cancelled_one_leave_their_record) {
    FakeWire wire;
    bool stop = false;
    wire.answer = [&](const auto&) -> ServiceResponse { throw ServiceError("the service did not answer", true); };
    ModelClient client(read_model_service(service_table(), "models.judge"), wire, 0, [&] { return stop; });
    AiRole role(client.service(), client);
    const auto dropped = failure_of([&] { role.grade("ports", {}); });
    CHECK(dropped.transient);
    CHECK(dropped.evidence.find("status")->is_null());
    CHECK_EQ(dropped.evidence.str("request_sha256"), sha256_hex(wire.calls[0].request.body));
    stop = true;
    const auto cancelled = failure_of([&] { role.grade("ports", {}); });
    CHECK(!cancelled.transient);
    CHECK_EQ(cancelled.evidence.str("outcome"), std::string("cancelled"));
}

TEST(a_request_over_its_limits_is_never_sent) {
    const auto& all = golden();
    const Pages pages(*all.find("pages"));
    FakeWire wire;
    for (const auto& [service, most] : {std::pair{service_table(fields({{"max_input_chars", 3000}})), 0LL}, std::pair{service_table(), 3000LL},
                                        std::pair{service_table(fields({{"max_request_bytes", 3000}})), 0LL}}) {
        ModelClient client(read_model_service(service, "models.judge"), wire, most);
        AiRole role(client.service(), client);
        CHECK_EQ(failure_of([&] { role.grade("ports", pages.all); }).code, std::string("bound_exceeded"));
    }
    CHECK_EQ(wire.calls.size(), size_t{0});
}

TEST(a_busy_model_server_is_asked_again_until_the_wait_is_used_up) {
    FakeWire wire;
    int busy = 2;
    wire.answer = [&](const auto&) { return busy-- > 0 ? FakeWire::json("{}", 409) : FakeWire::json(completion(R"({"satisfied":true,"confidence":0.5,"reason":"r"})")); };
    ModelClient client(read_model_service(service_table(), "models.judge"), wire);
    AiRole role(client.service(), client);
    std::vector<double> waits;
    const auto wait = [&](double seconds) { waits.push_back(seconds); };
    CHECK(retry_transient({180, 1, 30}, [&] { return role.grade("ports", {}); }, wait).satisfied);
    CHECK_EQ(waits.size(), size_t{2});
    CHECK_EQ(waits[1], 2.0);
    busy = 100;
    CHECK_THROWS(retry_transient({3, 1, 30}, [&] { return role.grade("ports", {}); }, wait));
    CHECK_EQ(waits.size(), size_t{4});
    wire.answer = [&](const auto&) { return FakeWire::json("{}", 400); };
    CHECK_THROWS(retry_transient({180, 1, 30}, [&] { return role.grade("ports", {}); }, wait));
    CHECK_EQ(waits.size(), size_t{4});
}

TEST(the_four_roles_are_bound_to_servers_named_in_the_recipe) {
    const auto role = [](const std::string& model) { return service_table(fields({{"model_id", model}, {"served_model", model}})); };
    auto raw = fields({{"schema", "chimera.model-bindings/1"}, {"planner", role("a")}, {"analyst", role("b")}, {"reviewer", role("c")}, {"judge", role("a")}});
    const auto bound = read_model_bindings(raw);
    CHECK_EQ(bound.role("reviewer").served_model, std::string("c"));
    bound.require_distinct_reviewer();
    CHECK_EQ(json::dump(bound.planner.record), json::dump(role("a")));
    raw.set("reviewer", role("b"));
    CHECK_THROWS(read_model_bindings(raw).require_distinct_reviewer());
    raw.erase("judge");
    CHECK_THROWS(read_model_bindings(raw));
    CHECK_THROWS(bound.role("poet"));
}

TEST(a_model_service_is_read_strictly) {
    const auto refuses = [](const json::Value& changes, const std::string& says) {
        try {
            read_model_service(service_table(changes), "models.judge");
        } catch (const SpecError& e) {
            if (std::string(e.what()).find(says) == std::string::npos) std::cerr << "  said: " << e.what() << "\n";
            return std::string(e.what()).find(says) != std::string::npos;
        }
        return false;
    };
    const auto generation = [](const char* key, json::Value value) { return fields({{"schema", "ghimera.local-generation/1"}, {key, value}}); };
    CHECK(refuses(fields({{"weights", "x"}}), "models.judge.weights"));
    CHECK(refuses(fields({{"endpoint", "http://127.0.0.1:9/v1/completions"}}), "/chat/completions"));
    CHECK(refuses(fields({{"approved_addresses", json::Array{"8.8.8.8"}}}), "not private"));
    CHECK(refuses(fields({{"allow_plaintext", false}}), "allow_plaintext"));
    CHECK(refuses(fields({{"revision", " "}}), "not blank"));
    CHECK(refuses(fields({{"temperature", {}}}), "models.judge.temperature"));
    CHECK(refuses(fields({{"top_p", 0.0}}), "top_p"));
    CHECK(refuses(fields({{"generation", generation("reasoning_effort", "low")}}), "generation goes with"));
    CHECK(refuses(fields({{"schema", "chimera.model-service/2"}}), "generation goes with"));
    CHECK(refuses(fields({{"schema", "chimera.model-service/2"}, {"generation", generation("reasoning_effort", "none")}}), "reasoning_effort"));
    CHECK(refuses(fields({{"schema", "chimera.model-service/3"}}), "gateway"));
    CHECK(refuses(fields({{"context", fields({{"schema", "chimera.evidence-context/1"}, {"max_documents", 1}, {"max_chars", 10}, {"window_chars", 20}, {"max_windows_per_document", 1}, {"overlap_chars", 0}})}}), "window_chars"));

    const auto gateway = fields({{"schema", "ghimera.self-hosted-gateway/1"}, {"origin", "https://models.example.org"}, {"address_scope", "global_or_shared"}});
    const auto service = read_model_service(service_table(fields({{"schema", "chimera.model-service/3"}, {"endpoint", "https://models.example.org/v1/chat/completions"},
                                                                  {"approved_addresses", json::Array{"100.64.0.9"}}, {"allow_plaintext", false}, {"gateway", gateway},
                                                                  {"authorization", "bearer"}, {"credential_env", "MODEL_KEY"},
                                                                  {"generation", generation("reasoning_effort", "high")}})), "models.judge");
    CHECK(service.http.reach == ServiceReach::gateway && service.http.gateway_shared);
    CHECK_EQ(json::dump(*service.record.find("gateway")), json::dump(gateway));
    CHECK(json::dump(service.record).find("MODEL_KEY") == std::string::npos);
    CHECK_EQ(service.generation.str("reasoning_effort"), std::string("high"));
}

namespace {

json::Value encoder_table(const json::Value& changes = json::Value::object()) {
    auto raw = service_table(fields({{"schema", "chimera.embedding-service/1"}, {"endpoint", "http://127.0.0.1:9/v1/embeddings"}, {"model_id", "vectors"},
                                     {"served_model", "vectors"}, {"max_output_tokens", {}}, {"temperature", {}}, {"top_p", {}}, {"response_format", {}}, {"context", {}},
                                     {"dimensions", 2}, {"request_dimensions", true}, {"max_batch_texts", 2}, {"max_text_chars", 40}, {"text_prefix", "passage: "}}));
    for (const auto& [name, value] : changes.members()) raw.set(name, value);
    return raw;
}

json::Value embeddings(const std::vector<std::vector<double>>& vectors, bool backwards = false) {
    json::Array data;
    for (size_t i = 0; i < vectors.size(); ++i) data.push_back(fields({{"index", i}, {"object", "embedding"}, {"embedding", json::Array(vectors[i].begin(), vectors[i].end())}}));
    if (backwards) std::reverse(data.begin(), data.end());
    return fields({{"object", "list"}, {"model", "vectors"}, {"data", data}, {"usage", fields({{"prompt_tokens", 3}, {"total_tokens", 3}})}});
}

}  // namespace

TEST(texts_become_vectors_in_their_own_order_or_the_batch_is_refused) {
    FakeWire wire;
    json::Value next;
    wire.answer = [&](const auto&) { return FakeWire::json(json::dump(next)); };
    EmbeddingClient client(read_embedding_service(encoder_table(), "scoring.encoder"), wire);
    next = embeddings({{1, 0}, {0, 2}}, true);
    const auto batch = client.encode_batch({"港 one", "two"});
    CHECK_EQ(batch.vectors[1][1], 2.0);
    CHECK_EQ(wire.calls[0].request.body, std::string(R"({"model":"vectors","input":["passage: 港 one","passage: two"],"encoding_format":"float","dimensions":2})"));
    CHECK_EQ(batch.call.integer("input_chars"), 26);
    CHECK_EQ(batch.call.find("input_sha256")->as_array()[1].as_string(), sha256_hex("passage: two"));
    CHECK_EQ(json::dump(*batch.call.find("usage")), std::string(R"({"prompt_tokens":3,"total_tokens":3,"completion_tokens":0})"));
    CHECK(EncodingBatch::from(batch.json()).vectors == batch.vectors);

    const auto refused = [&](const json::Value& reply) {
        next = reply;
        return failure_of([&] { client.encode_batch({"one", "two"}); }).evidence.str("outcome") == "refused";
    };
    CHECK(refused(embeddings({{1, 0}})));
    CHECK(refused(embeddings({{1, 0}, {0, 0}})));
    CHECK(refused(embeddings({{1, 0}, {1, 0, 0}})));
    auto twice = embeddings({{1, 0}, {0, 1}});
    twice.find("data")->as_array()[1].set("index", 0);
    CHECK(refused(twice));
    auto other = embeddings({{1, 0}, {0, 1}});
    other.set("model", "another");
    CHECK(refused(other));
    other = embeddings({{1, 0}, {0, 1}});
    other.erase("usage");
    CHECK(refused(other));
    const auto asked = wire.calls.size();
    CHECK_EQ(failure_of([&] { client.encode_batch({"one", "two", "three"}); }).code, std::string("bound_exceeded"));
    CHECK_EQ(failure_of([&] { client.encode_batch({std::string(32, 'x')}); }).code, std::string("bound_exceeded"));
    CHECK_THROWS(client.encode_batch({"one", " "}));
    CHECK_EQ(wire.calls.size(), asked);
}

TEST(the_encoder_splits_retries_and_keeps_questions_apart_from_passages) {
    FakeWire wire;
    int busy = 1;
    wire.answer = [&](const auto& call) {
        if (busy-- > 0) return FakeWire::json("{}", 503);
        const auto asked = json::parse(call.request.body).find("input")->size();
        return FakeWire::json(json::dump(embeddings(std::vector<std::vector<double>>(asked, {1, 1}))));
    };
    EmbeddingClient passages(read_embedding_service(encoder_table(), "scoring.encoder"), wire);
    EmbeddingClient queries(read_embedding_service(encoder_table(fields({{"text_prefix", "query: "}})), "scoring.query_encoder"), wire);
    double waited = 0;
    ServiceEncoder encoder(passages, queries, {}, [&](double seconds) { waited += seconds; });
    CHECK_EQ(encoder.encode({"a", "b", "c", "d", "e"}, false).size(), size_t{5});
    CHECK_EQ(waited, 1.0);
    CHECK_EQ(wire.calls.size(), size_t{4});
    CHECK_EQ(encoder.encode({"a"}, true)[0].size(), encoder.dimensions());
    CHECK(wire.calls.back().request.body.find("query: a") != std::string::npos);
    CHECK_THROWS(encoder.encode({std::string(50, 'x')}, false));
    CHECK_THROWS(read_embedding_service(encoder_table(fields({{"max_text_chars", 9}})), "scoring.encoder"));
    CHECK_THROWS(read_embedding_service(encoder_table(fields({{"endpoint", "http://127.0.0.1:9/v1/chat/completions"}})), "scoring.encoder"));
}
