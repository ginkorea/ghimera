// These tiny CPU graphs exercise the on-disk export contracts, including dynamic dimensions.
#include <filesystem>

#include "documents.hpp"
#include "made_documents.hpp"
#include "page_inference.hpp"
#include "onnx_guard.hpp"
#include "testing.hpp"
#include "run_tools.hpp"
#include "record_shapes.hpp"

using namespace ghn;
using namespace ghn::docs;

namespace {

const std::string root = std::string(GHN_FIXTURES) + "/page-models/";

std::string pin(const std::string& path) {
    const auto data = read_file(path);
    return "[[files]]\npath = \"" + path + "\"\nsha256 = \"" + sha256_hex(data) +
           "\"\nsize_bytes = " + std::to_string(data.size()) + "\n";
}

std::string layout(const std::string& label, const std::string& extra = "") {
    const auto config = temp_dir() + "/labels.json";
    write_file_atomic(config, "{\"id2label\":{\"0\":\"" + label + "\"}}");
    return pin(kPdfium) + pin(root + "layout.onnx") + pin(config) + extra +
           "[page_models]\nlayout = \"" + root + "layout.onnx\"\nlayout_config = \"" + config + "\"\nimages_scale = 1\n";
}

}  // namespace

TEST(onnx_checks_pins_and_shapes_and_uses_image_values) {
    CHECK(!inference_version().empty());
    CHECK_THROWS(require_standalone_model(read_file(root + "external.onnx"), 64, 10000));
    CHECK_THROWS(require_standalone_model(read_file(root + "layout.onnx"), 1, 10000));
    CHECK_THROWS(require_standalone_model(read_file(root + "layout.onnx"), 64, 3));
    const auto file = temp_dir() + "/layout.onnx";
    std::filesystem::copy_file(root + "layout.onnx", file);
    const auto pins = *toml_to_json(pin(file)).find("files");
    auto runner = page_runner(pins, 1);
    const Tensor size{{1, 2}, {380, 450}};
    Tensor image{{1, 3, 640, 640}, std::vector<float>(3 * 640 * 640)};
    CHECK_THROWS(runner->run(root + "layout.onnx", {image, size}));
    CHECK_THROWS(runner->run(file, {image}));
    CHECK_THROWS(runner->run(file, {image, Tensor{{2}, {1}}}));
    CHECK_THROWS(runner->run(file, {image, Tensor{{1, 2}, {1, 2.5F}}}));
    const auto black = runner->run(file, {image, size});
    CHECK((black.at(1).values == std::vector<float>{0, 120, 380, 450}));
    CHECK_EQ(black.at(2).values.at(0), 0.0F);
    std::fill(image.values.begin(), image.values.end(), 1.0F);
    const auto white = runner->run(file, {image, size});
    CHECK_EQ(white.at(2).values.at(0), 1.0F);
    write_file_atomic(file, "wrong model");
    CHECK_THROWS(page_runner(pins, 1)->run(file, {image, size}));
}

TEST(onnx_layout_and_table_inference_survive_the_document_sandbox) {
    if (skipped(kBwrap, "bubblewrap") || skipped(kPdfium, "PDFium")) return;
    const auto config = temp_dir() + "/table.json";
    write_file_atomic(config, R"({"dataset_wordmap":{"word_map_tag":{"<start>":0,"fcel":1,"nl":2,"<end>":3,
        "ecel":4,"lcel":5,"ucel":6,"xcel":7,"ched":8,"rhed":9,"srow":10}},
        "dataset":{"image_normalization":{"mean":[0.5,0.5,0.5],"std":[0.25,0.25,0.25]},"resized_image":8},
        "predict":{"max_steps":10}})");
    const auto models = layout("Table", pin(config) + pin(root + "encoder.onnx") + pin(root + "decoder.onnx") + pin(root + "boxes.onnx"));
    Documents docs(settings(models + "[page_models.tables]\nencoder = \"" + root + "encoder.onnx\"\ndecoder = \"" + root +
                            "decoder.onnx\"\nboxes = \"" + root + "boxes.onnx\"\nconfig = \"" + config + "\"\n"));
    const auto page = pdf({at(80, 740, "Heading") + at(80, 600, "Port report"), at(80, 400, "Cargo totals")});
    const auto out = docs.read({"https://example.org/report.pdf", "application/pdf", page});
    CHECK(out.str("text").find("Port report") != std::string::npos);
    const auto& evidence = *out.find("document_parse");
    CHECK_EQ(evidence.integer("table_count"), 2);
    CHECK_EQ(evidence.str("pipeline"), std::string("standard"));
    CHECK_EQ(evidence.str("source_sha256"), sha256_hex(page));
    CHECK(evidence.str("parser_revision").ends_with("+onnxruntime@" + inference_version()));
    CHECK(!evidence.find("artifact_manifest_digest")->is_null());
}

TEST(onnx_rapidocr_detects_synthetic_ink_and_respects_pdf_text) {
    if (skipped(kBwrap, "bubblewrap") || skipped(kPdfium, "PDFium")) return;
    const auto keys = temp_dir() + "/keys";
    write_file_atomic(keys, "A\nB\n");
    const auto models = layout("Text", pin(keys) + pin(root + "detect.onnx") + pin(root + "turn.onnx") + pin(root + "read.onnx"));
    const auto conf = models + "[page_models.rapidocr]\nscale = 1\nmode = \"pdf_aware_layout_regions\"\ndetection = \"" + root +
                      "detect.onnx\"\nturning = \"" + root + "turn.onnx\"\nrecognition = \"" + root + "read.onnx\"\nkeys = \"" + keys + "\"\n";
    Documents docs(settings(conf));
    const auto read = [&](const std::string& body) {
        return docs.read({"https://example.org/report.pdf", "application/pdf", pdf({body})}).str("text");
    };
    CHECK_EQ(read("50 500 100 15 re f"), std::string("AB"));
    CHECK_EQ(read("50 500 100 15 re f " + at(100, 660, "Original")), std::string("Original"));
    CHECK_THROWS(read("1 g 50 500 100 15 re f"));
}

TEST(onnx_region_modes_select_tesseract_boxes) {
    if (skipped(kBwrap, "bubblewrap") || skipped(kPdfium, "PDFium") || skipped(kTesseract, "Tesseract")) return;
    const auto conf = "tesseract_library = \"" + kTesseract + "\"\ntessdata_directory = \"" + kTessdata +
        "\"\ntesseract_languages = [\"eng\"]\n[ocr]\nlanguages = [\"eng\"]\nmode = \"layout_regions\"\npage_segmentation = 6\n" +
        layout("Text", pin(kTesseract) + pin(kTessdata + "/eng.traineddata"));
    Documents docs(settings(conf));
    // Paths below are a synthetic block letter H followed by I.
    const auto scan = pdf({"60 620 8 50 re f 88 620 8 50 re f 60 641 36 8 re f 110 620 8 50 re f 102 620 24 7 re f 102 663 24 7 re f"});
    const auto out = docs.read({"https://example.org/scan.pdf", "application/pdf", scan});
    CHECK(!out.str("text").empty());
}

TEST(native_research_runs_only_the_approved_standard_document_pipeline) {
    if (skipped(kBwrap, "bubblewrap") || skipped(kPdfium, "PDFium")) return;
    const auto file = temp_dir() + "/document.toml";
    const auto config = "schema = \"ghimera.native-documents/1\"\nbubblewrap = \"" + kBwrap +
        "\"\nwork_directory = \"" + temp_dir() + "/helpers\"\npdfium_library = \"" + kPdfium + "\"\n" + layout("Text");
    write_file_atomic(file,config);
    const Documents approved(toml_to_json(config));
    auto recipe = json::Value::object();
    auto& policy = recipe.set("document_extraction",json::Value::object());
    policy.set("schema","ghimera.native-document-extraction/1");
    policy.set("reader_sha256",approved.digest());
    policy.set("max_input_bytes",approved.settings().max_input_bytes);
    policy.set("languages",json::Array{"en","es"});
    CurlServiceWire wire;
    ai::RunTools::Given given;
    given.documents = file;
    ai::RunTools tools(recipe,given,wire,{});
    const auto body = pdf({at(45,610,"The port and the ships in the harbour")});
    const auto output = tools.documents->read({"https://example.org/port.pdf", "application/pdf", body});
    ai::KeptPage page;
    ai::take_document(page,output,"und",&*tools.rules);
    CHECK_EQ(page.parse.str("pipeline"),std::string("standard"));
    CHECK_EQ(page.parse.str("source_sha256"),sha256_hex(body));
    CHECK_EQ(page.parse.str("config_digest"),record::digest(record::read("DocumentExtractionConfig",policy)));
    CHECK(!page.parse.find("artifact_manifest_digest")->is_null());
    CHECK(page.text.find("port") != std::string::npos);
    policy.set("max_input_bytes",approved.settings().max_input_bytes+1);
    CHECK_THROWS(ai::RunTools(recipe,given,wire,{}));
    policy.set("max_input_bytes",approved.settings().max_input_bytes);
    policy.set("reader_sha256",sha256_hex("different"));
    CHECK_THROWS(ai::RunTools(recipe,given,wire,{}));
    policy.set("worker_python","forbidden");
    CHECK_THROWS(record::read("DocumentExtractionConfig",policy));
}
