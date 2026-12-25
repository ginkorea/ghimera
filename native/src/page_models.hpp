// Everything around the neural models that find a page's parts, rebuild its tables and read scanned
// lines, except the engine that runs them: the pictures they are given, what their numbers mean, and
// the text put into place. The engine is behind ModelRunner; this program has none, and
// [page_models] of the --documents file is refused by its name once its files are found pinned
// (after docling's layout clean-up, TableFormer's decoding and RapidOCR's).
#pragma once
#include <functional>
#include <map>
#include <string>
#include <vector>

#include "pdf_layout.hpp"
#include "raster.hpp"

namespace ghn::docs {

struct Tensor {
    std::vector<long long> shape;
    std::vector<float> values;  // also of whole numbers; none here comes near the 2^24 a float holds exactly

    long long at(size_t dimension) const { return shape.at(dimension); }
};

class ModelRunner {
public:
    virtual ~ModelRunner() = default;
    virtual std::vector<Tensor> run(const std::string& file, const std::vector<Tensor>& inputs) = 0;
};

struct PageModels {
    std::string engine = "onnxruntime";
    std::string layout, layout_config;  // the model, and its config.json with the names of its labels
    double layout_threshold = 0.3, images_scale = 2;
    // TableFormer in three parts, since it writes a table's tags one after the other.
    std::string table_encoder, table_decoder, table_boxes, table_config;
    std::string detection, turning, recognition, keys;  // RapidOCR
    bool every_page = false;
    double scale = 3, text_score = 0.5;

    std::vector<std::string> files() const;
};
// Every file must be among `pinned`, so that nothing is ever looked for elsewhere.
PageModels read_page_models(const json::Value& raw, const std::vector<std::string>& pinned, const std::string& where);

// Smooth: the average of all the pixels that fall together (Pillow's bilinear); else between the nearest four (OpenCV's).
Picture resized(const Picture& picture, int width, int height, bool smooth);

std::map<int, std::string> layout_labels(const std::string& config);
struct Found {
    std::string label;
    Box box;  // in points
    double score = 0;
};
std::vector<Found> find_parts(ModelRunner& runner, const PageModels& models, const std::map<int, std::string>& labels, const Picture& page, double width, double height);
// Doubles and unlikely ones out, and each kind as this program names it.
std::vector<Region> clean_parts(std::vector<Found> found, double width, double height);

struct TableWords {
    std::map<std::string, int> ids;
    std::vector<double> mean, deviation;
    int side = 448, most = 1024;
};
TableWords read_table_words(const std::string& config);
struct TableTags {
    std::vector<std::string> tags;
    std::vector<Box> boxes;  // of the cells in order, as shares of the table
};
TableTags read_table(ModelRunner& runner, const PageModels& models, const TableWords& words, const Picture& table);
std::vector<Cell> table_cells(const TableTags& read, const Box& table);
// Every piece in the table goes to a cell: the one it lies in, else the one of the row and column nearest to it.
Item match_table(std::vector<Cell> cells, const Box& table, std::vector<Piece>& pieces);

struct Quad {
    double x[4], y[4];  // from the top left, clockwise
    double score = 0;
};
std::vector<Quad> line_boxes(const Tensor& map, int width, int height);
std::vector<std::string> recognition_keys(const std::string& file);  // with the blank before and the space after them
std::pair<std::string, double> decode_line(const Tensor& scores, const std::vector<std::string>& keys);
// The lines of a picture that shows `area` of its page.
std::vector<Piece> read_lines(ModelRunner& runner, const PageModels& models, const std::vector<std::string>& keys, const Picture& picture, const Box& area);

// Puts what the models find into a page, for lay_out. `draw` gives the page as a picture at a scale.
void apply_models(PageContent& page, const PageModels& models, ModelRunner& runner, const std::function<Picture(double scale)>& draw);

}  // namespace ghn::docs
