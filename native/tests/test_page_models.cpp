// What stands around the page models, with their answers made up: which parts a page has, how a
// table's tags become rows and columns, and how a map of the text becomes lines.
#include <array>
#include <cmath>
#include <map>

#include "made_documents.hpp"
#include "page_models.hpp"
#include "testing.hpp"

using namespace ghn::docs;

namespace {

struct Answers : ModelRunner {
    std::map<std::string, std::function<std::vector<Tensor>(const std::vector<Tensor>&)>> of;
    std::vector<Tensor> run(const std::string& file, const std::vector<Tensor>& inputs) override { return of.at(file)(inputs); }
};

Tensor tensor(std::vector<long long> shape, std::vector<float> values) { return {std::move(shape), std::move(values)}; }

Piece piece(const std::string& text, Box box) {
    Piece p;
    p.text = text;
    p.box = box;
    p.size = box.height();
    return p;
}

std::vector<int> bytes(const Picture& p) {
    std::vector<int> out;
    for (const char c : p.rgb) out.push_back(static_cast<unsigned char>(c));
    return out;
}

bool near(double a, double b, double by) { return std::abs(a - b) <= by; }

const std::string kTableConfig = R"({"dataset_wordmap": {"word_map_tag": {"<pad>": 0, "<unk>": 1, "<start>": 2, "<end>": 3, "ecel": 4, "fcel": 5, "lcel": 6, "ucel": 7, "xcel": 8, "nl": 9, "ched": 10, "rhed": 11, "srow": 12}},
    "dataset": {"image_normalization": {"mean": [0.5, 0.5, 0.5], "std": [0.25, 0.25, 0.25]}, "resized_image": 8}, "predict": {"max_steps": 40}})";

}  // namespace

TEST(pictures_are_made_smaller_and_larger_as_the_models_were_taught) {
    Picture p{5, 4, ""};
    for (int i = 0; i < 60; ++i) p.rgb += static_cast<char>(i * 4);
    // What Pillow's and OpenCV's bilinear resizing give for the same picture.
    CHECK(bytes(resized(p, 3, 2, true)) == (std::vector<int>{48, 52, 56, 67, 71, 75, 86, 90, 94, 142, 146, 150, 161, 165, 169, 180, 184, 188}));
    CHECK(bytes(resized(p, 3, 2, false)) == (std::vector<int>{34, 38, 42, 54, 58, 62, 74, 78, 82, 154, 158, 162, 174, 178, 182, 194, 198, 202}));
    const std::vector<int> first{0, 4, 8, 5, 9, 13, 13, 17, 21, 20, 24, 28, 28, 32, 36, 35, 39, 43, 43, 47, 51, 48, 52, 56};
    for (const bool smooth : {true, false}) {
        auto larger = bytes(resized(p, 8, 6, smooth));
        larger.resize(first.size());
        CHECK(larger == first);
    }
}

TEST(the_parts_a_layout_model_names_decide_what_a_page_says) {
    const auto labels = layout_labels(R"({"id2label": {"0": "Caption", "3": "List-item", "5": "Page-header", "6": "Picture", "7": "Section-header", "8": "Table", "9": "Text", "15": "Form"}})");
    CHECK_EQ(labels.at(3) + " " + labels.at(7), std::string("list_item section_header"));
    PageModels models;
    models.layout = "layout";
    Answers runner;
    runner.of["layout"] = [](const std::vector<Tensor>& in) {
        CHECK(in[0].shape == (std::vector<long long>{1, 3, 640, 640}) && in[0].values[0] == 1.0F);
        CHECK(in[1].values == (std::vector<float>{200, 400}));
        // On a picture of 200 by 400; the page is 100 by 200 points.
        return std::vector<Tensor>{tensor({1, 9}, {7, 9, 9, 6, 0, 8, 6, 3, 9}),
            tensor({1, 9, 4}, {20, 20, 180, 40, 20, 50, 180, 120, 22, 52, 178, 118, 20, 130, 180, 200, 20, 205, 180, 220, 20, 240, 180, 300, 20, 241, 180, 300, 20, 310, 180, 330, 20, 340, 180, 360}),
            tensor({1, 9}, {0.9F, 0.9F, 0.6F, 0.8F, 0.8F, 0.9F, 0.92F, 0.7F, 0.1F})};
    };
    PageContent page;
    page.width = 100;
    page.height = 200;
    page.pieces = {piece("Small heading", {11, 11, 80, 18}), piece("One paragraph", {11, 26, 80, 34}), piece("with a wide gap in it.", {11, 48, 80, 56}), piece("Chart of ports", {11, 103, 80, 109}),
                   piece("Port", {12, 122, 40, 130}), piece("42", {60, 122, 70, 130}), piece("A point", {12, 156, 60, 163}), piece("Left over", {12, 175, 60, 183})};
    page.regions = clean_parts(find_parts(runner, models, labels, Picture{200, 400, std::string(200 * 400 * 3, '\xFF')}, 100, 200), 100, 200);
    CHECK_EQ(page.regions.size(), 6u);  // the paragraph once, no picture over the table, nothing unlikely
    for (auto& region : page.regions)
        if (region.part == Part::table) region.table = match_table({{0, 0, 1, 1, "", true, {10, 120, 50, 135}}, {0, 1, 1, 1, "", false, {50, 120, 90, 135}}}, region.box, page.pieces);
    const auto read = finish(lay_out({page}, {}), std::string(64, 'a'), "https://example.org/a.pdf", 10000, 10);
    CHECK_EQ(read.text, std::string("## Small heading\n\nOne paragraph with a wide gap in it.\n\nChart of ports\n\n| Port | 42 |\n|---|---|\n\n- A point\n\nLeft over"));
    const auto layout = ghn::json::parse(read.layout);
    CHECK_EQ(layout.find("pictures")->as_array().at(0).find("captions")->size(), 1u);
    CHECK_THROWS(layout_labels("{}"));
}

TEST(a_table_s_tags_become_rows_and_columns) {
    const auto words = read_table_words(kTableConfig);
    PageModels models;
    models.table_encoder = "encoder";
    models.table_decoder = "decoder";
    models.table_boxes = "boxes";
    // A head over two columns, a cell over two rows, and one empty cell. The third row's lcel after a ucel cannot be.
    const std::vector<std::string> said{"ched", "xcel", "ched", "nl", "fcel", "fcel", "fcel", "nl", "ucel", "lcel", "ecel", "nl", "<end>"};
    Answers runner;
    runner.of["encoder"] = [](const std::vector<Tensor>& in) {
        CHECK_EQ(in[0].values.at(0), 2.0F);
        return std::vector<Tensor>{tensor({1}, {7}), tensor({1}, {8})};
    };
    runner.of["decoder"] = [&](const std::vector<Tensor>& in) {
        const auto step = in[1].values.size() - 1;
        CHECK(in[0].values[0] == 8 && in[1].values[0] == 2);
        std::vector<float> scores(13);
        scores[static_cast<size_t>(words.ids.at(said.at(step)))] = 1;
        return std::vector<Tensor>{tensor({1, 13}, scores), tensor({1, 1}, {static_cast<float>(step)})};
    };
    std::vector<float> marks;
    runner.of["boxes"] = [&](const std::vector<Tensor>& in) {
        marks = in[1].values;
        std::vector<float> at;
        // The head's box in two halves, then the others in order: centre and size.
        for (const auto& [x, y, w] : std::vector<std::array<float, 3>>{{0.1F, 0.1F, 0.2F}, {0.5F, 0.1F, 0.2F}, {0.8F, 0.1F, 0.3F}, {0.15F, 0.6F, 0.3F}, {0.45F, 0.4F, 0.2F}, {0.8F, 0.4F, 0.3F}, {0.45F, 0.8F, 0.2F}, {0.8F, 0.8F, 0.3F}}) at.insert(at.end(), {x, y, w, 0.2F});
        return std::vector<Tensor>{tensor({8, 3}, std::vector<float>(24)), tensor({8, 4}, at)};
    };
    const auto read = read_table(runner, models, words, Picture{2, 2, std::string(12, '\xFF')});
    CHECK_EQ(join(read.tags, " "), std::string("ched lcel ched nl fcel fcel fcel nl ucel fcel ecel nl"));
    CHECK(marks == (std::vector<float>{1, 2, 3, 5, 6, 7, 10, 11}));
    CHECK_EQ(read.boxes.size(), 7u);
    CHECK(near(read.boxes[0].left, 0, 1e-6) && near(read.boxes[0].right, 0.6, 1e-6));
    const Box table{100, 100, 200, 200};
    std::vector<Piece> pieces{piece("Port size", {110, 105, 140, 115}), piece("Year", {170, 105, 190, 115}), piece("Taiwan", {101, 155, 120, 165}), piece("42", {140, 135, 150, 145}), piece("2026", {170, 135, 190, 145}),
                              piece("19", {140, 175, 150, 185}), piece("late", {164, 191, 190, 199}), piece("outside", {10, 10, 60, 20})};
    const auto item = match_table(table_cells(read, table), table, pieces);
    CHECK_EQ(item.rows, 3);
    CHECK_EQ(item.columns, 3);
    CHECK_EQ(item.cells.size(), 7u);
    CHECK(item.cells[0].columns == 2 && item.cells[0].header && item.cells[0].text == "Port size");
    CHECK(item.cells[2].rows == 2 && item.cells[2].text == "Taiwan" && !item.cells[2].header);
    CHECK_EQ(item.cells[5].text, std::string("19"));
    CHECK_EQ(item.cells[6].text, std::string("late"));  // below its cell, put in by the nearest row and column
    CHECK(pieces.size() == 1 && pieces[0].text == "outside");
    CHECK_THROWS(read_table_words("{}"));
}

TEST(a_map_of_the_text_becomes_lines) {
    Tensor map{{1, 1, 64, 96}, std::vector<float>(64 * 96)};
    const double c = std::cos(M_PI / 9), s = std::sin(M_PI / 9);
    for (int y = 0; y < 64; ++y) for (int x = 0; x < 96; ++x) {
        auto& v = map.values[static_cast<size_t>(y * 96 + x)];
        if (x >= 10 && x <= 50 && y >= 8 && y <= 14) v = 0.8F;
        if (std::abs((x - 60) * c + (y - 40) * s) <= 18 && std::abs((y - 40) * c - (x - 60) * s) <= 5) v = 0.95F;
        if (x >= 80 && x <= 90 && y >= 5 && y <= 9) v = 0.35F;
    }
    // What RapidOCR's own code gives for this map; its polygons are cut to whole pixels, three of which here are one of the map's.
    const double level[4][2] = {{15, 9}, {165, 9}, {165, 60}, {15, 60}}, turned[4][2] = {{118, 59}, {267, 114}, {242, 181}, {93, 126}};
    const auto boxes = line_boxes(map, 288, 192);
    CHECK_EQ(boxes.size(), 2u);
    for (size_t i = 0; i < 4; ++i) {
        CHECK(near(boxes.at(0).x[i], level[i][0], 3) && near(boxes[0].y[i], level[i][1], 3));
        CHECK(near(boxes.at(1).x[i], turned[i][0], 6) && near(boxes[1].y[i], turned[i][1], 6));
    }
    CHECK(near(boxes[0].score, 0.7, 0.03) && near(boxes[1].score, 0.724, 0.1));

    const auto keys = recognition_keys("港\n口\r\n4\n");
    CHECK_EQ(join(keys, "|"), std::string("|港|口|4| "));
    Tensor letters{{1, 7, 5}, std::vector<float>(35)};
    const std::pair<size_t, float> best[7] = {{0, 0.9F}, {1, 0.8F}, {1, 0.7F}, {0, 0.9F}, {1, 0.6F}, {4, 0.5F}, {3, 0.9F}};
    for (size_t t = 0; t < 7; ++t) letters.values[t * 5 + best[t].first] = best[t].second;
    const auto [text, sure] = decode_line(letters, keys);
    CHECK_EQ(text, std::string("港港 4"));
    CHECK(near(sure, 0.7, 1e-5));

    // A whole picture: one line, found upside down, set right and placed on its page.
    PageModels models;
    models.detection = "find";
    models.turning = "turn";
    models.recognition = "read";
    Answers runner;
    runner.of["find"] = [&](const std::vector<Tensor>& in) {
        CHECK(in[0].shape == (std::vector<long long>{1, 3, 736, 1088}));
        Tensor found{{1, 1, 736, 1088}, std::vector<float>(736 * 1088)};
        for (size_t y = 100; y < 140; ++y) for (size_t x = 200; x < 800; ++x) found.values[y * 1088 + x] = 0.9F;
        return std::vector<Tensor>{found};
    };
    runner.of["turn"] = [](const std::vector<Tensor>& in) {
        CHECK(in[0].shape == (std::vector<long long>{1, 3, 48, 192}));
        return std::vector<Tensor>{tensor({1, 2}, {0.02F, 0.98F})};
    };
    std::vector<float> seen;
    runner.of["read"] = [&](const std::vector<Tensor>& in) { seen = in[0].values; return std::vector<Tensor>{letters}; };
    Picture picture{300, 200, std::string(300 * 200 * 3, '\0')};
    for (size_t i = 0; i < 300 * 32 * 3; ++i) picture.rgb[i] = '\xFF';  // white above the middle of the line
    const auto lines = read_lines(runner, models, keys, picture, {0, 0, 150, 100});
    CHECK_EQ(lines.size(), 1u);
    CHECK(lines[0].ocr && lines[0].text == "港港 4" && near(lines[0].box.left, 23, 2) && near(lines[0].box.right, 115, 2) && near(lines[0].box.top, 9.5, 2));
    CHECK(seen.at(0) < 0 && seen.at(seen.size() / 3 / 48 * 47) > 0);  // black is at the top once it is the right way up
    models.text_score = 0.8;
    CHECK(read_lines(runner, models, keys, picture, {0, 0, 150, 100}).empty());
}
