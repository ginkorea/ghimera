// Documents without Python: Word files, PDFs through PDFium, words in pictures through Tesseract, and
// the locked-down child process that opens them.
#include <sys/stat.h>
#include <unistd.h>
#include <zip.h>

#include <cmath>
#include <filesystem>
#include <cstdlib>
#include <iostream>
#include <sstream>

#include "document_helper.hpp"
#include "documents.hpp"
#include "docx.hpp"
#include "ocr.hpp"
#include "page_inference.hpp"
#include "pdf_layout.hpp"
#include "pdfium.hpp"
#include "local_inputs.hpp"
#include "made_documents.hpp"
#include "pace.hpp"
#include "policy.hpp"
#include "refusals.hpp"
#include "runner.hpp"
#include "spec.hpp"
#include "state.hpp"
#include "testing.hpp"
#include "util.hpp"

using namespace ghn;
using namespace ghn::docs;

std::string temp_dir();

namespace {

// name, bytes
std::string zipped(const std::vector<std::pair<std::string, std::string>>& files, unsigned long attributes = 0) {
    const auto path = temp_dir() + "/made.zip";
    auto* zip = zipOpen(path.c_str(), APPEND_STATUS_CREATE);
    for (const auto& [name, data] : files) {
        zip_fileinfo about{};
        about.external_fa = attributes;
        zipOpenNewFileInZip(zip, name.c_str(), &about, nullptr, 0, nullptr, 0, nullptr, Z_DEFLATED, 6);
        zipWriteInFileInZip(zip, data.data(), static_cast<unsigned>(data.size()));
        zipCloseFileInZip(zip);
    }
    zipClose(zip, nullptr);
    return read_file(path);
}

const std::string kW = R"( xmlns:w="http://schemas.openxmlformats.org/wordprocessingml/2006/main" xmlns:r="http://schemas.openxmlformats.org/officeDocument/2006/relationships")";

std::string word(const std::string& body, std::vector<std::pair<std::string, std::string>> more = {}) {
    more.insert(more.begin(), {{"[Content_Types].xml", "<Types/>"}, {"word/document.xml", "<w:document" + kW + "><w:body>" + body + "</w:body></w:document>"}});
    return zipped(more);
}

std::string para(const std::string& text, const std::string& properties = "") { return "<w:p><w:pPr>" + properties + "</w:pPr><w:r><w:t xml:space=\"preserve\">" + text + "</w:t></w:r></w:p>"; }

std::string refusal(const std::function<void()>& work) {
    try { work(); } catch (const DocumentError& e) { return e.what(); }
    return "";
}

Reading read_pdf(const std::string& bytes, const ReadingOrder& order = {}) {
    static const Pdfium library(kPdfium);
    const Pdf file(library, bytes);
    std::vector<PageContent> pages;
    for (int i = 0; i < file.pages(); ++i) pages.push_back(file.content(i));
    return finish(lay_out(std::move(pages), order), sha256_hex(bytes), "https://example.org/report.pdf", 100000, 100);
}

}  // namespace

TEST(word_files_become_headings_lists_tables_and_links) {
    const std::string styles = "<w:styles" + kW + R"(><w:style w:styleId="T"><w:name w:val="Title"/></w:style><w:style w:styleId="H1"><w:name w:val="heading 1"/></w:style>
        <w:style w:styleId="Mine"><w:name w:val="Chapter"/><w:basedOn w:val="H1"/></w:style></w:styles>)";
    const std::string numbering = "<w:numbering" + kW + R"x(><w:abstractNum w:abstractNumId="0"><w:lvl w:ilvl="0"><w:start w:val="1"/><w:numFmt w:val="decimal"/><w:lvlText w:val="%1."/></w:lvl>
        <w:lvl w:ilvl="1"><w:start w:val="1"/><w:numFmt w:val="lowerLetter"/><w:lvlText w:val="%1%2)"/></w:lvl></w:abstractNum>
        <w:abstractNum w:abstractNumId="1"><w:lvl w:ilvl="0"><w:numFmt w:val="bullet"/><w:lvlText w:val="x"/></w:lvl></w:abstractNum>
        <w:num w:numId="1"><w:abstractNumId w:val="0"/></w:num><w:num w:numId="2"><w:abstractNumId w:val="1"/></w:num></w:numbering>)x";
    const auto list = [](const char* id, const char* level) { return std::string("<w:numPr><w:ilvl w:val=\"") + level + "\"/><w:numId w:val=\"" + id + "\"/></w:numPr>"; };
    const auto cell = [](const std::string& text, const std::string& properties = "") { return "<w:tc><w:tcPr>" + properties + "</w:tcPr>" + para(text) + "</w:tc>"; };
    const auto file = word(para("高雄港 report", "<w:pStyle w:val=\"T\"/>") + para("Terminals", "<w:pStyle w:val=\"Mine\"/>") +
        "<w:p><w:r><w:t xml:space=\"preserve\">See </w:t></w:r><w:hyperlink r:id=\"rId1\"><w:r><w:t>the annex</w:t></w:r></w:hyperlink><w:del><w:r><w:delText>gone</w:delText></w:r></w:del><w:r><w:t>.</w:t></w:r></w:p>"
        + para("First", list("1", "0")) + para("Inner", list("1", "1")) + para("Second", list("1", "0")) + para("Point", list("2", "0")) +
        "<w:tbl><w:tr>" + cell("Port", "<w:gridSpan w:val=\"2\"/>") + "</w:tr><w:tr>" + cell("Kaohsiung", "<w:vMerge w:val=\"restart\"/>") + cell("4|2") + "</w:tr><w:tr>" + cell("", "<w:vMerge/>") + cell("19") + "</w:tr></w:tbl>" +
        para("Annex at https://example.org/a_b."),
        {{"word/styles.xml", styles}, {"word/numbering.xml", numbering}, {"word/_rels/document.xml.rels", R"(<Relationships><Relationship Id="rId1" Type="x/hyperlink" Target="annex.pdf" TargetMode="External"/></Relationships>)"},
         {"word/footer1.xml", "<w:ftr" + kW + ">" + para("page foot") + "</w:ftr>"}});
    const auto read = finish(read_docx(file, {}), sha256_hex(file), "https://example.org/files/report.docx", 10000, 10);
    CHECK_EQ(read.text, std::string("# 高雄港 report\n\n## Terminals\n\nSee [the annex](annex.pdf).\n\n1. First\n    1a) Inner\n2. Second\n- Point\n\n| Port |  |\n|---|---|\n| Kaohsiung | 4\\|2 |\n|  | 19 |\n\nAnnex at https://example.org/a_b."));
    CHECK_EQ(read.title, std::string("高雄港 report"));
    CHECK(read.titled && read.tables == 1);
    CHECK_EQ(read.links.size(), 2u);
    CHECK_EQ(read.links[0].url, std::string("https://example.org/a_b"));
    CHECK_EQ(read.links[1].url, std::string("https://example.org/files/annex.pdf"));
    // Where each one stood: the place in the text, and the item of the layout that carries it.
    const auto& span = *read.links[0].record.find("span");
    CHECK_EQ(py_len(read.text) - 1, static_cast<size_t>(span.integer("end")));
    const auto layout = json::parse(read.layout);
    const auto& item = layout.find("texts")->as_array().at(static_cast<size_t>(read.links[1].record.integer("layout_index")));
    CHECK_EQ(item.str("text") + " " + item.str("hyperlink"), std::string("the annex annex.pdf"));
    CHECK_EQ(layout.find("tables")->as_array()[0].find("data")->find("table_cells")->as_array()[1].integer("row_span"), 2);
    CHECK(read.layout.find("page foot") != std::string::npos && read.text.find("page foot") == std::string::npos);
}

TEST(unsafe_word_files_are_refused_before_they_are_read) {
    const auto good = para("text");
    const auto says = [](const std::string& file, const ArchiveLimits& limits = {}) { return refusal([&] { read_docx(file, limits); }); };
    CHECK_EQ(says(word(good)), std::string());
    CHECK(says("not a zip").find("not a ZIP") != std::string::npos);
    CHECK(says(zipped({{"a.xml", "<a/>"}})).find("no word/document.xml") != std::string::npos);
    CHECK(says(word(good, {{"../evil.xml", "<a/>"}})).find("unsafe") != std::string::npos);
    CHECK(says(word(good, {{"/etc/x", "a"}})).find("unsafe") != std::string::npos);
    CHECK(says(word(good, {{"twice.xml", "<a/>"}, {"twice.xml", "<a/>"}})).find("unsafe") != std::string::npos);
    CHECK(says(word(good, {{"word/x.xml", "<!DOCTYPE a [<!ENTITY b \"c\">]><a>&b;</a>"}})).find("DTD") != std::string::npos);
    CHECK(says(word(good, {{"bomb.bin", std::string(5 << 20, 'a')}}), {2000, 64 << 20, 100}).find("max_compression_ratio") != std::string::npos);
    CHECK(says(word(good), {2000, 100, 1000}).find("max_expanded_bytes") != std::string::npos);
    CHECK(says(word(good), {1, 1 << 20, 1000}).find("max_archive_entries") != std::string::npos);
    CHECK(says(zipped({{"[Content_Types].xml", "a"}, {"word/document.xml", "b"}}, 0120777UL << 16)).find("link") != std::string::npos);
    auto broken = word(good);
    broken[broken.size() / 2 - 40] = static_cast<char>(broken[broken.size() / 2 - 40] + 1);
    CHECK(!says(broken).empty());
}

TEST(columns_are_read_whole_with_bands_across_the_page_in_place) {
    const std::vector<Box> page{{10, 10, 590, 30}, {310, 50, 590, 90}, {10, 50, 290, 90}, {10, 100, 290, 140}, {310, 100, 590, 140}, {10, 180, 590, 220}};
    ReadingOrder order;
    CHECK(column_order(page, order, 600, 800) == (std::vector<size_t>{0, 2, 3, 1, 4, 5}));
    order.right_to_left = true;
    CHECK(column_order(page, order, 600, 800) == (std::vector<size_t>{0, 1, 4, 2, 3, 5}));
    order.cut = false;
    CHECK(column_order(page, order, 600, 800) == (std::vector<size_t>{0, 1, 2, 3, 4, 5}));
    // Boxes over each other are never dropped or repeated.
    order.cut = true;
    CHECK_EQ(column_order({{0, 0, 10, 10}, {5, 5, 15, 15}, {0, 0, 10, 10}}, order, 20, 20).size(), 3u);
    CHECK_THROWS(column_order({{5, 0, 1, 10}}, order, 20, 20));
    CHECK_THROWS(column_order({}, order, 0, 20));
}

TEST(a_pdf_becomes_headings_columns_tables_and_captions) {
    if (skipped(kPdfium, "PDFium")) return;
    std::string page = at(50, 740, "Port report", 22, "F2");
    for (int line = 0; line < 4; ++line) {
        page += at(50, 700 - line * 13, line == 3 ? "left column ends." : "The left column goes on with words");
        page += at(320, 700 - line * 13, line == 3 ? "right column ends." : "The right column has its own words");
    }
    page += at(50, 620, "Capacity", 15, "F2") + at(50, 600, "1. First point, on a line that is long enough to run across the gap between the columns") + at(50, 585, "2. Second point");
    page += "1 w ";
    for (const int y : {500, 520, 540}) page += "50 " + std::to_string(y) + " m 350 " + std::to_string(y) + " l S ";
    for (const int x : {50, 200, 350}) page += std::to_string(x) + " 500 m " + std::to_string(x) + " 540 l S ";
    page += at(60, 526, "Taiwan") + at(210, 526, "42") + at(60, 506, "Japan") + at(210, 506, "19");
    for (int i = 0; i < 6; ++i) page += std::to_string(60 + i * 40) + " 300 30 " + std::to_string(40 + i * 15) + " re f ";
    page += at(60, 280, "Figure 1: Port chart") + at(50, 200, "Read the annex at the site.");
    const auto annexed = pdf({page}, "<< /Type /Annot /Subtype /Link /Rect [80 195 130 212] /A << /S /URI /URI (https://example.org/annex) >> >>");
    const auto read = read_pdf(annexed);
    CHECK_EQ(read.text, std::string(
        "## Port report\n\nThe left column goes on with words The left column goes on with words The left column goes on with words left column ends.\n\n"
        "The right column has its own words The right column has its own words The right column has its own words right column ends.\n\n"
        "### Capacity\n\n1. First point, on a line that is long enough to run across the gap between the columns\n2. Second point\n\n| Taiwan | 42 |\n|---|---|\n| Japan | 19 |\n\nFigure 1: Port chart\n\nRead [the annex](https://example.org/annex) at the site."));
    CHECK_EQ(read.title, std::string("Port report"));
    CHECK(read.pages == 1 && read.tables == 1 && read.links.size() == 1);
    const auto layout = json::parse(read.layout);
    const auto& picture = layout.find("pictures")->as_array().at(0);
    const auto caption = picture.find("captions")->as_array().at(0).str("cref");
    CHECK_EQ(layout.find("texts")->as_array().at(std::stoul(caption.substr(caption.rfind('/') + 1))).str("text"), std::string("Figure 1: Port chart"));
    const auto& box = *picture.find("prov")->as_array()[0].find("bbox");
    CHECK(std::abs(box.find("l")->as_number() - 60) < 2 && std::abs(box.find("b")->as_number() - 500) < 2);
}

TEST(damaged_and_locked_pdfs_say_so) {
    if (skipped(kPdfium, "PDFium")) return;
    CHECK(refusal([] { read_pdf("%PDF-1.7 nothing"); }).find("does not open") != std::string::npos);
    CHECK(refusal([] { read_pdf(pdf({"0 0 10 10 re f"})); }).find("no text") != std::string::npos);
    CHECK(refusal([] { Pdfium wrong("/usr/lib64/libz.so.1"); }).find("pdfium_library") != std::string::npos);
    CHECK(refusal([] { Pdfium missing("/nowhere/libpdfium.so"); }).find("cannot be loaded") != std::string::npos);
}

TEST(scanned_pages_are_read_with_their_boxes_whichever_way_up_they_are) {
    if (skipped(kPdfium, "PDFium") || skipped(kTesseract, "Tesseract")) return;
    const Pdfium library(kPdfium);
    const Tesseract reader(kTesseract, kTessdata);
    // A page drawn as a picture, as a scanner gives it.
    const auto page = pdf({at(60, 700, "THE PORT AUTHORITY REPORT", 24) + at(60, 640, "Capacity grew to 42 in 2026", 18)});
    const auto scan = Pdf(library, page).draw(0, 2, 10000000);
    ScanRules rules;
    rules.languages = {"eng"};
    rules.scale = 2;
    const auto lines = reader.scan(scan, {0, 0, 0, 0}, rules);
    CHECK_EQ(lines.size(), 2u);
    CHECK_EQ(lines.at(0).text, std::string("THE PORT AUTHORITY REPORT"));
    CHECK(lines[0].ocr && lines[0].confidence > 0.7 && std::abs(lines[0].box.left - 60) < 3 && std::abs(lines[0].box.bottom - 100) < 4);
    const auto words = reader.read(scan, {"eng"}, 11, Tesseract::Level::word);
    CHECK_EQ(words.at(1).text, std::string("PORT"));
    CHECK(refusal([&] { reader.read(scan, {"nope"}, 3, Tesseract::Level::line); }).find("language files") != std::string::npos);
    CHECK_EQ(reader.decode(png(scan)).rgb == scan.rgb, true);
    CHECK(refusal([&] { reader.decode("\x89PNG\r\n\x1a\nbroken"); }).find("decoded") != std::string::npos);
}

TEST(boxes_come_back_from_a_turned_page) {
    const Box box{10, 20, 40, 30};
    for (const int degrees : {0, 90, 180, 270}) {
        const auto back = unturned(turned(box, degrees, 100, 200), degrees, 100, 200);
        CHECK(back.left == 10 && back.top == 20 && back.right == 40 && back.bottom == 30);
    }
    // The first line of a page that stands on its head is at its foot.
    PageContent page;
    page.width = 100;
    page.height = 200;
    page.turn = 180;
    page.pieces = {{"second", {10, 20, 90, 30}, 10}, {"first", {10, 100, 90, 110}, 10}};
    CHECK_EQ(markdown(lay_out({page}, {})), std::string("first\n\nsecond"));
    // Upright letters in columns are read from the right.
    page.turn = 0;
    page.pieces = {{"左", {10, 20, 20, 150}, 10}, {"右", {60, 20, 70, 150}, 10}};
    for (auto& piece : page.pieces) piece.vertical = true;
    CHECK_EQ(markdown(lay_out({page}, {})), std::string("右\n\n左"));
    const Picture small{2, 1, "abcdef"};
    CHECK_EQ(turned(small, 90).rgb, std::string("abcdef"));
    CHECK_EQ(turned(small, 180).rgb, std::string("defabc"));
    CHECK_EQ(turned(turned(small, 90), 270).rgb, small.rgb);
}

TEST(text_read_by_ocr_joins_the_pages_own) {
    PageContent page;
    page.width = page.height = 100;
    page.pieces = {{"own words", {10, 10, 60, 20}, 10}};
    const std::vector<Piece> read{{"0wn w0rds", {10, 10, 60, 20}, 10}, {"in the picture", {10, 60, 80, 70}, 10}};
    auto beside = page;
    join_ocr(beside, read, false);
    CHECK_EQ(beside.pieces.size(), 2u);
    CHECK_EQ(beside.pieces.back().text, std::string("in the picture"));
    join_ocr(page, read, true);
    CHECK_EQ(page.pieces.front().text, std::string("0wn w0rds"));
}

TEST(pictures_are_known_by_their_own_header) {
    const auto real = png({3, 2, std::string(18, 'x')});
    const auto head = picture_header(real);
    CHECK(head && head->type == "image/png" && head->width == 3 && head->height == 2 && !head->animated);
    // An animation says so in a chunk before the pixels.
    auto moving = real;
    moving.insert(33, std::string("\0\0\0\x08" "acTL\0\0\0\x02\0\0\0\0", 16) + "crc!");
    CHECK(picture_header(moving)->animated);
    using namespace std::string_literals;
    const auto jpeg = picture_header("\xFF\xD8\xFF\xE0\0\x04zz\xFF\xC2\0\x0B\x08\x01\0\x02\0\x03zzzz"s);
    CHECK(jpeg && jpeg->type == "image/jpeg" && jpeg->width == 512 && jpeg->height == 256);
    const auto webp = picture_header(std::string("RIFF\0\0\0\0WEBPVP8X\x0A\0\0\0\x02\0\0\0\x0F\0\0\x07\0\0", 30));
    CHECK(webp && webp->type == "image/webp" && webp->width == 16 && webp->height == 8 && webp->animated);
    CHECK(!picture_header("GIF89a"));
    CHECK(!picture_header(real.substr(0, 20)));
    const auto limits = json::parse(R"({"max_image_bytes": 1000, "max_pixels": 100, "min_width": 2, "min_height": 2, "image_types": ["image/png"]})");
    CHECK_EQ(check_picture(real, limits).width, 3);
    auto bomb = real;
    bomb[18] = '\x7F';  // says it is 32,515 pixels wide
    CHECK(refusal([&] { check_picture(bomb, limits); }).find("max_pixels exceeded") != std::string::npos);
    CHECK(refusal([&] { check_picture(moving, limits); }).find("animated") != std::string::npos);
    CHECK(refusal([&] { check_picture("text", limits); }).find("no PNG") != std::string::npos);
    CHECK(refusal([&] { check_picture(png({1, 1, "xxx"}), limits); }).find("smaller") != std::string::npos);
    CHECK(refusal([&] { check_picture(std::string(2000, 'x'), limits); }).find("max_image_bytes") != std::string::npos);
}

TEST(document_settings_are_strict_and_have_a_digest) {
    const auto base = std::string("schema = \"ghimera.native-documents/1\"\nbubblewrap = \"/usr/bin/bwrap\"\nwork_directory = \"/work\"\n");
    const auto said = [&](const std::string& more) { return why([&] { read_document_settings(toml_to_json(base + more)); }); };
    CHECK_EQ(said(""), std::string());
    CHECK(said("max_page = 3").find("documents.max_page: is not a field here") != std::string::npos);
    CHECK(said("pdfium_library = \"lib/libpdfium.so\"").find("documents.pdfium_library") != std::string::npos);
    CHECK(said("tesseract_languages = [\"eng\"]").find("tesseract_library") != std::string::npos);
    CHECK(said("max_workers = 0").find("documents.max_workers") != std::string::npos);
    CHECK(said("[ocr]\nlanguages = [\"eng\"]").find("documents.ocr.languages") != std::string::npos);
    const auto tess = std::string("tesseract_library = \"/l/libtesseract.so\"\ntessdata_directory = \"/t\"\ntesseract_languages = [\"eng\"]\n");
    CHECK_EQ(said(tess + "[ocr]\nlanguages = [\"eng\"]"), std::string());
    CHECK(said(tess + "[ocr]\nlanguages = [\"eng\"]\norientation = \"detect\"").find("needs osd") != std::string::npos);
    CHECK(said(tess + "[ocr]\nlanguages = [\"eng\"]\nmode = \"layout_regions\"").find("requires page_models") != std::string::npos);
    const auto models = std::string("[page_models]\nlayout = \"/m/layout.onnx\"\nlayout_config = \"/m/config.json\"\n");
    CHECK(said(models).find("does not pin: /m/layout.onnx") != std::string::npos);
    std::string pins;
    for (const char* file : {"/m/layout.onnx", "/m/config.json"}) pins += std::string("[[files]]\npath = \"") + file + "\"\nsha256 = \"" + std::string(64, 'a') + "\"\nsize_bytes = 5\n";
    if (inference_version().empty()) {
        CHECK(said(pins + models).find("onnxruntime is not part of this program") != std::string::npos);
    } else {
        CHECK(said(pins + models).find("needs pdfium_library") != std::string::npos);
        CHECK_EQ(said("pdfium_library = \"/lib/pdfium.so\"\n" + pins + models), std::string());
    }
    CHECK(said(pins + models + "engine = \"torch\"\n").find("documents.page_models.engine") != std::string::npos);
    CHECK(said(pins + models + "revision = \"main\"\n").find("documents.page_models.revision") != std::string::npos);
    const auto digest = [&](const std::string& more) { return sha256_hex(json::dump(read_document_settings(toml_to_json(base + more)).record)); };
    CHECK_EQ(digest(""), digest("max_pages = 200"));
    CHECK(digest("") != digest("max_pages = 201"));
}

TEST(a_plain_download_is_taken_as_a_pdf_only_where_the_settings_say_so) {
    const auto media = json::parse(R"({"schema": "ghimera.document-media/1", "pdf_download_types": ["application/octet-stream"]})");
    const auto found = resolve_media("Application/Octet-Stream; x=1", "%PDF-1.7", media);
    CHECK_EQ(found.type, std::string("application/pdf"));
    CHECK_EQ(found.evidence.str("method") + " " + found.evidence.str("declared_content_type"), std::string("pdf_header_at_start Application/Octet-Stream; x=1"));
    // The digest Python's DocumentMediaConfig.content_digest gives.
    CHECK_EQ(found.evidence.str("config_digest"), sha256_hex(R"({"schema":"ghimera.document-media/1","pdf_download_types":["application/octet-stream"]})"));
    CHECK_EQ(resolve_media("application/pdf", "%PDF-1.7", media).evidence.str("method"), std::string("declared"));
    CHECK_THROWS(resolve_media("binary/octet-stream", "%PDF-1.7", media));
    CHECK_THROWS(resolve_media("application/octet-stream", "PK", media));
    CHECK_THROWS(resolve_media("text/html", "%PDF-1.7", {}));
    CHECK(resolve_media("application/x-pdf", "%PDF-1.7", {}).evidence.is_null());
}

TEST(documents_are_opened_in_a_locked_down_child) {
    if (skipped(kBwrap, "bubblewrap") || skipped(kPdfium, "PDFium")) return;
    Documents documents(settings("layouts_directory = \"" + temp_dir() + "/layouts\"\nmax_pages = 2\ntimeout_seconds = 20.0"));
    const auto page = pdf({at(50, 700, "Port report", 20) + at(50, 660, "Capacity grew to 42 in 2026, see https://example.org/annex.pdf for more.")});
    const auto read = documents.read({"https://example.org/report.pdf", "application/pdf", page});
    CHECK_EQ(read.str("text"), std::string("## Port report\n\nCapacity grew to 42 in 2026, see https://example.org/annex.pdf for more."));
    const auto& parse = *read.find("document_parse");
    CHECK_EQ(parse.str("config_digest"), documents.digest());
    CHECK_EQ(parse.str("source_sha256"), sha256_hex(page));
    CHECK(parse.str("parser_revision").find("ghimera-native-documents/1+pdfium@sha256:") == 0 && parse.integer("page_count") == 1);
    const auto kept = json::parse(read_file(documents.settings().layouts + "/" + parse.str("layout_sha256") + ".json"));
    CHECK_EQ(kept.find("references")->as_array().at(0).str("target_url"), std::string("https://example.org/annex.pdf"));
    CHECK_EQ(sha256_hex(kept.find("document_layout")->str("docling_json")), parse.str("layout_sha256"));
    // A file's own fault is said, and the next file is read as if nothing happened.
    CHECK(refusal([&] { documents.read({"https://example.org/x.pdf", "application/pdf", "%PDF-1.7 broken"}); }).find("does not open") != std::string::npos);
    CHECK(refusal([&] { documents.read({"https://example.org/x.pdf", "application/pdf", pdf({"", "", ""})}); }).find("max_pages") != std::string::npos);
    CHECK(refusal([&] { documents.read({"https://example.org/x.docx", kDocxType, zipped({{"a", "b"}})}); }).find("word/document.xml") != std::string::npos);
    CHECK_EQ(documents.pdf_text(page).str("text"), std::string("Port report\nCapacity grew to 42 in 2026, see https://example.org/annex.pdf for more."));
    // One child for each file, and none left behind.
    CHECK(std::filesystem::is_empty(documents.settings().work_directory));
}

TEST(the_child_has_no_network_and_no_files) {
    if (skipped(kBwrap, "bubblewrap") || skipped(kPdfium, "PDFium")) return;
    Documents documents(settings());
    // Seen from inside: the test binary answers this operation only for tests.
    const auto seen = documents.ask("look_around", json::Value::object());
    CHECK_EQ(seen.integer("interfaces"), 1);  // its own loopback
    CHECK(!seen.find("home")->as_bool() && !seen.find("writes")->as_bool() && seen.integer("memory_mb") == 1536);
}

TEST(engine_files_are_the_ones_pinned) {
    if (skipped(kPdfium, "PDFium")) return;
    const auto copy = temp_dir() + "/libpdfium.so";
    std::filesystem::copy_file(kPdfium, copy);
    const auto pinned = [&](const std::string& sha) {
        return toml_to_json("schema = \"ghimera.native-documents/1\"\nbubblewrap = \"/bin/sh\"\nwork_directory = \"/work\"\npdfium_library = \"" + copy + "\"\n[[files]]\npath = \"" + copy + "\"\nsha256 = \"" + sha +
                            "\"\nsize_bytes = " + std::to_string(std::filesystem::file_size(copy)) + "\n");
    };
    CHECK(why([&] { Documents(pinned(std::string(64, 'a'))); }).find("is not the one pinned") != std::string::npos);
    const auto right = pinned(sha256_hex(read_file(copy)));
    CHECK_EQ(why([&] { Documents{right}; }), std::string());
    const EngineFiles files(read_document_settings(right));
    files.check();
    write_file_atomic(copy, "something else");
    CHECK(why([&] { files.check(); }).find("changed while the collector runs") != std::string::npos);
}

TEST(a_watch_reads_pdf_and_word_files_without_python) {
    if (skipped(kBwrap, "bubblewrap") || skipped(kPdfium, "PDFium")) return;
    Documents documents(settings());
    struct Net : Transport {
        std::map<std::string, Response> pages;
        Response get(const FetchRequest& request) override {
            Response r = pages.contains(request.url) ? pages[request.url] : Response{};
            if (!r.status) r.status = 404;
            r.url = r.final_url = request.url;
            return r;
        }
        std::string impersonation(const std::string&) const override { return "none"; }
    } net;
    const auto serve = [&](const std::string& url, const std::string& type, const std::string& body) {
        Response r;
        r.status = 200;
        r.headers["content-type"] = type;
        r.body = body;
        net.pages[url] = r;
    };
    const auto report = pdf({at(50, 700, "Port report", 20) + at(50, 660, "Capacity grew to 42.")});
    serve("https://site.test/a.pdf", "application/pdf", report);
    serve("https://site.test/b.docx", kDocxType, word(para("Harbour plan") + para("Dredging starts in May.")));
    State state(temp_dir() + "/state", true);
    double clock = 1796808000.0;
    Pacer pacer(state, 4, [&] { return clock; }, [&](double s) { clock += s; }, 11, 1e9);
    Decisions decisions;
    decisions.load_toml("schema = \"ghimera.decisions/1\"\n[[decision]]\nid = \"t\"\nsources = [\"outlet_fetch\"]\nhosts = [\"site.test\"]\ndecision = \"collect\"\nrobots = \"obey\"\n");
    RunnerOptions options;
    options.egress = "node";
    options.robots = std::make_shared<RobotsCache>();
    options.documents = &documents;
    const auto run = [&](const std::string& id, const std::string& site) {
        const auto spec = load_spec_toml("schema = \"ghimera.watch/2\"\nwatch_id = \"" + id + "\"\ntitle = \"Docs\"\nrecord_source = \"outlet_fetch\"\nschedule = \"*/30 * * * *\"\n[[sites]]\nsite_id = \"s\"\nhosts = [\"site.test\"]\n" + site);
        return Runner(net, state, pacer, decisions, options).run(spec, "run-" + id);
    };
    const auto seeds = std::string("seeds = [{ url = \"https://site.test/a.pdf\", kind = \"item\" }, { url = \"https://site.test/b.docx\", kind = \"item\" }]\n");
    const auto with = run("structured", "document_config_sha256 = \"" + documents.digest() + "\"\n" + seeds);
    CHECK_EQ(with.items.size(), 2u);
    for (const auto& item : with.items) {
        const auto& parse = *item.find("provider_record")->find("document_parse");
        CHECK_EQ(parse.str("config_digest"), documents.digest());
        CHECK_EQ(item.str("text"), std::string(parse.str("pipeline") == "docx" ? "Harbour plan\n\nDredging starts in May." : "## Port report\n\nCapacity grew to 42."));
    }
    // Without a document policy a PDF still gives its plain text.
    const auto plain = run("plain", "seeds = [{ url = \"https://site.test/a.pdf\", kind = \"item\" }]\n");
    CHECK_EQ(plain.items.size(), 1u);
    CHECK_EQ(plain.items.at(0).str("text"), std::string("Port report\nCapacity grew to 42."));
    decisions.load_toml("schema = \"ghimera.decisions/1\"\n[[decision]]\nid = \"publisher\"\nsources = [\"web_news\"]\nhosts = [\"site.test\"]\ndecision = \"collect\"\nrobots = \"obey\"\n");
    const auto publisher = load_spec_toml(R"(schema = "ghimera.watch/2"
watch_id = "pdf-publisher"
title = "Reports"
record_source = "web_news"
schedule = "0 1 * * *"
publisher_articles = true
[[sites]]
site_id = "news"
hosts = ["site.test"]
seeds = [{url = "https://site.test/a.pdf", kind = "item"}]
[sites.extraction]
min_body_chars = 10
)");
    const auto published = Runner(net, state, pacer, decisions, options).run(publisher, "publisher-report");
    CHECK_EQ(published.items.size(), 1u);
    CHECK_EQ(published.items.at(0).str("text"), plain.items.at(0).str("text"));
}

TEST(a_known_pdf_is_checked_against_what_it_must_hold) {
    if (skipped(kBwrap, "bubblewrap") || skipped(kPdfium, "PDFium")) return;
    const auto dir = temp_dir();
    write_file_atomic(dir + "/documents.toml", "schema = \"ghimera.native-documents/1\"\nbubblewrap = \"" + kBwrap + "\"\nwork_directory = \"" + dir + "/helpers\"\npdfium_library = \"" + kPdfium + "\"\n");
    write_file_atomic(dir + "/known.pdf", pdf({at(50, 700, "This section comes first.") + at(50, 600, "The second section examines 42.")}));
    const auto check = [&](const std::string& expected, const std::string& into) {
        write_file_atomic(dir + "/expected.json", expected);
        std::ostringstream out;
        const auto code = document_command({"check", "--documents", dir + "/documents.toml", "--pdf", dir + "/known.pdf", "--source-url", "https://example.org/known.pdf", "--expectations", dir + "/expected.json",
                                            "--output-directory", dir + "/" + into}, out);
        return std::to_string(code) + out.str();
    };
    const std::string good = R"({"schema": "chimera.pdf-expectations/1", "required_text": ["42"], "ordered_text": ["comes first.", "second section"], "page_count": 1, "minimum_table_count": 0})";
    const auto report = json::parse(check(good, "one").substr(1));
    CHECK_EQ(report.str("schema") + " " + report.find("parse")->str("pipeline"), std::string("chimera.pdf-acceptance/1 native"));
    CHECK_EQ(read_file(dir + "/one/source.pdf"), read_file(dir + "/known.pdf"));
    CHECK(why([&] { check(good, "one"); }).find("another check") != std::string::npos);
    CHECK(why([&] { check(replace_all(good, "\"42\"", "\"43\""), "two"); }).find("missing: 43") != std::string::npos);
    CHECK(why([&] { check(replace_all(good, "[\"comes first.\", \"second section\"]", "[\"second section\", \"comes first.\"]"), "three"); }).find("too early") != std::string::npos);
    CHECK(why([&] { check(replace_all(good, "\"page_count\": 1", "\"page_count\": 2"), "four"); }).find("1 pages") != std::string::npos);
    CHECK(why([&] { check(replace_all(good, "count\": 0", "count\": 1"), "five"); }).find("0 tables") != std::string::npos);
    std::ostringstream out;
    CHECK_EQ(document_command({"pages", "--documents", dir + "/documents.toml", "--file", dir + "/known.pdf", "--scale", "0.5", "--keep", dir + "/pages"}, out), 0);
    CHECK_EQ(picture_header(read_file(dir + "/pages/page-1.png"))->width, 300);
}

TEST(files_from_this_disk_are_read_only_as_named_and_only_where_allowed) {
    const auto dir = std::filesystem::canonical(temp_dir()).string();
    make_dirs(dir + "/open/sub");
    make_dirs(dir + "/shut");
    for (const auto* name : {"/open/sub/a.pdf", "/shut/b.pdf"}) write_file_atomic(dir + name, "%PDF-1.7 text");
    std::filesystem::create_symlink(dir + "/shut", dir + "/open/way");
    std::filesystem::create_symlink(dir + "/shut/b.pdf", dir + "/open/link.pdf");
    const LocalInputs inputs(toml_to_json("schema = \"ghimera.local-inputs/1\"\nallowed_roots = [\"" + dir + "/open\"]\nmax_input_bytes = 100\n"));
    const auto sha = sha256_hex("%PDF-1.7 text");
    const auto said = [&](const std::string& path, const std::string& digest) {
        try { inputs.read({path, digest, "application/pdf"}); } catch (const GhimeraRefused& e) { return e.code() + ": " + e.detail(); }
        return std::string();
    };
    const auto read = inputs.read({dir + "/open/sub/a.pdf", sha, "application/pdf"});
    CHECK_EQ(read.bytes, std::string("%PDF-1.7 text"));
    CHECK_EQ(read.evidence.str("source_id"), "urn:ghimera:local:" + sha);
    CHECK(json::dump(read.evidence).find(dir) == std::string::npos);
    CHECK(said(dir + "/open/sub/a.pdf", std::string(64, 'a')).find("SHA-256 differs") != std::string::npos);
    CHECK(said(dir + "/shut/b.pdf", sha).find("allowed_roots") != std::string::npos);
    CHECK(said(dir + "/open/../shut/b.pdf", sha).find("allowed_roots") != std::string::npos);
    CHECK(said(dir + "/open/way/b.pdf", sha).find("is a link") != std::string::npos);
    CHECK(said(dir + "/open/link.pdf", sha).find("is a link") != std::string::npos);
    write_file_atomic(dir + "/open/big.pdf", std::string(101, 'x'));
    CHECK(said(dir + "/open/big.pdf", sha).find("bound_exceeded") == 0);
    CHECK_THROWS(LocalInputs(json::parse(R"({"schema": "ghimera.local-inputs/1", "allowed_roots": ["/"], "max_input_bytes": 5})")));
    CHECK_THROWS(read_local_documents(json::parse(R"([{"path": "relative.pdf", "sha256": ")" + sha + R"(", "content_type": "application/pdf"}])"), "documents"));
}
