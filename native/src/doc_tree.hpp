// What a document says and where: headings, paragraphs, lists, tables, pictures and their captions,
// with the page and place each one stood at. Kept as a DoclingDocument, the format the Python worker
// keeps, so either version reads what the other kept; the text people read is its Markdown.
#pragma once
#include <map>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include "json.hpp"

namespace ghn::docs {

struct DocumentError : std::runtime_error {
    using std::runtime_error::runtime_error;
};

struct Box {  // points from the page's top left corner
    double left = 0, top = 0, right = 0, bottom = 0;
    double width() const { return right - left; }
    double height() const { return bottom - top; }
    double area() const { return width() > 0 && height() > 0 ? width() * height() : 0; }
    void add(const Box& other);
    double overlap(const Box& other) const;  // area in common
};

struct Words {
    std::string text;
    bool bold = false, italic = false;
    std::string link;  // as written in the document
};

struct Cell {
    int row = 0, column = 0, rows = 1, columns = 1;
    std::string text;
    bool header = false;
    Box box;
};

enum class Part { title, heading, text, list_item, caption, footnote, page_header, page_footer, table, picture };

struct Item {
    Part part = Part::text;
    std::string text;
    std::vector<Words> words;  // set when a paragraph holds links or emphasis; together they are its text
    int level = 1;             // of a heading; how deep a list item stands, from 0
    bool ordered = false;
    std::string marker;
    std::vector<Cell> cells;
    int rows = 0, columns = 0;
    int page = 0;  // from 1; 0 when the format has no pages
    Box box;
    std::vector<size_t> captions;  // items that say what this picture or table is
    std::string link;
};

struct Tree {
    std::string media_type;
    std::vector<Item> items;                         // in reading order
    std::map<int, std::pair<double, double>> pages;  // width and height in points
};

// A link where it stood: a chimera.document-reference/1 record for each one, in the order found.
struct Link {
    std::string url, words;
    json::Value record;
};

struct Reading {
    std::string title, text, layout;  // layout: the DoclingDocument, as JSON text
    bool titled = false;              // the title is a heading, not just the first words
    int pages = 0, tables = 0;
    std::vector<Link> links;
    long long omitted_links = 0;
};

std::string markdown(const Tree& tree);
Reading finish(const Tree& tree, const std::string& source_sha256, const std::string& base_url, long long max_text_chars, long long max_links);

}  // namespace ghn::docs
