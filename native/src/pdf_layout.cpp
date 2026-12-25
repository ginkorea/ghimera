#include "pdf_layout.hpp"

#include <algorithm>
#include <cmath>
#include <map>
#include <numeric>
#include <optional>
#include <set>
#include <stdexcept>

#include "rx.hpp"
#include "util.hpp"

namespace ghn::docs {

ReadingOrder read_order(const json::Value& raw, const std::string& where) {
    strict::Model m(raw, where);
    m.literal("schema", "", {"chimera.reading-order/1"}, true);
    ReadingOrder order;
    order.cut = m.literal("method", "xy_cut", {"vendor", "xy_cut"}) == "xy_cut";
    order.right_to_left = m.literal("column_direction", "left_to_right", {"left_to_right", "right_to_left"}) == "right_to_left";
    order.column_gap = m.flt("min_column_gap_ratio", order.column_gap, 0, false, 1);
    order.row_gap = m.flt("min_row_gap_ratio", order.row_gap, 0, false, 1);
    order.depth = static_cast<int>(m.integer("max_recursion_depth", order.depth, 1, 1000));
    m.finish();
    return order;
}

namespace {

using Places = std::vector<size_t>;

std::optional<double> widest_gap(const std::vector<Box>& boxes, const Places& at, bool across, double least) {
    std::vector<std::pair<double, double>> spans;
    for (const auto i : at) spans.emplace_back(across ? boxes[i].left : boxes[i].top, across ? boxes[i].right : boxes[i].bottom);
    std::sort(spans.begin(), spans.end());
    double end = spans.front().second;
    std::optional<double> split;
    for (size_t i = 1; i < spans.size(); ++i) {
        if (spans[i].first - end >= least) {
            least = spans[i].first - end;
            split = (spans[i].first + end) / 2;
        }
        end = std::max(end, spans[i].second);
    }
    return split;
}

}  // namespace

std::vector<size_t> column_order(const std::vector<Box>& boxes, const ReadingOrder& order, double width, double height) {
    if (!std::isfinite(width) || !std::isfinite(height) || width <= 0 || height <= 0) throw std::invalid_argument("reading order needs the page's size");
    for (const auto& b : boxes)
        if (!std::isfinite(b.left) || !std::isfinite(b.top) || !std::isfinite(b.right) || !std::isfinite(b.bottom) || b.left > b.right || b.top > b.bottom)
            throw std::invalid_argument("reading order needs finite boxes the right way round");
    Places all(boxes.size());
    std::iota(all.begin(), all.end(), size_t{0});
    if (!order.cut) return all;
    const auto cut = [&](const auto& self, Places at, int depth) -> Places {
        const auto halves = [&](bool across, double least) -> std::optional<std::pair<Places, Places>> {
            const auto split = widest_gap(boxes, at, across, least);
            if (!split) return std::nullopt;
            std::pair<Places, Places> out;
            for (const auto i : at) {
                if ((across ? boxes[i].right : boxes[i].bottom) < *split) out.first.push_back(i);
                else if ((across ? boxes[i].left : boxes[i].top) > *split) out.second.push_back(i);
                else return std::nullopt;
            }
            if (out.first.empty() || out.second.empty()) return std::nullopt;
            return out;
        };
        if (at.size() > 1 && depth < order.depth) {
            auto parts = halves(true, order.column_gap * width);
            if (parts && order.right_to_left) std::swap(parts->first, parts->second);
            if (!parts) parts = halves(false, order.row_gap * height);
            if (parts) {
                auto first = self(self, std::move(parts->first), depth + 1);
                const auto second = self(self, std::move(parts->second), depth + 1);
                first.insert(first.end(), second.begin(), second.end());
                return first;
            }
        }
        std::sort(at.begin(), at.end(), [&](size_t a, size_t b) {
            const double side_a = order.right_to_left ? -boxes[a].left : boxes[a].left, side_b = order.right_to_left ? -boxes[b].left : boxes[b].left;
            return std::tie(boxes[a].top, side_a, a) < std::tie(boxes[b].top, side_b, b);
        });
        return at;
    };
    return cut(cut, std::move(all), 0);
}

namespace {

bool wide_letter(uint32_t c) {  // scripts written without spaces between words
    return (c >= 0x2E80 && c <= 0x9FFF) || (c >= 0xF900 && c <= 0xFAFF) || (c >= 0xFF00 && c <= 0xFFEF) || (c >= 0x20000 && c <= 0x3FFFF) || (c >= 0x0E00 && c <= 0x0EFF) || (c >= 0x1000 && c <= 0x109F) || (c >= 0x1780 && c <= 0x17FF);
}

double middle_x(const Box& b) { return (b.left + b.right) / 2; }
double middle_y(const Box& b) { return (b.top + b.bottom) / 2; }
bool holds(const Box& outer, const Box& inner) { return middle_x(inner) >= outer.left && middle_x(inner) <= outer.right && middle_y(inner) >= outer.top && middle_y(inner) <= outer.bottom; }

bool spaced(const std::string& text, const std::string& next) {
    if (text.empty() || next.empty()) return false;
    return !wide_letter(utf8_decode(text).back()) || !wide_letter(utf8_decode(next.substr(0, 4)).front());
}

void put(std::vector<Words>& words, const std::string& text, const std::string& link) {
    if (!words.empty() && words.back().link == link) words.back().text += text;
    else words.push_back({text, false, false, link});
}

struct Block {
    std::string text;
    Box box, line;  // line: the last one
    double size = 0;
    bool bold = true, hyphen = false, ocr = false;
    int lines = 0;
    std::vector<Words> words;
    size_t first = 0;  // place of its first piece in the file's own order
    std::optional<Item> table;
    std::optional<Box> picture;
    std::optional<Part> part;  // as the layout model named it
};

Block begun(const Piece& p, size_t place) { return {p.text, p.box, p.box, p.size, p.bold, p.hyphen, p.ocr, 1, p.words, place, {}, {}, {}}; }

void extend(Block& block, const Piece& p, size_t place) {
    const std::string between = !block.hyphen && spaced(block.text, p.text) ? " " : "";
    if (!block.words.empty() || !p.words.empty()) {
        if (block.words.empty()) block.words.push_back({block.text, false, false, ""});
        if (!between.empty()) put(block.words, between, "");
        if (p.words.empty()) put(block.words, p.text, "");
        for (const auto& w : p.words) put(block.words, w.text, w.link);
    }
    block.text += between + p.text;
    block.box.add(p.box);
    block.lines += p.box.top > block.line.bottom - 0.5 * p.size;
    block.line = p.box;
    block.hyphen = p.hyphen;
    block.bold &= p.bold;
    block.size = std::max(block.size, p.size);
    block.first = std::min(block.first, place);
}

const Regex& bullet() {
    static const Regex rx(R"(\A([•◦▪▫■□●○◆◇‣⁃∙·＊*\-–—]|[（(]?(?:[0-9０-９]{1,3}|[a-zA-Z]|[ivxIVX]{1,5}|[一二三四五六七八九十]{1,3})[.)、）．])\s*(?=\S))");
    return rx;
}

bool starts_list(const std::string& text) {
    const auto found = bullet().search(text);
    if (!found) return false;
    // "3.5 million" and "-12" are numbers, "A. Smith" and "I.M.F." may be names.
    const auto rest = text.substr(found->end);
    const auto marker = found->group(1);
    if (!rest.empty() && rest[0] >= '0' && rest[0] <= '9' && marker != "•") return false;
    if (marker.size() == 2 && ((marker[0] >= 'A' && marker[0] <= 'Z') || (marker[0] >= 'a' && marker[0] <= 'z')) && found->end == found->start + 2) return false;
    return found->end > marker.size() || static_cast<unsigned char>(marker[0]) >= 0x80;
}

std::vector<Block> blocks_of(std::vector<Piece>& pieces) {
    std::vector<size_t> down(pieces.size());
    std::iota(down.begin(), down.end(), size_t{0});
    std::stable_sort(down.begin(), down.end(), [&](size_t a, size_t b) { return pieces[a].box.top < pieces[b].box.top; });
    std::vector<Block> out;
    for (const auto i : down) {
        const auto& p = pieces[i];
        const auto& box = p.box;
        const bool begins = starts_list(p.text);
        Block* best = nullptr;
        double nearest = 0;
        for (auto& b : out) {
            if (begins) break;
            const double gap = box.top - b.line.bottom, high = std::max(1.0, std::min(p.size, b.size));
            const double shared = std::min(box.right, b.line.right) - std::max(box.left, b.line.left);
            if (gap < -0.5 * high || gap > 0.75 * high || shared < 0.5 * std::min(box.width(), b.line.width())) continue;
            if (p.size > (p.ocr ? 1.7 : 1.15) * b.size || p.size < (p.ocr ? 0.6 : 0.87) * b.size || (p.bold != b.bold && !(b.lines > 1))) continue;
            // A line that starts further in than the one before begins a new paragraph.
            if (box.left > b.line.left + 0.9 * p.size && b.line.width() > 0.7 * b.box.width() && b.line.left <= b.box.left + 0.5 * p.size && b.lines > 1) continue;
            if (!best || gap < nearest) { best = &b; nearest = gap; }
        }
        if (best) extend(*best, p, i);
        else out.push_back(begun(p, i));
    }
    return out;
}

// The blocks a layout model named, each with the pieces that lie in it; pieces in none stay in `pieces`.
std::vector<Block> named_blocks(std::vector<Region>& regions, std::vector<Piece>& pieces) {
    std::vector<std::vector<size_t>> held(regions.size());
    std::vector<char> used(pieces.size());
    for (size_t i = 0; i < pieces.size(); ++i) {
        double most = 0.2 * pieces[i].box.area();
        std::optional<size_t> best;
        for (size_t r = 0; r < regions.size(); ++r) {
            if (regions[r].table || regions[r].part == Part::picture) continue;
            if (const double both = pieces[i].box.overlap(regions[r].box); both > most) { most = both; best = r; }
        }
        if (best) { held[*best].push_back(i); used[i] = 1; }
    }
    std::vector<Block> out;
    for (size_t r = 0; r < regions.size(); ++r) {
        Block block;
        if (regions[r].table) block.table = std::move(regions[r].table);
        else if (regions[r].part == Part::picture) block.picture = regions[r].box;
        else if (held[r].empty()) continue;
        else {
            // Along each line, and down the lines.
            std::stable_sort(held[r].begin(), held[r].end(), [&](size_t a, size_t b) { return pieces[a].box.top < pieces[b].box.top; });
            for (size_t i = 1; i < held[r].size(); ++i)
                for (size_t j = i; j; --j) {
                    const auto &a = pieces[held[r][j - 1]].box, &b = pieces[held[r][j]].box;
                    if (std::abs(middle_y(a) - middle_y(b)) > 0.5 * std::min(a.height(), b.height()) || a.left <= b.left) break;
                    std::swap(held[r][j - 1], held[r][j]);
                }
            block = begun(pieces[held[r][0]], held[r][0]);
            for (size_t i = 1; i < held[r].size(); ++i) extend(block, pieces[held[r][i]], held[r][i]);
            block.part = regions[r].part == Part::table ? Part::text : regions[r].part;
        }
        block.box = regions[r].box;
        out.push_back(std::move(block));
    }
    size_t i = 0;
    std::erase_if(pieces, [&](const auto&) { return used[i++] != 0; });
    return out;
}

// Groups boxes that touch, or nearly.
std::vector<std::vector<size_t>> touching(const std::vector<Box>& boxes, double near) {
    std::vector<size_t> up(boxes.size());
    std::iota(up.begin(), up.end(), size_t{0});
    const auto root = [&](size_t i) { while (up[i] != i) i = up[i] = up[up[i]]; return i; };
    std::vector<size_t> across(boxes.size());
    std::iota(across.begin(), across.end(), size_t{0});
    std::sort(across.begin(), across.end(), [&](size_t a, size_t b) { return boxes[a].left < boxes[b].left; });
    for (size_t x = 0; x < across.size(); ++x)
        for (size_t y = x + 1; y < across.size() && boxes[across[y]].left <= boxes[across[x]].right + near; ++y) {
            const auto &a = boxes[across[x]], &b = boxes[across[y]];
            if (b.top <= a.bottom + near && a.top <= b.bottom + near) up[root(across[x])] = root(across[y]);
        }
    std::map<size_t, std::vector<size_t>> groups;
    for (size_t i = 0; i < boxes.size(); ++i) groups[root(i)].push_back(i);
    std::vector<std::vector<size_t>> out;
    for (auto& [_, group] : groups) out.push_back(std::move(group));
    return out;
}

std::vector<double> lines_at(std::vector<double> values) {
    std::sort(values.begin(), values.end());
    std::vector<double> out;
    for (const auto v : values)
        if (out.empty() || v - out.back() > 3) out.push_back(v);
    return out;
}

// The cells that ruled lines draw. A side that is missing between two cells makes them one.
std::vector<Cell> ruled_cells(const std::vector<Box>& rules, const std::vector<size_t>& group) {
    std::vector<double> xs, ys;
    for (const auto i : group) {
        const auto& r = rules[i];
        if (r.width() > r.height()) ys.push_back((r.top + r.bottom) / 2);
        else xs.push_back((r.left + r.right) / 2);
    }
    xs = lines_at(xs);
    ys = lines_at(ys);
    if (xs.size() < 3 || ys.size() < 3 || xs.size() > 101 || ys.size() > 1001) return {};
    const auto drawn = [&](bool upright, double at, double from, double to) {
        const double middle = (from + to) / 2;
        return std::any_of(group.begin(), group.end(), [&](size_t i) {
            const auto& r = rules[i];
            return upright ? r.height() >= r.width() && std::abs((r.left + r.right) / 2 - at) <= 3 && r.top <= middle && r.bottom >= middle
                           : r.width() > r.height() && std::abs((r.top + r.bottom) / 2 - at) <= 3 && r.left <= middle && r.right >= middle;
        });
    };
    const int rows = static_cast<int>(ys.size()) - 1, columns = static_cast<int>(xs.size()) - 1;
    std::vector<std::vector<char>> taken(static_cast<size_t>(rows), std::vector<char>(static_cast<size_t>(columns)));
    std::vector<Cell> out;
    const auto x = [&](int c) { return xs[static_cast<size_t>(c)]; };
    const auto y = [&](int r) { return ys[static_cast<size_t>(r)]; };
    for (int r = 0; r < rows; ++r)
        for (int c = 0; c < columns; ++c) {
            if (taken[static_cast<size_t>(r)][static_cast<size_t>(c)]) continue;
            Cell cell{r, c, 1, 1, "", r == 0, {}};
            while (c + cell.columns < columns && !taken[static_cast<size_t>(r)][static_cast<size_t>(c + cell.columns)] && !drawn(true, x(c + cell.columns), y(r), y(r + 1))) ++cell.columns;
            const auto open_below = [&] {
                for (int k = 0; k < cell.columns; ++k) if (drawn(false, y(r + cell.rows), x(c + k), x(c + k + 1))) return false;
                return true;
            };
            while (r + cell.rows < rows && open_below()) ++cell.rows;
            for (int i = 0; i < cell.rows; ++i) for (int k = 0; k < cell.columns; ++k) taken[static_cast<size_t>(r + i)][static_cast<size_t>(c + k)] = 1;
            cell.box = {x(c), y(r), x(c + cell.columns), y(r + cell.rows)};
            out.push_back(cell);
        }
    return out;
}


const Regex& caption_words() {
    static const Regex rx(R"(\A(?:figure|fig\.?|chart|diagram|map|graph|exhibit|photo|image|infographic|table|gambar|bagan|grafik|jadual|tabel|peta|hình|bảng|biểu đồ|larawan|talahanayan|рис(?:унок|\.)?|таблица|схема|圖表?|图表?|図表?|表|照片|写真|그림|도표|표|사진|รูปที่|ภาพที่|ตารางที่)\s*(?:[0-9０-９A-Z一二三四五六七八九十]|[.:：-]))", true);
    return rx;
}

std::string without_numbers(const std::string& text) {
    static const Regex digits(R"([0-9０-９]+)");
    return digits.sub("#", collapse(text));
}

}  // namespace

void Piece::add(const std::string& more, const std::string& link) {
    text += more;
    if (!words.empty() && words.back().link != link && words.back().text.back() == ' ' && !words.back().link.empty()) {
        words.back().text.pop_back();  // the gap after a link is not part of it
        put(words, " ", "");
    }
    put(words, more, link);
}

Box turned(const Box& b, int degrees, double width, double height) {
    switch (degrees) {
        case 90: return {height - b.bottom, b.left, height - b.top, b.right};
        case 180: return {width - b.right, height - b.bottom, width - b.left, height - b.top};
        case 270: return {b.top, width - b.right, b.bottom, width - b.left};
        default: return b;
    }
}

Box unturned(const Box& b, int degrees, double width, double height) {
    const bool side = degrees == 90 || degrees == 270;
    return turned(b, (360 - degrees) % 360, side ? height : width, side ? width : height);
}

Item fill_table(std::vector<Cell> cells, std::vector<Piece>& pieces, const std::vector<int>* owner) {
    Item out;
    out.part = Part::table;
    std::vector<char> used(pieces.size());
    int at = -1;
    for (auto& cell : cells) {
        ++at;
        double line = -1e9;
        for (size_t i = 0; i < pieces.size(); ++i) {
            if (used[i] || !(owner ? (*owner)[i] == at : holds(cell.box, pieces[i].box))) continue;
            used[i] = 1;
            if (cell.text.empty()) cell.text = pieces[i].text;
            else if (std::abs(middle_y(pieces[i].box) - line) < 0.5 * pieces[i].size) cell.text += (spaced(cell.text, pieces[i].text) ? " " : "") + pieces[i].text;
            else cell.text += "\n" + pieces[i].text;
            line = middle_y(pieces[i].box);
        }
        if (out.cells.empty()) out.box = cell.box;
        out.box.add(cell.box);
        out.rows = std::max(out.rows, cell.row + cell.rows);
        out.columns = std::max(out.columns, cell.column + cell.columns);
        out.cells.push_back(std::move(cell));
    }
    size_t i = 0;
    std::erase_if(pieces, [&](const auto&) { return used[i++] != 0; });
    return out;
}

void join_ocr(PageContent& page, std::vector<Piece> read, bool replace) {
    if (replace) page.pieces.clear();
    else std::erase_if(read, [&](const auto& one) {
        double covered = 0;
        for (const auto& own : page.pieces) covered += one.box.overlap(own.box);
        return covered > 0.2 * one.box.area();
    });
    page.pieces.insert(page.pieces.end(), std::make_move_iterator(read.begin()), std::make_move_iterator(read.end()));
}

Tree lay_out(std::vector<PageContent> pages, const ReadingOrder& order) {
    Tree tree;
    tree.media_type = "application/pdf";
    std::vector<std::vector<Block>> laid;
    std::map<double, size_t> sizes;  // letters at each size, to know the body text's
    for (auto& page : pages) {
        const int number = static_cast<int>(laid.size()) + 1;
        tree.pages[number] = {page.width, page.height};
        const auto upright = static_cast<size_t>(std::count_if(page.pieces.begin(), page.pieces.end(), [](const auto& p) { return p.vertical; }));
        // Columns of letters that run down are read from the right: a page turned on its side.
        const int turn = upright * 2 > page.pieces.size() ? 270 : page.turn;
        double width = page.width, height = page.height;
        for (auto& p : page.pieces) p.box = turned(p.box, turn, page.width, page.height);
        for (auto* boxes : {&page.images, &page.drawings, &page.rules}) for (auto& b : *boxes) b = turned(b, turn, page.width, page.height);
        if (turn == 90 || turn == 270) std::swap(width, height);
        for (auto& region : page.regions) region.box = turned(region.box, turn, page.width, page.height);
        std::vector<Block> found = named_blocks(page.regions, page.pieces);
        if (!found.empty()) for (auto* boxes : {&page.images, &page.drawings, &page.rules}) boxes->clear();
        std::vector<Box> plain;  // drawn lines that make no table
        for (const auto& group : touching(page.rules, 3)) {
            auto pieces = page.pieces;
            auto cells = ruled_cells(page.rules, group);
            const auto inside = cells.empty() ? 0 : std::count_if(cells.begin(), cells.end(), [&](const auto& cell) {
                return std::any_of(pieces.begin(), pieces.end(), [&](const auto& p) { return holds(cell.box, p.box); });
            });
            if (inside >= 2 && static_cast<size_t>(inside) * 5 >= cells.size() * 2) {
                Block block;
                block.table = fill_table(std::move(cells), pieces);
                block.box = block.table->box;
                found.push_back(std::move(block));
                page.pieces = std::move(pieces);
            } else {
                for (const auto i : group) plain.push_back(page.rules[i]);
            }
        }
        for (const auto& image : page.images)
            if (image.width() >= 20 && image.height() >= 20 && image.area() < 0.9 * width * height) {
                Block block;
                block.picture = block.box = image;
                found.push_back(std::move(block));
            }
        page.drawings.insert(page.drawings.end(), plain.begin(), plain.end());
        std::erase_if(page.drawings, [&](const auto& b) { return b.area() > 0.8 * width * height; });
        for (const auto& group : touching(page.drawings, 12)) {
            Box all = page.drawings[group.front()];
            for (const auto i : group) all.add(page.drawings[i]);
            if (group.size() < 5 || all.width() < 40 || all.height() < 40) continue;
            if (std::any_of(found.begin(), found.end(), [&](const auto& b) { return b.box.overlap(all) > 0.5 * all.area(); })) continue;
            Block block;
            block.picture = block.box = all;
            found.push_back(std::move(block));
        }
        for (auto& block : blocks_of(page.pieces)) found.push_back(std::move(block));
        for (const auto& b : found) if (!b.table && !b.picture) sizes[std::round(b.size * 2) / 2] += b.text.size();
        std::vector<Box> boxes;
        for (const auto& b : found) boxes.push_back(b.box);
        std::vector<Block> ordered;
        if (order.cut) for (const auto i : column_order(boxes, order, width, height)) ordered.push_back(std::move(found[i]));
        else {
            std::stable_sort(found.begin(), found.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
            ordered = std::move(found);
        }
        for (auto& b : ordered) {
            b.box = unturned(b.box, turn, page.width, page.height);
            if (b.table) { b.table->box = b.box; for (auto& cell : b.table->cells) cell.box = unturned(cell.box, turn, page.width, page.height); }
        }
        laid.push_back(std::move(ordered));
    }

    double body = 0;
    size_t most = 0;
    for (const auto& [size, letters] : sizes) if (letters > most) { most = letters; body = size; }
    std::map<std::string, std::set<size_t>> margins;  // words at the top or foot of several pages
    const auto edge = [&](const Block& b, size_t page) { return !b.table && !b.picture && b.lines <= 2 && (b.box.bottom < 0.1 * pages[page].height || b.box.top > 0.9 * pages[page].height); };
    for (size_t p = 0; p < laid.size(); ++p) for (const auto& b : laid[p]) if (edge(b, p)) margins[without_numbers(b.text)].insert(p);
    const auto running = [&](const Block& b, size_t p) {
        if (b.part) return *b.part == Part::page_header || *b.part == Part::page_footer;
        static const Regex number_only(R"(\A[\s\-–—|/#pPage]*[0-9０-９]{1,4}[\s\-–—|/0-9of]*\z)");
        return edge(b, p) && (margins[without_numbers(b.text)].size() >= std::min<size_t>(3, std::max<size_t>(2, laid.size())) || number_only.search(b.text));
    };
    const auto heading = [&](const Block& b) {
        if (b.part) return *b.part == Part::heading;
        static const Regex letter(R"([^\W\d_])");
        if (b.lines > 3 || py_len(b.text) > 200 || starts_list(b.text) || !letter.search(b.text)) return false;
        const auto last = utf8_decode(b.text).back();
        // The height of letters read by OCR varies with the letters in the line.
        if (b.size >= (b.ocr ? 1.5 : 1.15) * body) return py_len(b.text) > 1;
        return b.bold && b.lines <= 2 && last != '.' && last != ',' && last != 0x3002 && last != ':' && b.size >= 0.95 * body && py_len(b.text) > 1;
    };
    std::set<double, std::greater<>> levels;
    size_t written = 0, headed = 0;
    for (size_t p = 0; p < laid.size(); ++p) for (const auto& b : laid[p])
        if (!b.table && !b.picture && !running(b, p)) { ++written; if (heading(b)) { ++headed; levels.insert(std::round(b.size)); } }
    const bool named = std::any_of(pages.begin(), pages.end(), [](const auto& page) { return !page.regions.empty(); });
    if (headed == written && !named) levels.clear();  // every line looks alike: nothing stands out

    for (size_t p = 0; p < laid.size(); ++p) {
        std::vector<size_t> pictures, tables, captions;
        for (auto& b : laid[p]) {
            Item item;
            if (b.table) {
                item = std::move(*b.table);
                tables.push_back(tree.items.size());
            } else if (b.picture) {
                item.part = Part::picture;
                pictures.push_back(tree.items.size());
            } else {
                item.text = b.text;
                item.words = std::move(b.words);
                const auto marker = starts_list(b.text) ? bullet().search(b.text) : std::nullopt;
                if (running(b, p)) item.part = b.box.top > 0.5 * pages[p].height ? Part::page_footer : Part::page_header;
                else if (b.part == Part::footnote) item.part = Part::footnote;
                else if (b.part ? *b.part == Part::caption : b.lines <= 6 && caption_words().search(b.text)) { item.part = Part::caption; captions.push_back(tree.items.size()); }
                else if (!levels.empty() && heading(b)) {
                    item.part = Part::heading;
                    item.level = 1 + static_cast<int>(std::distance(levels.begin(), levels.find(std::round(b.size))));
                } else if (marker && (!b.part || *b.part == Part::list_item)) {
                    item.part = Part::list_item;
                    item.level = 0;
                    item.marker = marker->group(1);
                    item.ordered = !Regex(R"(\A[•◦▪▫■□●○◆◇‣⁃∙·＊*\-–—]\z)").search(item.marker);
                    item.text = b.text.substr(marker->end);
                    for (size_t left = marker->end; left && !item.words.empty();) {
                        const auto gone = std::min(left, item.words.front().text.size());
                        item.words.front().text.erase(0, gone);
                        left -= gone;
                        if (item.words.front().text.empty()) item.words.erase(item.words.begin());
                    }
                } else if (b.part == Part::list_item) {
                    item.part = Part::list_item;
                    item.level = 0;
                    item.marker = "-";
                }
            }
            item.page = static_cast<int>(p) + 1;
            item.box = {std::clamp(b.box.left, 0.0, pages[p].width), std::clamp(b.box.top, 0.0, pages[p].height), std::clamp(b.box.right, 0.0, pages[p].width), std::clamp(b.box.bottom, 0.0, pages[p].height)};
            tree.items.push_back(std::move(item));
        }
        for (const auto c : captions) {  // to the nearest picture or table above or below it
            const auto& words = tree.items[c].box;
            std::optional<size_t> best;
            double nearest = 40;
            for (const auto* group : {&pictures, &tables}) for (const auto i : *group) {
                const auto& b = tree.items[i].box;
                if (std::min(b.right, words.right) <= std::max(b.left, words.left)) continue;
                const double away = std::max({0.0, words.top - b.bottom, b.top - words.bottom});
                if (away < nearest && tree.items[i].captions.empty()) { nearest = away; best = i; }
            }
            if (best) tree.items[*best].captions.push_back(c);
        }
    }
    return tree;
}

}  // namespace ghn::docs
