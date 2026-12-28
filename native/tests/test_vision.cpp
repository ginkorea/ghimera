// Models that read pictures: scanned PDFs line by line with a second model checking, the figures of a
// PDF chosen by their captions, and the pictures of a page read, stated by region and checked.
#include "documents.hpp"
#include "fake_service.hpp"
#include "graph.hpp"
#include "made_documents.hpp"
#include "page_transcriber.hpp"
#include "pdfium.hpp"
#include "picture_stage.hpp"
#include "picture_words.hpp"
#include "raster.hpp"
#include "record_json.hpp"
#include "record_shapes.hpp"
#include "testing.hpp"

using namespace ghn::ai;
using docs::Documents;

namespace {

std::string service(const std::string& table, const std::string& id) {
    return "[" + table + "]\nschema = \"chimera.model-service/1\"\nendpoint = \"http://127.0.0.1:9/v1/chat/completions\"\nmodel_id = \"" + id + "\"\nserved_model = \"" + id +
           "\"\napproved_addresses = [\"127.0.0.1\"]\nallow_plaintext = true\nallow_plaintext_credentials = false\nauthorization = \"none\"\nrevision = \"r1\"\ntimeout_seconds = 5.0\nmax_request_bytes = 5000000\n"
           "max_response_bytes = 100000\nmax_header_bytes = 8192\nrequire_usage = false\nmax_input_chars = 20000\nmax_output_tokens = 500\ntemperature = 0.0\ntop_p = 1.0\nresponse_format = \"json_object\"\n[" + table +
           ".context]\nschema = \"chimera.evidence-context/1\"\nmax_documents = 5\nmax_chars = 3000\nwindow_chars = 1000\nmax_windows_per_document = 3\noverlap_chars = 0\n";
}

const std::string kRenderer = "schema = \"ghimera.page-render/1\"\nworker_python = \"/unused\"\nwork_directory = \"/unused\"\nrenderer_package_version = \"ghimera-native/1\"\nimage_package_version = \"ghimera-native/1\"\n"
                              "scale = 1.0\nmax_input_bytes = 1000000\nmax_pages = 5\nmax_pixels_per_page = 1000000\nmax_image_bytes = 1000000\nmax_total_image_bytes = 3000000\nmax_workers = 1\ntimeout_seconds = 20.0\n"
                              "cleanup_timeout_seconds = 1.0\nmax_output_bytes = 5000000\nmax_diagnostic_bytes = 1000\n";

std::string transcription(const std::string& mode, const std::string& second = "proof") {
    return "schema = \"ghimera.pdf-transcription/1\"\nmode = \"" + mode + "\"\nlanguage_hint = \"en\"\nmax_document_text_chars = 1000\n[pages]\nschema = \"ghimera.page-transcription/1\"\nlanguages = [\"en\"]\nmax_lines = 10\n"
           "max_text_chars = 500\nmax_uncertain_regions = 2\nmax_concurrent_pages = 2\n[pages.renderer]\n" + kRenderer + service("pages.transcriber", "scribe") + service("pages.reviewer", second);
}

// Answers of the model `name` to a prompt whose last line is JSON; the picture came with it.
struct Models : FakeWire {
    using Reply = std::function<json::Value(const json::Value& asked)>;
    std::map<std::string, Reply> replies;
    Models() {
        answer = [this](const Call& call) {
            const auto request = json::parse(call.request.body);
            const auto& content = request.find("messages")->as_array().at(0).find("content")->as_array();
            const auto prompt = content.at(0).str("text"), url = content.at(1).find("image_url")->str("url");
            CHECK(starts_with(url, "data:image/png;base64,"));
            auto asked = json::parse(prompt.substr(prompt.rfind('\n', prompt.size() - 2) + 1));
            asked.set("picture", sha256_hex(record::unpack_standard(url.substr(22))));
            const auto reply = replies.at(request.str("model"))(asked);
            return json(json::dump(fields({{"id", "x"}, {"model", request.str("model")},
                {"choices", json::Array{fields({{"index", 0}, {"message", fields({{"role", "assistant"}, {"content", json::dump(reply)}})}, {"finish_reason", "stop"}})}}})));
        };
    }
};

json::Array numbers(size_t n) {
    json::Array out;
    for (size_t i = 0; i < n; ++i) out.push_back(i);
    return out;
}

std::string code(const std::function<void()>& work) {
    try { work(); } catch (const AiError& e) { return e.code; }
    return "";
}

}  // namespace

TEST(a_scanned_pdf_is_written_out_by_one_model_and_checked_by_another) {
    if (skipped(kBwrap, "bubblewrap") || skipped(kPdfium, "PDFium")) return;
    Documents documents(settings());
    Models wire;
    const auto file = pdf({"10 10 100 100 re f", "50 50 200 200 re f"});
    std::vector<std::string> lines{"Port report", "It grew to 42"};
    json::Array uncertain;
    wire.replies["scribe"] = [&](const json::Value& asked) {
        CHECK_EQ(asked.str("image_sha256"), asked.str("picture"));
        return fields({{"image_sha256", asked.str("image_sha256")}, {"lines", strings(lines)}, {"uncertain_regions", json::Array{}}});
    };
    wire.replies["proof"] = [&](const json::Value& asked) {
        CHECK_EQ(asked.str("image_sha256"), asked.str("picture"));
        return fields({{"image_sha256", asked.str("image_sha256")}, {"proposal_sha256", asked.str("proposal_sha256")}, {"accepted_line_indices", numbers(2 - uncertain.size())}, {"uncertain_line_indices", uncertain}, {"omitted_regions", json::Array{}}});
    };
    PageTranscriber stage(toml_to_json(transcription("native_refused")), documents, wire);
    CHECK(!stage.always());
    MemoryLog log;
    RunSpend spend;
    const auto read = stage.read(file, "https://example.org/scan.pdf", {}, log, spend);
    CHECK_EQ(read.text, std::string("Port report\nIt grew to 42\n\nPort report\nIt grew to 42"));
    CHECK_EQ(read.title + "/" + read.language, std::string("Port report/en"));
    CHECK_EQ(read.pages.size(), 2u);
    CHECK_EQ(read.text.substr(read.pages[1].start, read.pages[1].end - read.pages[1].start), std::string("Port report\nIt grew to 42"));
    CHECK_EQ(spend.judge_calls.load(), 4);
    RunSpend again;
    again.restore(log.rows());
    CHECK_EQ(again.judge_calls.load(), 4);
    CHECK_EQ(log.rows()[0]->str("event") + " " + log.rows()[0]->str("refusal"), std::string("policy extraction_failed"));
    const auto reading = graph::pdf_reading(read.evidence);
    CHECK_EQ(reading.str("text_sha256"), sha256_hex(read.text));
    CHECK_EQ(reading.find("pages")->size(), 2u);

    // One line in doubt refuses the document; so does a check that does not name every line once.
    uncertain = json::Array{1};
    CHECK_EQ(code([&] { stage.read(file, "https://example.org/scan.pdf", {}, log, spend); }), std::string("extraction_failed"));
    uncertain = json::Array{0};
    CHECK_EQ(code([&] { stage.read(file, "https://example.org/scan.pdf", {}, log, spend); }), std::string("adapter_contract"));
    uncertain.clear();
    lines.assign(11, "x");
    CHECK_EQ(code([&] { stage.read(file, "https://example.org/scan.pdf", {}, log, spend); }), std::string("adapter_contract"));
    lines = {std::string(400, 'x'), "y"};
    CHECK_EQ(code([&] { stage.read(pdf({"", "", ""}), "https://example.org/scan.pdf", {}, log, spend); }), std::string("bound_exceeded"));
    CHECK_EQ(code([&] { stage.read(pdf(std::vector<std::string>(6, "")), "https://example.org/scan.pdf", {}, log, spend); }), std::string("extraction_failed"));

    CHECK(why([&] { PageTranscriber(toml_to_json(transcription("always", "scribe")), documents, wire); }).find("is another model than the transcriber") != std::string::npos);
    auto theirs = transcription("always");
    theirs.replace(theirs.find("ghimera-native/1"), 16, "5.14.0");
    CHECK(why([&] { PageTranscriber(toml_to_json(theirs), documents, wire); }).find("renderer_package_version") != std::string::npos);
}

namespace {

const std::string kFigures = "[pdf_figures]\nschema = \"ghimera.pdf-figures/1\"\nmax_layout_bytes = 100000\nmax_candidates = 5\nmax_figures = 2\ncandidate_terms = [\"chart\", \"圖\"]\nexcluded_terms = [\"logo\"]\nmax_crop_pixels = 900000\nmax_crop_bytes = 900000\n[pdf_figures.renderer]\n" + kRenderer;

std::string visuals(const std::string& tables = "") {
    return "schema = \"ghimera.visual/1\"\nmax_candidates_per_page = 10\nmax_images_per_page = 3\nmax_image_bytes = 1000000\nmax_pixels = 1000000\nmin_width = 20\nmin_height = 20\nmax_ocr_chars = 1000\nmax_ocr_spans = 100\n"
           "min_word_confidence = 30.0\nexcluded_tokens = [\"logo\"]\ncandidate_terms = [\"chart\"]\nimage_types = [\"image/png\"]\ntesseract = \"" + kTesseract + "\"\ntessdata_directory = \"" + kTessdata + "\"\nlanguages = [\"eng\"]\n"
           "fallback_languages = [\"eng\"]\nworker_python = \"/unused\"\nwork_directory = \"/unused\"\nmax_workers = 1\ntimeout_seconds = 20.0\ncleanup_timeout_seconds = 1.0\nmax_output_bytes = 1000000\nmax_diagnostic_bytes = 1000\n"
           "page_segmentation = 11\ncpu_threads = 1\n" + tables;
}

const std::string& tesseract_settings() {
    static const std::string text = "tesseract_library = \"" + kTesseract + "\"\ntessdata_directory = \"" + kTessdata + "\"\ntesseract_languages = [\"eng\"]\n";
    return text;
}

json::Value layout(const std::string& change = "") {
    auto text = std::string(R"({"texts": [{"text": "Figure 1: Port chart"}, {"text": "Our logo"}], "pages": {"1": {"size": {"width": 600, "height": 800}}}, "pictures": [
        {"captions": [{"cref": "#/texts/0"}], "prov": [{"page_no": 1, "bbox": {"l": 60, "t": 500, "r": 300, "b": 300, "coord_origin": "BOTTOMLEFT"}}]},
        {"captions": [{"$ref": "#/texts/1"}], "prov": [{"page_no": 1, "bbox": {"l": 60, "t": 100, "r": 300, "b": 300, "coord_origin": "TOPLEFT"}}]},
        {"captions": [{"$ref": "#/texts/0"}], "prov": []}]})");
    if (!change.empty()) text.replace(text.find("\"l\": 60"), 7, change);
    return json::parse(text);
}

}  // namespace

TEST(figures_of_a_pdf_are_chosen_by_their_captions) {
    auto rules = toml_to_json(kFigures);
    auto& figures = *rules.find("pdf_figures");
    const auto chosen = choose_figures(json::dump(layout()), figures);
    CHECK_EQ(chosen.figures.size(), 1u);
    CHECK_EQ(chosen.figures[0].caption, std::string("Figure 1: Port chart"));
    CHECK_EQ(chosen.figures[0].page, 0);
    CHECK_EQ(chosen.figures[0].region.find("top")->as_number(), 0.375);
    CHECK_EQ(chosen.figures[0].region.find("bottom")->as_number(), 0.625);
    CHECK_EQ(join(chosen.omissions, " "), std::string("figure:1:unadmitted_caption figure:2:ambiguous_page_region"));
    CHECK_THROWS(choose_figures(json::dump(layout("\"l\": 700")), figures));
    CHECK_THROWS(choose_figures(json::dump(layout("\"l\": 300")), figures));
    CHECK_EQ(choose_figures(R"({"pictures": []})", figures).omissions.at(0), std::string("no_native_pdf_figure_observations"));
    figures.set("max_candidates", 2);
    CHECK_EQ(choose_figures(json::dump(layout()), figures).omissions.at(0), std::string("pdf_figure_candidate_bound"));
    figures.set("max_layout_bytes", 10);
    CHECK_EQ(choose_figures(json::dump(layout()), figures).omissions.at(0), std::string("pdf_figure_layout_bound"));
}

static std::string last_refusal(const MemoryLog& log) {
    std::string out;
    for (const auto* row : log.rows()) if (row->str("refusal") != "") out = row->str("refusal");
    return out;
}

TEST(pictures_that_matter_are_read_stated_by_region_and_checked) {
    if (skipped(kBwrap, "bubblewrap") || skipped(kPdfium, "PDFium") || skipped(kTesseract, "Tesseract")) return;
    Documents documents(settings(tesseract_settings()));
    Models wire;
    // A page drawn as a picture: words that Tesseract reads.
    const docs::Pdfium library(kPdfium);
    const auto chart = docs::png(docs::Pdf(library, pdf({at(60, 700, "PORT CAPACITY 42", 40)})).draw(0, 1, 10000000));
    bool supported = true;
    wire.replies["eye"] = [&](const json::Value& asked) {
        CHECK_EQ(asked.str("intent"), std::string("How large is the port?"));
        CHECK(json::dump(*asked.find("ocr")).find("CAPACITY") != std::string::npos);
        return json::parse(R"({"image_sha256": ")" + asked.str("picture") + R"(", "relevant": true, "claims": [{"text": "Capacity is 42", "regions": [{"left": 0.1, "top": 0.1, "right": 0.9, "bottom": 0.2}]}]})");
    };
    wire.replies["check"] = [&](const json::Value& asked) {
        CHECK_EQ(asked.str("proposal_sha256"), record::digest(*asked.find("proposal")));
        return fields({{"image_sha256", asked.str("picture")}, {"proposal_sha256", asked.str("proposal_sha256")}, {"relevant", true}, {"supported", supported}, {"reason", "seen"}});
    };
    KeptPage page;
    page.url = "https://example.org/a";
    page.raw = "<html><header><img src='/top-chart.png'></header><p><img src='/logo.png' alt='chart logo'><img src='/chart.png' alt='Port chart' width='600'><img src='https://cdn.test/chart2.png'></p>";
    page.sha256 = sha256_hex(page.raw);
    page.language = "en";
    MemoryLog log;
    RunSpend spend;
    std::vector<std::string> fetched;
    std::string type = "image/png", body = chart;
    PageReading verdict;
    verdict.decision = "accept";
    verdict.reason = "about the port";
    std::string judged;
    const PictureStage::Ports ports{"How large is the port?", [](const std::string& url) { return starts_with(url, "https://example.org/"); },
        [&](const std::string& url, long long) {
            fetched.push_back(url);
            Response r;
            r.status = 200;
            r.final_url = url;
            r.headers["content-type"] = type;
            r.body = body;
            return r;
        },
        [&](const KeptPage& words) { judged = words.title + ": " + words.text; return verdict; }, log, spend};
    PictureStage stage(toml_to_json(visuals(kFigures + service("vision", "eye") + service("reviewer", "check"))), documents, wire);
    CHECK_EQ(stage.services().size(), 2u);
    const auto kept = stage.pictures(page, "utf-8", ports);
    CHECK_EQ(join(fetched, " "), std::string("https://example.org/chart.png"));
    CHECK_EQ(kept.size(), 1u);
    CHECK_EQ(kept.at(0).find("candidate")->integer("element_index"), 2);
    CHECK_EQ(kept.at(0).find("interpretation")->find("claims")->as_array().at(0).str("text"), std::string("Capacity is 42"));
    CHECK_EQ(record::unpack(kept.at(0).str("raw")), chart);
    CHECK_EQ(spend.judge_calls.load(), 2);
    const auto reading = graph::image_reading(kept.at(0));
    CHECK(reading.str("text").find("Capacity is 42") != std::string::npos && reading.str("text").find("PORT") != std::string::npos);

    // What the second model does not bear out is not kept, nor is a picture sent as something it is not.
    supported = false;
    CHECK(stage.pictures(page, "utf-8", ports).empty());
    supported = true;
    type = "image/jpeg";
    CHECK(stage.pictures(page, "utf-8", ports).empty());
    CHECK_EQ(last_refusal(log), std::string("content_type_unwanted"));
    type = "image/png";
    body = "GIF89a";
    CHECK(stage.pictures(page, "utf-8", ports).empty());
    CHECK_EQ(last_refusal(log), std::string("extraction_failed"));
    body = chart;

    // Without a vision model the judge decides by the words.
    PictureStage plain(toml_to_json(visuals()), documents, wire);
    const auto by_words = plain.pictures(page, "utf-8", ports);
    CHECK_EQ(judged, std::string("Port chart: PORT CAPACITY 42"));
    CHECK(by_words.size() == 1 && by_words[0].find("interpretation")->is_null());
    verdict.decision = "reject";
    CHECK(plain.pictures(page, "utf-8", ports).empty());

    // A figure is cut out of its page where the caption says it matters.
    KeptPage report;
    std::string bars = at(100, 400, "CAPACITY 42", 30);
    for (int i = 0; i < 8; ++i) bars += std::to_string(60 + i * 40) + " 300 30 " + std::to_string(i % 7 ? 60 : 150) + " re f ";
    report.raw = pdf({at(50, 740, "Port report", 22) + bars + at(60, 280, "Figure 1: Port chart")});
    report.url = "https://example.org/report.pdf";
    report.sha256 = sha256_hex(report.raw);
    const auto document = documents.read({report.url, "application/pdf", report.raw});
    const auto figures = stage.figures(report, *document.find("document_layout"), ports);
    CHECK_EQ(figures.size(), 1u);
    CHECK_EQ(figures[0].str("final_url"), std::string("https://example.org/report.pdf#ghimera-figure=0"));
    CHECK_EQ(figures[0].find("candidate")->find("pdf_crop")->str("layout_sha256"), document.find("document_layout")->str("sha256"));
    CHECK_EQ(graph::image_reading(figures[0]).integer("pdf_page_index"), 0);

    const auto refused = [&](const std::string& more) { return why([&] { PictureStage(toml_to_json(visuals(more)), documents, wire); }); };
    CHECK(refused(service("vision", "eye")).find("vision and reviewer together") != std::string::npos);
    CHECK(refused("[language_routes]\nja = [\"jpn\"]\n").find("visuals.language_routes.ja") != std::string::npos);
    auto other = visuals();
    other.replace(other.find(kTesseract), kTesseract.size(), "/usr/bin/tesseract");
    CHECK(why([&] { PictureStage(toml_to_json(other), documents, wire); }).find("visuals.tesseract") != std::string::npos);
}

TEST(the_words_of_a_picture_keep_their_place_and_follow_its_page_s_language) {
    const auto routes = json::parse(R"({"ja": ["jpn"], "zh-TW": ["chi_tra", "eng"]})");
    const auto chosen = [&](const std::string& language, bool shorten) { return join(docs::ocr_languages(routes, {"eng"}, language, shorten), "+"); };
    CHECK_EQ(chosen("zh-TW", false), std::string("chi_tra+eng"));
    CHECK_EQ(chosen("ja-JP", false) + " " + chosen("ja-JP", true) + " " + chosen("und", true), std::string("eng jpn eng"));
}
