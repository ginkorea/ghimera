// Word (.docx) files as a document tree: headings, paragraphs, lists, tables, links, notes and pictures.
#pragma once
#include <string>
#include <map>

#include "doc_tree.hpp"

namespace ghn::docs {

struct ArchiveLimits {
    long long entries = 2000, expanded_bytes = 64 << 20;
    double compression_ratio = 1000;
};

// Shared OOXML container validation. Returns only inert XML and relationship parts.
std::map<std::string, std::string> read_package(const std::string& bytes, const ArchiveLimits& limits);

inline constexpr const char* kDocxType = "application/vnd.openxmlformats-officedocument.wordprocessingml.document";

// Throws DocumentError on an archive that is unsafe or too large before any of it is read as XML:
// too many entries, odd or repeated paths, links, encryption, a bomb, a DTD or an entity.
Tree read_docx(const std::string& bytes, const ArchiveLimits& limits);

}  // namespace ghn::docs
