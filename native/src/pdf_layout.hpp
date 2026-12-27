// From the words and lines of a page to what people read: tables from their ruled lines, columns and
// blocks in reading order, headings, lists, captions, and running headers and footers set apart.
// Works on places and sizes only, so it does the same for a PDF's own text and for text read by OCR.
#pragma once
#include <optional>
#include <string>
#include <vector>

#include "doc_tree.hpp"
#include "strict.hpp"

namespace ghn::docs {

struct Piece {  // words that stand together on one line
    std::string text;
    Box box;
    double size = 0;  // height of the letters' line in points
    bool bold = false, vertical = false, hyphen = false;  // hyphen: the last word goes on in the next line
    bool ocr = false;
    double confidence = 1;
    std::vector<Words> words{};  // the text in parts, when some of it is a link

    void add(const std::string& more, const std::string& link);
};

struct Region {  // a part of the page that a layout model named
    Part part = Part::text;
    Box box;
    std::optional<Item> table;  // its cells, already filled
};

struct PageContent {
    double width = 0, height = 0;
    std::vector<Piece> pieces;
    std::vector<Box> images, drawings, rules;  // rules: thin lines, and the edges of drawn boxes
    std::vector<Region> regions;               // when set, these say what the page's parts are
    int turn = 0;                              // clockwise quarter turns, in degrees, that set it upright
};

struct ReadingOrder {  // chimera.reading-order/1
    bool cut = true;  // false: the order the file has them in ("vendor")
    bool right_to_left = false;
    double column_gap = 0.015, row_gap = 0.015;  // shares of the page's width and height
    int depth = 32;
};
ReadingOrder read_order(const json::Value& raw, const std::string& where);

// The places of `boxes` in the order they are read: whole columns first where a clear gap runs down
// the page, bands across the page before the columns below them. Throws std::invalid_argument.
std::vector<size_t> column_order(const std::vector<Box>& boxes, const ReadingOrder& order, double width, double height);

// A table from cells found on the page and the pieces of text that lie in them, or that `owner` gives
// to them by number; the pieces used are taken out.
Item fill_table(std::vector<Cell> cells, std::vector<Piece>& pieces, const std::vector<int>* owner = nullptr);

// A box after its page was turned clockwise by `degrees`, and back: width and height are those of the
// page before it was turned.
Box turned(const Box& box, int degrees, double width, double height);
Box unturned(const Box& box, int degrees, double width, double height);

Tree lay_out(std::vector<PageContent> pages, const ReadingOrder& order);

// Joins text read by OCR with a page's own: where both have words, the page's own stay.
void join_ocr(PageContent& page, std::vector<Piece> read, bool replace);

}  // namespace ghn::docs
