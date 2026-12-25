// Reading PDF, Word and picture files without Python (--documents FILE, ghimera.native-documents/1).
// Every file is opened by a fresh, locked-down child process: no network, no files but the libraries
// it needs, limits on memory and time. A site uses this reader when its document_config_sha256 is this
// file's digest; with the digest of a Python worker's policy it keeps using the worker.
#pragma once
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

#include "doc_tree.hpp"
#include "json.hpp"
#include "worker.hpp"

namespace ghn::docs {

struct DocumentSettings {
    std::string bubblewrap, work_directory, pdfium, tesseract, tessdata;
    std::string layouts;  // folder where the full structure of each document read is kept
    int workers = 1, cpu_threads = 1;
    long long memory_mb = 1536, max_input_bytes = 16 << 20, max_output_bytes = 32 << 20, max_text_chars = 500000, max_links = 200, max_pages = 200;
    double timeout_seconds = 120;
    std::vector<std::string> languages;  // Tesseract's language files, all that anything here may use
    json::Value limits, reading_order, ocr, media;  // media and ocr are null when not set
    struct Pin { std::string path, sha256; long long bytes; };
    std::vector<Pin> files;
    json::Value record;  // every setting with its default: what the digest is taken over
};
DocumentSettings read_document_settings(const json::Value& raw);

// ghimera.document-media-evidence/1 when a media table is set; the type it resolves to. Throws
// DocumentError for a type that is not read.
struct MediaKind { std::string type; json::Value evidence; };
MediaKind resolve_media(const std::string& content_type, const std::string& body, const json::Value& media);

// The files the engines are made of, by digest, read once and looked at again before each use.
class EngineFiles {
public:
    explicit EngineFiles(const DocumentSettings& settings);  // throws when one is missing or is not as pinned
    void check() const;                                      // throws when one has changed since
    const std::string& digest(const std::string& path) const { return known_.at(path).sha256; }

private:
    struct Known { std::string sha256; long long bytes, changed; unsigned long long node; };
    static Known look(const std::string& path, bool read);
    std::map<std::string, Known> known_;
};

class Documents {
public:
    explicit Documents(const json::Value& raw);

    const DocumentSettings& settings() const { return settings_; }
    const std::string& digest() const { return digest_; }
    bool reads_pdf() const { return !settings_.pdfium.empty(); }
    bool reads_pictures() const { return !settings_.tesseract.empty(); }

    struct Source { std::string url, content_type, body; };
    // The shape of the Python worker's read_document answer, with `references` and `document_layout`
    // beside it. The language is left as "und" for the collector's own detector.
    json::Value read(const Source& source, const std::function<bool()>& cancelled = {});
    json::Value pdf_text(const std::string& body, const std::function<bool()>& cancelled = {});
    // One operation of the helper (document_helper.cpp). DocumentError: the file was refused.
    json::Value ask(const std::string& op, json::Value request, const std::function<bool()>& cancelled = {}, double timeout_seconds = 0);
    std::string language_digest(const std::string& language) const;  // of its Tesseract file; throws when it is not listed
    std::string engine(const std::string& library) const { return files_.digest(library); }

private:
    std::vector<std::string> command() const;
    DocumentSettings settings_;
    std::string digest_, revision_;
    EngineFiles files_;
    std::mutex starting_, remembering_;
    std::vector<std::pair<std::string, json::Value>> read_;  // the last few, so that a second look costs nothing
    std::unique_ptr<Worker> helpers_;
};

std::unique_ptr<Documents> load_documents(const std::string& path);

// `ghimera-native document VERB ...`: policy, read, check and import (prints its usage).
int document_command(const std::vector<std::string>& arguments, std::ostream& out);

}  // namespace ghn::docs
