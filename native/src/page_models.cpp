#include "page_models.hpp"

#include <algorithm>
#include <cmath>
#include <numeric>
#include <optional>
#include <set>

#include "util.hpp"

namespace ghn::docs {
namespace {

[[noreturn]] void wrong(const std::string& what) { throw DocumentError("a page model's answer is not usable: " + what); }

const Tensor& output(const std::vector<Tensor>& all, size_t at, size_t dimensions, const char* what) {
    if (at >= all.size() || all[at].shape.size() != dimensions) wrong(what);
    size_t size = 1;
    for (const auto one : all[at].shape) {
        if (one < 1 || static_cast<size_t>(one) > all[at].values.size() / size) wrong(what);
        size *= static_cast<size_t>(one);
    }
    if (size != all[at].values.size() || (all[at].shape.front() != 1 && dimensions > 2)) wrong(what);
    for (const auto one : all[at].values) if (!std::isfinite(one)) wrong(what);
    return all[at];
}

int nearest_even(double v) { return static_cast<int>(std::nearbyint(v)); }  // Python's round
int by32(double side) { return nearest_even(std::trunc(side) / 32) * 32; }

// Colour planes, each value `scale` times itself less `shift`; the rest of a wider picture is 0.
Tensor planes(const Picture& p, double scale, double shift, int width = 0) {
    width = std::max(width, p.width);
    Tensor out{{1, 3, p.height, width}, std::vector<float>(3 * static_cast<size_t>(p.height) * static_cast<size_t>(width))};
    for (size_t c = 0; c < 3; ++c) for (size_t y = 0; y < static_cast<size_t>(p.height); ++y) for (size_t x = 0; x < static_cast<size_t>(p.width); ++x)
        out.values[(c * static_cast<size_t>(p.height) + y) * static_cast<size_t>(width) + x] = static_cast<float>(static_cast<unsigned char>(p.rgb[(y * static_cast<size_t>(p.width) + x) * 3 + c]) * scale - shift);
    return out;
}

double shared(const Box& a, const Box& b) { return a.area() > 0 ? a.overlap(b) / a.area() : 0; }
double union_share(const Box& a, const Box& b) {
    const double both = a.overlap(b), all = a.area() + b.area() - both;
    return all > 0 ? both / all : 0;
}

}  // namespace

std::string ModelRunner::metadata(const std::string& file) { return read_file(file); }

std::vector<std::string> PageModels::files() const {
    std::vector<std::string> out;
    for (const auto* one : {&layout, &layout_config, &table_encoder, &table_decoder, &table_boxes, &table_config, &detection, &turning, &recognition, &keys}) if (!one->empty()) out.push_back(*one);
    return out;
}

PageModels read_page_models(const json::Value& raw, const std::vector<std::string>& pinned, const std::string& where) {
    strict::Model m(raw, where);
    PageModels out;
    out.engine = m.literal("engine", "onnxruntime", {"onnxruntime"});
    out.layout = m.str("layout", "", true);
    out.layout_config = m.str("layout_config", "", true);
    out.layout_threshold = m.flt("layout_threshold", 0.3, 0, true, 1);
    out.images_scale = m.flt("images_scale", 2, 0, false, 8);
    if (const auto* tables = m.get("tables")) {
        strict::Model t(*tables, where + ".tables");
        out.table_encoder = t.str("encoder", "", true);
        out.table_decoder = t.str("decoder", "", true);
        out.table_boxes = t.str("boxes", "", true);
        out.table_config = t.str("config", "", true);
        t.finish();
    }
    if (const auto* ocr = m.get("rapidocr")) {
        strict::Model o(*ocr, where + ".rapidocr");
        out.detection = o.str("detection", "", true);
        out.turning = o.str("turning", "", true);
        out.recognition = o.str("recognition", "", true);
        out.keys = o.str("keys", "", true);
        out.mode = o.literal("mode", "default", {"default", "full_page", "layout_regions", "pdf_aware_layout_regions"});
        out.every_page = out.mode == "full_page";
        out.scale = o.flt("scale", 3, 0, false, 8);
        out.text_score = o.flt("text_score", 0.5, 0, true, 1);
        o.finish();
    }
    m.finish();
    for (const auto& file : out.files())
        if (std::find(pinned.begin(), pinned.end(), file) == pinned.end()) strict::refuse(where, "names a file that [[files]] does not pin: " + file);
    return out;
}

Picture resized(const Picture& p, int width, int height, bool smooth) {
    if (p.width < 1 || p.height < 1 || width < 1 || height < 1) throw std::invalid_argument("a picture without a size");
    struct Share { size_t first; std::vector<double> weights; };
    const auto shares = [&](int from, int to) {
        std::vector<Share> out;
        const double step = static_cast<double>(from) / to, wide = smooth ? std::max(1.0, step) : 1;
        for (int i = 0; i < to; ++i) {
            const double centre = (i + 0.5) * step;
            Share s{0, {}};
            if (smooth) {
                const int first = std::max(0, static_cast<int>(centre - wide + 0.5)), last = std::min(from, static_cast<int>(centre + wide + 0.5));
                double all = 0;
                for (int at = first; at < last; ++at) { s.weights.push_back(std::max(0.0, 1 - std::abs((at + 0.5 - centre) / wide))); all += s.weights.back(); }
                for (auto& w : s.weights) w /= all;
                s.first = static_cast<size_t>(first);
            } else {
                const double at = centre - 0.5, low = std::floor(at);
                if (low < 0) s.weights = {1};
                else if (low + 1 >= from) { s.first = static_cast<size_t>(from - 1); s.weights = {1}; }
                else { s.first = static_cast<size_t>(low); s.weights = {1 - (at - low), at - low}; }
            }
            out.push_back(std::move(s));
        }
        return out;
    };
    const auto across = shares(p.width, width), down = shares(p.height, height);
    const auto level = [](double v) { return std::clamp(std::floor(v + 0.5), 0.0, 255.0); };
    const auto stride = static_cast<size_t>(width) * 3;
    std::vector<double> rows(stride * static_cast<size_t>(p.height));
    for (size_t y = 0; y < static_cast<size_t>(p.height); ++y) for (size_t x = 0; x < across.size(); ++x) for (size_t c = 0; c < 3; ++c) {
        double sum = 0;
        for (size_t k = 0; k < across[x].weights.size(); ++k) sum += across[x].weights[k] * static_cast<unsigned char>(p.rgb[(y * static_cast<size_t>(p.width) + across[x].first + k) * 3 + c]);
        rows[y * stride + x * 3 + c] = smooth ? level(sum) : sum;
    }
    Picture out{width, height, std::string(stride * static_cast<size_t>(height), '\0')};
    for (size_t y = 0; y < down.size(); ++y) for (size_t x = 0; x < stride; ++x) {
        double sum = 0;
        for (size_t k = 0; k < down[y].weights.size(); ++k) sum += down[y].weights[k] * rows[(down[y].first + k) * stride + x];
        out.rgb[y * stride + x] = static_cast<char>(static_cast<unsigned char>(level(sum)));
    }
    return out;
}

// ── the parts of a page ─────────────────────────────────────────────────────

std::map<int, std::string> layout_labels(const std::string& config) {
    std::map<int, std::string> out;
    const auto held = json::parse(config);
    const auto* names = held.find("id2label");
    if (!names || !names->is_object() || !names->size()) throw DocumentError("the layout model's config.json names no labels");
    for (const auto& [id, name] : names->members()) {
        auto label = ascii_lower(name.as_string());
        std::replace_if(label.begin(), label.end(), [](char c) { return c == '-' || c == ' '; }, '_');
        out[std::stoi(id)] = label;
    }
    return out;
}

std::vector<Found> find_parts(ModelRunner& runner, const PageModels& models, const std::map<int, std::string>& labels, const Picture& page, double width, double height) {
    const Tensor size{{1, 2}, {static_cast<float>(page.width), static_cast<float>(page.height)}};
    const auto got = runner.run(models.layout, {planes(resized(page, 640, 640, true), 1.0 / 255, 0), size});
    const auto &kinds = output(got, 0, 2, "labels"), &boxes = output(got, 1, 3, "boxes"), &scores = output(got, 2, 2, "scores");
    const auto count = static_cast<size_t>(kinds.at(1));
    if (boxes.shape != std::vector<long long>{1, kinds.at(1), 4} || scores.shape != kinds.shape) wrong("as many labels, boxes and scores");
    std::vector<Found> out;
    const double x = width / page.width, y = height / page.height;
    for (size_t i = 0; i < count; ++i) {
        if (scores.values[i] < models.layout_threshold) continue;
        if (std::abs(kinds.values[i]) > 16777216 || kinds.values[i] != std::trunc(kinds.values[i])) wrong("an invalid label index");
        const auto label = labels.find(static_cast<int>(kinds.values[i]));
        if (label == labels.end()) wrong("a label its config does not name");
        const auto* b = &boxes.values[i * 4];
        const Box box{std::clamp(b[0] * x, 0.0, width), std::clamp(b[1] * y, 0.0, height), std::clamp(b[2] * x, 0.0, width), std::clamp(b[3] * y, 0.0, height)};
        if (box.area() > 0) out.push_back({label->second, box, scores.values[i]});
    }
    return out;
}

std::vector<Region> clean_parts(std::vector<Found> found, double width, double height) {
    static const std::map<std::string, Part> parts{{"caption", Part::caption}, {"footnote", Part::footnote}, {"list_item", Part::list_item}, {"page_footer", Part::page_footer}, {"page_header", Part::page_header},
        {"picture", Part::picture}, {"section_header", Part::heading}, {"title", Part::heading}, {"table", Part::table}, {"document_index", Part::table}};
    static const std::set<std::string> surer{"caption", "footnote", "formula", "list_item", "page_footer", "page_header", "picture", "table", "text"};  // at 0.5, the others at 0.45
    static const std::set<std::string> containers{"form", "key_value_region"};
    std::erase_if(found, [&](const auto& f) { return f.score < (surer.contains(f.label) ? 0.5 : 0.45) || containers.contains(f.label) || (f.label == "picture" && f.box.area() > 0.9 * width * height); });

    // Of boxes that lie in or over each other only the best stays.
    const auto best_of = [](std::vector<Found> all, double most_larger, double less_sure) {
        std::vector<size_t> group(all.size());
        std::iota(group.begin(), group.end(), size_t{0});
        const std::function<size_t(size_t)> root = [&](size_t i) { return group[i] == i ? i : group[i] = root(group[i]); };
        for (size_t i = 0; i < all.size(); ++i) for (size_t j = 0; j < i; ++j)
            if (union_share(all[i].box, all[j].box) > 0.8 || shared(all[i].box, all[j].box) > 0.8 || shared(all[j].box, all[i].box) > 0.8) group[root(i)] = root(j);
        const auto stays = [&](const Found& one, const Found& other) {
            const double larger = one.box.area() / other.box.area();
            if (one.label == "list_item" && other.label == "text" && std::abs(1 - larger) < 0.2) return true;
            if (one.label == "code" && shared(other.box, one.box) > 0.8) return true;
            return !(larger <= most_larger && other.score - one.score > less_sure);
        };
        std::map<size_t, std::vector<size_t>> groups;
        for (size_t i = 0; i < all.size(); ++i) groups[root(i)].push_back(i);
        std::vector<Found> out;
        for (const auto& [_, members] : groups) {
            std::optional<size_t> best;
            for (const auto i : members) {
                if (!std::all_of(members.begin(), members.end(), [&](size_t j) { return i == j || stays(all[i], all[j]); })) continue;
                if (!best || (all[i].box.area() > all[*best].box.area() && all[*best].score - all[i].score <= less_sure)) best = i;
            }
            out.push_back(all[best.value_or(members.front())]);
        }
        return out;
    };
    std::vector<Found> plain, pictures, tables;
    for (auto& f : found) (f.label == "picture" ? pictures : f.label == "table" || f.label == "document_index" ? tables : plain).push_back(std::move(f));
    plain = best_of(std::move(plain), 1.3, 0.05);
    pictures = best_of(std::move(pictures), 2, 0.3);
    tables = best_of(std::move(tables), 2, 0.2);
    // The same place under two names is the one that says more.
    std::erase_if(pictures, [&](const auto& p) { return std::any_of(tables.begin(), tables.end(), [&](const auto& t) { return union_share(p.box, t.box) > 0.8 && p.score - t.score < 0.1; }); });
    std::erase_if(plain, [&](const auto& f) { return std::any_of(tables.begin(), tables.end(), [&](const auto& t) { return shared(f.box, t.box) > 0.8; }); });
    std::vector<Region> out;
    for (const auto* list : {&plain, &pictures, &tables}) for (const auto& f : *list) {
        const auto part = parts.find(f.label);
        out.push_back({part == parts.end() ? Part::text : part->second, f.box, {}});
    }
    return out;
}

// ── tables ──────────────────────────────────────────────────────────────────

TableWords read_table_words(const std::string& config) {
    const auto held = json::parse(config);
    const auto at = [&](std::initializer_list<const char*> path) -> const json::Value& {
        const auto* v = &held;
        for (const auto* key : path) if (!(v = v->find(key))) throw DocumentError(std::string("the table model's config has no ") + key);
        return *v;
    };
    TableWords out;
    for (const auto& [name, id] : at({"dataset_wordmap", "word_map_tag"}).members()) out.ids[name] = static_cast<int>(id.as_int());
    for (const auto* name : {"<start>", "<end>", "fcel", "ecel", "lcel", "ucel", "xcel", "ched", "rhed", "srow", "nl"}) if (!out.ids.contains(name)) throw DocumentError(std::string("the table model's config has no tag ") + name);
    for (const auto& v : at({"dataset", "image_normalization", "mean"}).as_array()) out.mean.push_back(v.as_number());
    for (const auto& v : at({"dataset", "image_normalization", "std"}).as_array()) out.deviation.push_back(v.as_number());
    if (out.mean.size() != 3 || out.deviation.size() != 3) throw DocumentError("the table model's config needs three means and deviations");
    for (double value : out.deviation) if (!(value > 0)) throw DocumentError("nonpositive table normalization");
    const auto side = at({"dataset", "resized_image"}).as_int(), steps = at({"predict", "max_steps"}).as_int();
    if (side < 1 || side > 4096 || steps < 1 || steps > 8192) throw DocumentError("table model size or step limit out of range");
    out.side = static_cast<int>(side);
    out.most = static_cast<int>(steps);
    return out;
}

TableTags read_table(ModelRunner& runner, const PageModels& models, const TableWords& words, const Picture& table) {
    // The model was taught with rows and columns the other way round.
    const auto small = resized(table, words.side, words.side, false);
    const auto side = static_cast<size_t>(words.side);
    Tensor picture{{1, 3, words.side, words.side}, std::vector<float>(3 * side * side)};
    for (size_t c = 0; c < 3; ++c) for (size_t x = 0; x < side; ++x) for (size_t y = 0; y < side; ++y)
        picture.values[(c * side + x) * side + y] = static_cast<float>((static_cast<unsigned char>(small.rgb[(y * side + x) * 3 + c]) / 255.0 - words.mean[c]) / words.deviation[c]);
    const auto seen = runner.run(models.table_encoder, {picture});
    if (seen.size() < 2) wrong("a table's picture and memory");

    std::map<int, std::string> names;
    for (const auto& [name, id] : words.ids) names[id] = name;
    static const std::set<std::string> closes{"fcel", "ecel", "ched", "rhed", "srow", "nl", "ucel"};
    Tensor so_far{{1, 1}, {static_cast<float>(words.ids.at("<start>"))}}, marks{{0, 0}, {}};
    TableTags out;
    std::map<size_t, std::optional<size_t>> spans;  // the box that begins a cell over several columns, and the one that ends it
    std::optional<size_t> open;
    size_t boxes = 0;
    bool skip = true, after_up = false, first_row = true;
    while (static_cast<int>(out.tags.size()) < words.most) {
        const auto said = runner.run(models.table_decoder, {seen[1], so_far});
        const auto &scores = output(said, 0, 2, "scores of tags"), &mark = output(said, 1, 2, "the mark of a tag");
        const auto top = std::max_element(scores.values.begin(), scores.values.end()) - scores.values.begin();
        const auto known = names.find(static_cast<int>(top));
        if (known == names.end()) wrong("a tag its config does not name");
        auto tag = known->second;
        if (first_row && tag == "xcel") tag = "lcel";
        if (after_up && tag == "lcel") tag = "fcel";
        if (tag == "<end>") break;
        out.tags.push_back(tag);
        const auto keep = [&] {
            marks.values.insert(marks.values.end(), mark.values.begin(), mark.values.end());
            marks.shape = {marks.shape[0] + 1, static_cast<long long>(mark.values.size())};
            return boxes++;
        };
        if (!skip && closes.contains(tag)) {
            const auto at = keep();
            if (open) spans[*open] = at;
        }
        if (tag != "lcel") open.reset();
        else if (!open) { open = keep(); spans[*open] = std::nullopt; }
        skip = tag == "nl" || tag == "ucel" || tag == "xcel";
        after_up = tag == "ucel";
        first_row &= tag != "nl";
        so_far.values.push_back(static_cast<float>(words.ids.at(tag)));
        ++so_far.shape[1];
    }
    if (!boxes) return out;
    const auto placed = runner.run(models.table_boxes, {seen[0], marks});
    const auto& found = output(placed, placed.size() > 1 ? 1 : 0, 2, "boxes of cells");
    if (found.shape != std::vector<long long>{static_cast<long long>(boxes), 4}) wrong("a box for each cell");
    std::set<size_t> joined;
    const auto edges = [&](size_t i) { const auto* b = &found.values[i * 4]; return Box{b[0] - b[2] / 2.0, b[1] - b[3] / 2.0, b[0] + b[2] / 2.0, b[1] + b[3] / 2.0}; };
    for (size_t i = 0; i < boxes; ++i) {
        if (joined.contains(i)) continue;
        auto box = edges(i);
        if (const auto span = spans.find(i); span != spans.end()) {
            const auto end = span->second.value_or(boxes - 1);
            joined.insert(end);
            box.add(edges(end));
        }
        out.boxes.push_back({std::clamp(box.left, 0.0, 1.0), std::clamp(box.top, 0.0, 1.0), std::clamp(box.right, 0.0, 1.0), std::clamp(box.bottom, 0.0, 1.0)});
    }
    return out;
}

std::vector<Cell> table_cells(const TableTags& read, const Box& table) {
    std::vector<std::vector<std::string>> rows(1);
    for (const auto& tag : read.tags) {
        if (tag == "nl") rows.emplace_back();
        else if (tag[0] != '<') rows.back().push_back(tag);
    }
    std::erase_if(rows, [](const auto& row) { return row.empty(); });
    size_t wide = 0;
    for (const auto& row : rows) wide = std::max(wide, row.size());
    for (auto& row : rows) row.resize(wide, "lcel");
    static const std::set<std::string> begins{"fcel", "ecel", "ched", "rhed", "srow"};
    std::vector<Cell> out;
    size_t box = 0;
    for (size_t r = 0; r < rows.size(); ++r) for (size_t c = 0; c < wide; ++c) {
        const auto& tag = rows[r][c];
        if (!begins.contains(tag)) continue;
        Cell cell{static_cast<int>(r), static_cast<int>(c), 1, 1, "", tag == "ched", {}};
        while (c + static_cast<size_t>(cell.columns) < wide && (rows[r][c + static_cast<size_t>(cell.columns)] == "lcel" || rows[r][c + static_cast<size_t>(cell.columns)] == "xcel")) ++cell.columns;
        while (r + static_cast<size_t>(cell.rows) < rows.size() && rows[r + static_cast<size_t>(cell.rows)][c] == "ucel") ++cell.rows;
        if (box < read.boxes.size()) {
            const auto& b = read.boxes[box];
            cell.box = {table.left + b.left * table.width(), table.top + b.top * table.height(), table.left + b.right * table.width(), table.top + b.bottom * table.height()};
        }
        ++box;
        out.push_back(std::move(cell));
    }
    return out;
}

Item match_table(std::vector<Cell> cells, const Box& table, std::vector<Piece>& pieces) {
    struct Band { double low = 0, high = 0; bool any = false; };
    std::map<int, Band> columns, rows;
    for (const auto& cell : cells) {
        if (cell.box.area() <= 0) continue;
        const auto widen = [](Band& b, double low, double high) { b = b.any ? Band{std::min(b.low, low), std::max(b.high, high), true} : Band{low, high, true}; };
        if (cell.columns == 1) widen(columns[cell.column], cell.box.left, cell.box.right);
        if (cell.rows == 1) widen(rows[cell.row], cell.box.top, cell.box.bottom);
    }
    const auto nearest = [](const std::map<int, Band>& bands, double low, double high) {
        std::optional<int> best;
        double away = 0;
        for (const auto& [at, band] : bands) {
            const double gap = std::max(low, band.low) - std::min(high, band.high);
            if (!best || gap < away) { best = at; away = gap; }
        }
        return best;
    };
    std::vector<int> owner(pieces.size(), -1);
    for (size_t i = 0; i < pieces.size(); ++i) {
        const auto& box = pieces[i].box;
        if (shared(box, table) <= 0.5) continue;
        double most = 0;
        for (size_t c = 0; c < cells.size(); ++c) if (const double both = box.overlap(cells[c].box); both > most) { most = both; owner[i] = static_cast<int>(c); }
        if (owner[i] >= 0) continue;
        const auto column = nearest(columns, box.left, box.right), row = nearest(rows, box.top, box.bottom);
        for (size_t c = 0; column && row && c < cells.size(); ++c)
            if (cells[c].column <= *column && *column < cells[c].column + cells[c].columns && cells[c].row <= *row && *row < cells[c].row + cells[c].rows) owner[i] = static_cast<int>(c);
    }
    auto out = fill_table(std::move(cells), pieces, &owner);
    out.box = table;
    return out;
}

// ── lines of text ───────────────────────────────────────────────────────────
namespace {

struct Spot { double x, y; };

// The smallest rectangle around points, however it is turned: its corners, and its shorter side.
std::pair<std::vector<Spot>, double> tight_rectangle(std::vector<Spot> points) {
    std::sort(points.begin(), points.end(), [](const Spot& a, const Spot& b) { return a.x < b.x || (a.x == b.x && a.y < b.y); });
    const auto turn = [](const Spot& o, const Spot& a, const Spot& b) { return (a.x - o.x) * (b.y - o.y) - (a.y - o.y) * (b.x - o.x); };
    std::vector<Spot> hull;
    for (int half = 0; half < 2; ++half) {
        const auto start = hull.size();
        for (const auto& p : points) {
            while (hull.size() >= start + 2 && turn(hull[hull.size() - 2], hull.back(), p) <= 0) hull.pop_back();
            hull.push_back(p);
        }
        hull.pop_back();
        std::reverse(points.begin(), points.end());
    }
    if (hull.size() < 3) return {{points.front(), points.back(), points.back(), points.front()}, 0};
    std::vector<Spot> best;
    double least = -1, shorter = 0;
    for (size_t i = 0; i < hull.size(); ++i) {
        const auto &a = hull[i], &b = hull[(i + 1) % hull.size()];
        const double long_side = std::hypot(b.x - a.x, b.y - a.y), ux = (b.x - a.x) / long_side, uy = (b.y - a.y) / long_side;
        double low = 1e18, high = -1e18, near = 1e18, far = -1e18;
        for (const auto& p : hull) {
            const double along = p.x * ux + p.y * uy, across = p.y * ux - p.x * uy;
            low = std::min(low, along); high = std::max(high, along); near = std::min(near, across); far = std::max(far, across);
        }
        const double area = (high - low) * (far - near);
        if (least >= 0 && area >= least) continue;
        least = area;
        shorter = std::min(high - low, far - near);
        best.clear();
        for (const auto& [s, t] : {std::pair{low, near}, {high, near}, {high, far}, {low, far}}) best.push_back({s * ux - t * uy, s * uy + t * ux});
    }
    return {best, shorter};
}

// From the top left, clockwise.
std::vector<Spot> in_order(std::vector<Spot> p) {
    std::stable_sort(p.begin(), p.end(), [](const Spot& a, const Spot& b) { return a.x < b.x; });
    if (p[1].y < p[0].y) std::swap(p[0], p[1]);
    if (p[3].y < p[2].y) std::swap(p[2], p[3]);
    return {p[0], p[2], p[3], p[1]};
}

Picture straightened(const Picture& p, const Quad& q) {
    const auto side = [&](int a, int b) { return std::hypot(q.x[a] - q.x[b], q.y[a] - q.y[b]); };
    const int width = std::max(1, static_cast<int>(std::max(side(0, 1), side(2, 3)))), height = std::max(1, static_cast<int>(std::max(side(0, 3), side(1, 2))));
    Picture out{width, height, std::string(3 * static_cast<size_t>(width) * static_cast<size_t>(height), '\0')};
    const auto pixel = [&](long x, long y, size_t c) {
        const auto cx = static_cast<size_t>(std::clamp<long>(x, 0, p.width - 1)), cy = static_cast<size_t>(std::clamp<long>(y, 0, p.height - 1));
        return static_cast<double>(static_cast<unsigned char>(p.rgb[(cy * static_cast<size_t>(p.width) + cx) * 3 + c]));
    };
    for (int y = 0; y < height; ++y) for (int x = 0; x < width; ++x) {
        const double s = static_cast<double>(x) / width, t = static_cast<double>(y) / height;
        const auto between = [&](const double* v) { return (v[0] * (1 - s) + v[1] * s) * (1 - t) + (v[3] * (1 - s) + v[2] * s) * t; };
        const double fx = between(q.x), fy = between(q.y);
        const long lx = std::lround(std::floor(fx)), ly = std::lround(std::floor(fy));
        const double dx = fx - static_cast<double>(lx), dy = fy - static_cast<double>(ly);
        for (size_t c = 0; c < 3; ++c)
            out.rgb[(static_cast<size_t>(y) * static_cast<size_t>(width) + static_cast<size_t>(x)) * 3 + c] = static_cast<char>(static_cast<unsigned char>(std::lround(
                (pixel(lx, ly, c) * (1 - dx) + pixel(lx + 1, ly, c) * dx) * (1 - dy) + (pixel(lx, ly + 1, c) * (1 - dx) + pixel(lx + 1, ly + 1, c) * dx) * dy)));
    }
    return height >= 1.5 * width ? turned(out, 270) : out;
}

// A line of text 48 pixels high in a picture `width` wide.
Tensor strip(const Picture& line, int width) {
    const int wide = std::clamp(static_cast<int>(std::ceil(48.0 * line.width / line.height)), 1, width);
    return planes(resized(line, wide, 48, false), 1 / 127.5, 1, width);
}

}  // namespace

std::vector<Quad> line_boxes(const Tensor& map, int width, int height) {
    if (map.shape.size() != 4 || map.at(0) != 1 || map.at(1) != 1 || static_cast<size_t>(map.at(2) * map.at(3)) != map.values.size()) wrong("a map of the text");
    const auto high = static_cast<size_t>(map.at(2)), wide = static_cast<size_t>(map.at(3));
    // Where text is likely, each spot grown by one to the right and down, so that broken letters join.
    std::vector<char> text(high * wide);
    for (size_t y = 0; y < high; ++y) for (size_t x = 0; x < wide; ++x) {
        const auto likely = [&](size_t up, size_t left) { return y >= up && x >= left && map.values[(y - up) * wide + x - left] > 0.3F; };
        text[y * wide + x] = likely(0, 0) || likely(0, 1) || likely(1, 0) || likely(1, 1);
    }
    std::vector<Quad> out;
    for (size_t start = 0; start < text.size() && out.size() < 1000; ++start) {
        if (!text[start]) continue;
        std::vector<size_t> open{start};
        std::vector<Spot> spots;
        text[start] = 0;
        while (!open.empty()) {
            const auto at = open.back();
            open.pop_back();
            const auto y = at / wide, x = at % wide;
            spots.push_back({static_cast<double>(x), static_cast<double>(y)});
            for (size_t ny = y ? y - 1 : 0; ny <= std::min(high - 1, y + 1); ++ny) for (size_t nx = x ? x - 1 : 0; nx <= std::min(wide - 1, x + 1); ++nx)
                if (text[ny * wide + nx]) { text[ny * wide + nx] = 0; open.push_back(ny * wide + nx); }
        }
        auto [corners, shorter] = tight_rectangle(std::move(spots));
        if (shorter < 3) continue;
        corners = in_order(corners);
        // How likely the text is, on average, inside the rectangle.
        double sum = 0, count = 0, left = 1e9, right = 0, top = 1e9, bottom = 0;
        for (const auto& c : corners) { left = std::min(left, c.x); right = std::max(right, c.x); top = std::min(top, c.y); bottom = std::max(bottom, c.y); }
        for (auto y = static_cast<size_t>(std::max(0.0, std::floor(top))); y <= std::min(high - 1, static_cast<size_t>(std::ceil(bottom))); ++y)
            for (auto x = static_cast<size_t>(std::max(0.0, std::floor(left))); x <= std::min(wide - 1, static_cast<size_t>(std::ceil(right))); ++x) {
                bool inside = true;
                for (size_t i = 0; i < 4; ++i) {
                    const auto &a = corners[i], &b = corners[(i + 1) % 4];
                    inside &= (b.x - a.x) * (static_cast<double>(y) - a.y) - (b.y - a.y) * (static_cast<double>(x) - a.x) >= -1e-6;
                }
                if (inside) { sum += map.values[y * wide + x]; ++count; }
            }
        const double score = count ? sum / count : 0;
        if (score < 0.5) continue;
        // The model marks the heart of a line; the line itself is larger by its area over its edge.
        const double across = std::hypot(corners[1].x - corners[0].x, corners[1].y - corners[0].y), down = std::hypot(corners[3].x - corners[0].x, corners[3].y - corners[0].y);
        const double grow = across * down * 1.6 / (2 * (across + down));
        if (std::min(across, down) + 2 * grow < 5) continue;
        const Spot u{(corners[1].x - corners[0].x) / across, (corners[1].y - corners[0].y) / across}, v{(corners[3].x - corners[0].x) / down, (corners[3].y - corners[0].y) / down};
        const double signs[4][2] = {{-1, -1}, {1, -1}, {1, 1}, {-1, 1}};
        Quad quad;
        quad.score = score;
        for (size_t i = 0; i < 4; ++i) {
            const double x = corners[i].x + grow * (signs[i][0] * u.x + signs[i][1] * v.x), y = corners[i].y + grow * (signs[i][0] * u.y + signs[i][1] * v.y);
            quad.x[i] = std::clamp<double>(nearest_even(x / static_cast<double>(wide) * width), 0, width - 1);
            quad.y[i] = std::clamp<double>(nearest_even(y / static_cast<double>(high) * height), 0, height - 1);
        }
        if (static_cast<int>(std::hypot(quad.x[0] - quad.x[1], quad.y[0] - quad.y[1])) <= 3 || static_cast<int>(std::hypot(quad.x[0] - quad.x[3], quad.y[0] - quad.y[3])) <= 3) continue;
        out.push_back(quad);
    }
    // Down the page, and along lines that stand less than ten pixels apart.
    std::stable_sort(out.begin(), out.end(), [](const auto& a, const auto& b) { return a.y[0] < b.y[0] || (a.y[0] == b.y[0] && a.x[0] < b.x[0]); });
    for (size_t i = 1; i < out.size(); ++i) for (size_t j = i; j && std::abs(out[j].y[0] - out[j - 1].y[0]) < 10 && out[j].x[0] < out[j - 1].x[0]; --j) std::swap(out[j], out[j - 1]);
    return out;
}

std::vector<std::string> recognition_keys(const std::string& file) {
    std::vector<std::string> out{""};
    size_t start = 0;
    for (size_t end; start < file.size(); start = end + 1) {
        end = std::min(file.find('\n', start), file.size());
        auto key = file.substr(start, end - start);
        if (!key.empty() && key.back() == '\r') key.pop_back();
        out.push_back(std::move(key));
    }
    out.push_back(" ");
    return out;
}

std::pair<std::string, double> decode_line(const Tensor& scores, const std::vector<std::string>& keys) {
    if (scores.shape.size() != 3 || scores.at(0) != 1 || static_cast<size_t>(scores.at(1) * scores.at(2)) != scores.values.size()) wrong("a line's letters");
    const auto letters = static_cast<size_t>(scores.at(2));
    if (letters != keys.size()) wrong("as many letters as the keys file names");
    std::string text;
    double sum = 0;
    size_t count = 0, last = 0;
    for (size_t step = 0; step < static_cast<size_t>(scores.at(1)); ++step) {
        const auto* at = &scores.values[step * letters];
        const auto best = static_cast<size_t>(std::max_element(at, at + letters) - at);
        if (best && best != last) { text += keys[best]; sum += at[best]; ++count; }
        last = best;
    }
    return {text, count ? sum / static_cast<double>(count) : 0};
}

std::vector<Piece> read_lines(ModelRunner& runner, const PageModels& models, const std::vector<std::string>& keys, const Picture& picture, const Box& area) {
    Picture page = picture;
    if (const double longest = std::max(page.width, page.height); longest > 2000)
        page = resized(page, std::max(32, by32(page.width * 2000 / longest)), std::max(32, by32(page.height * 2000 / longest)), false);
    const double grow = std::max(1.0, 736.0 / std::min(page.width, page.height));
    const auto small = resized(page, std::max(32, by32(page.width * grow)), std::max(32, by32(page.height * grow)), false);
    const auto map = runner.run(models.detection, {planes(small, 1 / 127.5, 1)});
    std::vector<Piece> out;
    for (const auto& quad : line_boxes(output(map, 0, 4, "a map of the text"), page.width, page.height)) {
        auto line = straightened(page, quad);
        const auto way = runner.run(models.turning, {strip(line, 192)});
        const auto& up = output(way, 0, 2, "which way up a line is");
        if (up.values.size() != 2) wrong("which way up a line is");
        if (up.values[1] > up.values[0] && up.values[1] > 0.9F) line = turned(line, 180);
        const auto said = runner.run(models.recognition, {strip(line, std::max(320, static_cast<int>(48.0 * line.width / line.height)))});
        const auto [text, sure] = decode_line(output(said, 0, 3, "a line's letters"), keys);
        if (py_strip(text).empty() || sure < models.text_score) continue;
        const double x = area.width() / page.width, y = area.height() / page.height;
        Piece piece;
        piece.text = py_strip(text);
        piece.box = {area.left + *std::min_element(quad.x, quad.x + 4) * x, area.top + *std::min_element(quad.y, quad.y + 4) * y, area.left + *std::max_element(quad.x, quad.x + 4) * x, area.top + *std::max_element(quad.y, quad.y + 4) * y};
        piece.size = piece.box.height();
        piece.ocr = true;
        piece.confidence = sure;
        out.push_back(std::move(piece));
    }
    return out;
}

std::vector<Box> text_regions(const PageContent& page, bool pdf_aware) {
    std::vector<Box> result;
    for (const auto& region : page.regions) {
        if (region.part == Part::picture) continue;
        if (pdf_aware && std::any_of(page.pieces.begin(), page.pieces.end(), [&](const Piece& piece) {
                return !piece.ocr && !piece.text.empty() && shared(piece.box, region.box) >= 0.5;
            })) continue;
        result.push_back(region.box);
    }
    return result;
}

void apply_models(PageContent& page, const PageModels& models, ModelRunner& runner, const std::function<Picture(double)>& draw, const std::function<void()>& after_layout) {
    const bool regional = models.mode.ends_with("layout_regions");
    if (!regional && !models.recognition.empty() && (models.every_page || page.pieces.empty()))
        join_ocr(page, read_lines(runner, models, recognition_keys(runner.metadata(models.keys)), draw(models.scale), {0, 0, page.width, page.height}), models.every_page);
    const auto picture = draw(models.images_scale);
    page.regions = clean_parts(find_parts(runner, models, layout_labels(runner.metadata(models.layout_config)), picture, page.width, page.height), page.width, page.height);
    if (after_layout) after_layout();
    if (regional && !models.recognition.empty()) {
        const auto scan = draw(models.scale);
        const auto keys = recognition_keys(runner.metadata(models.keys));
        const double sx = scan.width / page.width, sy = scan.height / page.height;
        std::vector<Piece> lines;
        for (const auto& area : text_regions(page, models.mode == "pdf_aware_layout_regions")) {
            const int l = nearest_even(area.left * sx), t = nearest_even(area.top * sy);
            const int r = nearest_even(area.right * sx), b = nearest_even(area.bottom * sy);
            if (r - l < 8 || b - t < 8) continue;
            for (auto& line : read_lines(runner, models, keys, cut(scan, l, t, r, b), area))
                lines.push_back(std::move(line));
        }
        join_ocr(page, std::move(lines), false);
    }
    if (models.table_decoder.empty()) return;
    const auto words = read_table_words(runner.metadata(models.table_config));
    const double x = picture.width / page.width, y = picture.height / page.height;
    for (auto& region : page.regions) {
        if (region.part != Part::table) continue;
        if (region.box.width() * x < 1 || region.box.height() * y < 1) continue;
        const auto table = cut(picture, nearest_even(region.box.left * x), nearest_even(region.box.top * y), nearest_even(region.box.right * x), nearest_even(region.box.bottom * y));
        auto cells = table_cells(read_table(runner, models, words, table), region.box);
        if (!cells.empty()) region.table = match_table(std::move(cells), region.box, page.pieces);
    }
}

}  // namespace ghn::docs
