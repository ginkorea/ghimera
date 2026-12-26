#include "documents.hpp"

#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <cmath>
#include <filesystem>
#include <set>

#include "docx.hpp"
#include "page_inference.hpp"
#include "pdf_layout.hpp"
#include "record_json.hpp"
#include "rx.hpp"
#include "sealed.hpp"
#include "strict.hpp"
#include "util.hpp"

namespace ghn::docs {

using ai::fields;
using strict::refuse;

namespace {

std::string file_path(strict::Model& m, const std::string& key, bool required) {
    const auto path = m.str(key, "", required);
    if (!path.empty() && (path[0] != '/' || path.find("/../") != std::string::npos)) refuse(m.where() + "." + key, "is an absolute path");
    return path;
}

json::Value read_ocr(const json::Value& raw, const std::vector<std::string>& languages) {
    strict::Model m(raw, "documents.ocr");
    const auto wanted = m.strs("languages");
    if (wanted.empty()) refuse("documents.ocr.languages", "names at least one of tesseract_languages");
    std::set<std::string> seen;
    for (const auto& one : wanted)
        if (one == "osd" || std::find(languages.begin(), languages.end(), one) == languages.end() || !seen.insert(one).second) refuse("documents.ocr.languages", "holds each of its languages once, all of them in tesseract_languages");
    const auto segmentation = m.integer("page_segmentation", 3, 1, 13);
    if (segmentation == 2) refuse("documents.ocr.page_segmentation", "is not 2, which reads nothing");
    if (m.literal("orientation", "preserve", {"preserve", "detect"}) == "detect" && std::find(languages.begin(), languages.end(), "osd") == languages.end())
        refuse("documents.ocr.orientation", "needs osd in tesseract_languages");
    m.flt("minimum_orientation_confidence", 15, 0, true);
    m.literal("mode", "default", {"default", "full_page", "layout_regions", "pdf_aware_layout_regions"});
    m.flt("scale", 3, 0, false, 20);
    m.finish();
    return m.out();
}

json::Value read_media(const json::Value& raw) {
    strict::Model m(raw, "documents.media");
    m.literal("schema", "", {"ghimera.document-media/1"}, true);
    std::set<std::string> seen;
    for (const auto& type : m.strs("pdf_download_types"))
        if ((type != "application/octet-stream" && type != "binary/octet-stream") || !seen.insert(type).second)
            refuse("documents.media.pdf_download_types", "holds application/octet-stream and binary/octet-stream, each once at most");
    m.finish();
    return m.out();
}

}  // namespace

DocumentSettings read_document_settings(const json::Value& raw) {
    strict::Model m(raw, "documents");
    DocumentSettings s;
    m.literal("schema", "", {"ghimera.native-documents/1"}, true);
    s.bubblewrap = file_path(m, "bubblewrap", true);
    s.work_directory = file_path(m, "work_directory", true);
    if (s.work_directory.size() < 2) refuse("documents.work_directory", "is a private folder of its own");
    s.pdfium = file_path(m, "pdfium_library", false);
    s.tesseract = file_path(m, "tesseract_library", false);
    s.tessdata = file_path(m, "tessdata_directory", false);
    s.layouts = file_path(m, "layouts_directory", false);
    s.languages = m.strs("tesseract_languages");
    static const Regex name(R"(\A[A-Za-z][A-Za-z0-9_]*\z)");
    for (const auto& one : s.languages) if (!name.search(one)) refuse("documents.tesseract_languages", "holds names of language files, like eng or chi_tra");
    if (std::set(s.languages.begin(), s.languages.end()).size() != s.languages.size()) refuse("documents.tesseract_languages", "names each language once");
    if (!s.languages.empty() && (s.tesseract.empty() || s.tessdata.empty())) refuse("documents.tesseract_languages", "needs tesseract_library and tessdata_directory");
    s.workers = static_cast<int>(m.integer("max_workers", s.workers, 1, 32));
    s.cpu_threads = static_cast<int>(m.integer("cpu_threads", s.cpu_threads, 1, 256));
    s.memory_mb = m.integer("max_memory_mb", s.memory_mb, 128, 65536);
    s.timeout_seconds = m.flt("timeout_seconds", s.timeout_seconds, 0, false, 86400);
    s.max_input_bytes = m.integer("max_input_bytes", s.max_input_bytes, 1, 32 << 20);
    s.max_output_bytes = m.integer("max_output_bytes", s.max_output_bytes, 1, 60 << 20);
    s.max_text_chars = m.integer("max_text_chars", s.max_text_chars, 1);
    s.max_links = m.integer("max_links", s.max_links, 1, 100000);
    s.max_pages = m.integer("max_pages", s.max_pages, 1, 100000);
    m.integer("max_archive_entries", 2000, 1, 1000000);
    m.integer("max_expanded_bytes", 64 << 20, 1, 1LL << 32);
    m.flt("max_compression_ratio", 1000, 0, false, 1e9);
    m.integer("max_pixels_per_page", 40000000, 1, 400000000);
    if (const auto* order = m.get("reading_order")) {
        read_order(*order, "documents.reading_order");
        s.reading_order = *order;
    } else {
        s.reading_order = fields({{"schema", "chimera.reading-order/1"}, {"method", "xy_cut"}, {"column_direction", "left_to_right"}, {"min_column_gap_ratio", 0.015}, {"min_row_gap_ratio", 0.015}, {"max_recursion_depth", 32}});
    }
    m.put("reading_order", s.reading_order);
    if (const auto* ocr = m.get("ocr")) { s.ocr = read_ocr(*ocr, s.languages); m.put("ocr", s.ocr); }
    if (const auto* media = m.get("media")) { s.media = read_media(*media); m.put("media", s.media); }
    if (const auto* files = m.get("files")) {
        if (!files->is_array()) refuse("documents.files", "is a list of tables with path, sha256 and size_bytes");
        json::Array kept;
        std::set<std::string> seen;
        for (const auto& one : files->as_array()) {
            strict::Model f(one, "documents.files[" + std::to_string(kept.size()) + "]");
            const auto path = file_path(f, "path", true), sha = f.str("sha256", "", true);
            const auto bytes = f.integer("size_bytes", 0, 1);
            f.finish();
            if (!Regex(R"(\A[0-9a-f]{64}\z)").search(sha) || !seen.insert(path).second) refuse(f.where(), "gives each file once, with its SHA-256 in small letters");
            s.files.push_back({path, sha, bytes});
            kept.push_back(f.out());
        }
        m.put("files", kept);
    }
    if (const auto* models = m.get("page_models")) {
        std::vector<std::string> pinned;
        for (const auto& one : s.files) pinned.push_back(one.path);
        const auto selected = read_page_models(*models, pinned, "documents.page_models");
        if (inference_version().empty())
            refuse("documents.page_models", "onnxruntime is not part of this program. Build with GHN_ONNX or use the Python document worker");
        if (s.pdfium.empty()) refuse("documents.page_models", "needs pdfium_library");
        if (!s.ocr.is_null() && !selected.recognition.empty()) refuse("documents.ocr", "select either Tesseract or page_models.rapidocr");
        m.put("page_models", *models);
    } else if (!s.ocr.is_null() && s.ocr.str("mode").ends_with("layout_regions")) {
        refuse("documents.ocr.mode", "requires page_models for region detection");
    }
    m.finish();
    s.limits = json::Value::object();
    for (const auto* key : {"max_text_chars", "max_links", "max_pages", "max_archive_entries", "max_expanded_bytes", "max_compression_ratio", "max_pixels_per_page"}) s.limits.set(key, *m.out().find(key));
    s.record = m.out();
    return s;
}

MediaKind resolve_media(const std::string& content_type, const std::string& body, const json::Value& media) {
    const auto declared = ascii_lower(py_strip(content_type.substr(0, content_type.find(';'))));
    MediaKind out;
    std::string method = "declared";
    if (declared == "application/pdf" || declared == kDocxType) {
        out.type = declared;
    } else if (media.is_null() ? !declared.starts_with("text/") && body.starts_with("%PDF-") :
               body.starts_with("%PDF-") && [&] { const auto& types = media.find("pdf_download_types")->as_array(); return std::find(types.begin(), types.end(), json::Value(declared)) != types.end(); }()) {
        out.type = "application/pdf";
        method = "pdf_header_at_start";
    } else {
        throw DocumentError("content_type_unwanted: " + (declared.empty() ? "no type" : declared) + " is not a document this reader takes");
    }
    if (!media.is_null())
        out.evidence = fields({{"schema", "ghimera.document-media-evidence/1"}, {"declared_content_type", content_type}, {"resolved_content_type", out.type}, {"method", method},
                               {"source_sha256", sha256_hex(body)}, {"config_digest", ai::record_digest(media)}});
    return out;
}

// ── engine files ──

EngineFiles::Known EngineFiles::look(const std::string& path, bool read) {
    struct stat about{};
    if (::stat(path.c_str(), &about) != 0 || !S_ISREG(about.st_mode)) throw std::runtime_error("documents: the file " + path + " is not there");
    return {read ? sha256_hex(read_file(path)) : "", static_cast<long long>(about.st_size), about.st_mtim.tv_sec * 1000000000LL + about.st_mtim.tv_nsec, about.st_ino};
}

EngineFiles::EngineFiles(const DocumentSettings& s) {
    std::vector<std::string> paths;
    for (const auto& path : {s.pdfium, s.tesseract}) if (!path.empty()) paths.push_back(path);
    for (const auto& language : s.languages) paths.push_back(s.tessdata + "/" + language + ".traineddata");
    for (const auto& path : paths) known_.emplace(path, look(path, true));
    if (s.files.empty()) return;
    std::set<std::string> pinned;
    for (const auto& pin : s.files) {
        const auto found = known_.contains(pin.path) ? known_.at(pin.path) : look(pin.path, true);
        if (found.bytes != pin.bytes || found.sha256 != pin.sha256) throw std::runtime_error("documents: the file " + pin.path + " is not the one pinned in files");
        known_.insert_or_assign(pin.path, found);
        pinned.insert(pin.path);
    }
    for (const auto& path : paths) if (!pinned.contains(path)) throw std::runtime_error("documents: files pins some engine files but not " + path);
}

void EngineFiles::check() const {
    for (const auto& [path, was] : known_) {
        const auto now = look(path, false);
        if ((now.bytes != was.bytes || now.changed != was.changed || now.node != was.node) && look(path, true).sha256 != was.sha256)
            throw std::runtime_error("documents: the file " + path + " changed while the collector runs; restart it to use the new one");
    }
}

// ── the reader ──

Documents::Documents(const json::Value& raw) : settings_(read_document_settings(raw)), digest_(ai::content_digest_of(settings_.record)), files_(settings_) {
    revision_ = "ghimera-native-documents/1";
    for (const auto& [name, path] : {std::pair{"pdfium", settings_.pdfium}, {"tesseract", settings_.tesseract}})
        if (!path.empty()) revision_ += std::string("+") + name + "@sha256:" + files_.digest(path).substr(0, 16);
    if (settings_.record.find("page_models")) revision_ += "+onnxruntime@" + inference_version();
    if (::access(settings_.bubblewrap.c_str(), X_OK) != 0) throw std::runtime_error("documents: bubblewrap is not at " + settings_.bubblewrap + ", and no file is opened without it");
}

std::vector<std::string> Documents::command() const {
    // One answer is one file, and each processor of the helper has the whole time for it.
    std::vector<std::string> arguments{"document-helper", "--memory-mb", std::to_string(settings_.memory_mb), "--cpu-seconds",
                                       std::to_string(static_cast<long long>(std::ceil(settings_.timeout_seconds)) * settings_.cpu_threads + 5)};
    SealedView view{true, {}, {{"OMP_THREAD_LIMIT", std::to_string(settings_.cpu_threads)}}};
    for (const auto& [option, path] : {std::pair{"--pdfium", settings_.pdfium}, {"--tesseract", settings_.tesseract}, {"--tessdata", settings_.tessdata}}) {
        if (path.empty()) continue;
        arguments.insert(arguments.end(), {option, path});
        // Tesseract's own libraries lie beside it when it does not come with the system.
        view.files.insert(option == std::string("--tesseract") ? path.substr(0, path.rfind('/')) : path);
    }
    if (const auto* models = settings_.record.find("page_models")) {
        std::vector<std::string> pins;
        for (const auto& pin : settings_.files) pins.push_back(pin.path);
        for (const auto& path : read_page_models(*models, pins, "documents.page_models").files()) view.files.insert(path);
    }
    return sealed_command(settings_.bubblewrap, arguments, view);
}

json::Value Documents::ask(const std::string& op, json::Value request, const std::function<bool()>& cancelled, double timeout_seconds) {
    files_.check();
    {
        std::lock_guard lock(starting_);
        if (!helpers_) {
            WorkerPool pool;
            pool.processes = settings_.workers;
            pool.directory = settings_.work_directory;
            pool.fresh = true;
            pool.sealed = true;
            helpers_ = std::make_unique<Worker>(command(), settings_.timeout_seconds, 20.0, cancelled, pool);
        }
    }
    try {
        return helpers_->call(op, std::move(request), timeout_seconds > 0 ? timeout_seconds : settings_.timeout_seconds, cancelled);
    } catch (const std::runtime_error& e) {
        const std::string why = e.what(), refused = "worker refused " + op + ": ";
        if (starts_with(why, refused)) throw DocumentError(why.substr(refused.size()));
        // Killed by a limit, or by the file: that is about this file too, and the next one gets a new child.
        if (why == "worker: exited" || why == "worker: transport closed" || why == "worker: request deadline exceeded") throw DocumentError("the reader stopped on this file: over timeout_seconds or max_memory_mb, or the file breaks it");
        throw;
    }
}

json::Value Documents::read(const Source& source, const std::function<bool()>& cancelled) {
    if (source.body.empty() || static_cast<long long>(source.body.size()) > settings_.max_input_bytes) throw DocumentError("the document is empty or over max_input_bytes");
    const auto media = resolve_media(source.content_type, source.body, settings_.media);
    const bool docx = media.type == kDocxType;
    files_.check();  // a cache hit also requires the approved libraries and models
    const auto sha = sha256_hex(source.body), name = sha + "\n" + source.content_type + "\n" + source.url;
    {
        std::lock_guard lock(remembering_);
        for (const auto& [which, held] : read_) if (which == name) return held;
    }
    auto request = fields({{"body_b64", base64_encode(source.body)}, {"kind", docx ? "docx" : "pdf"}, {"source_sha256", sha}, {"final_url", source.url}, {"limits", settings_.limits},
                                                     {"reading_order", settings_.reading_order}, {"ocr", settings_.ocr}});
    const auto* models = settings_.record.find("page_models");
    if (!docx && models) {
        request.set("page_models", *models);
        request.set("files", *settings_.record.find("files"));
        request.set("cpu_threads", settings_.cpu_threads);
    }
    const bool standard = !docx && (models || !settings_.ocr.is_null());
    const auto answer = ask("read_document", std::move(request), cancelled);
    const auto text = answer.str("text"), layout = answer.str("layout");
    if (static_cast<long long>(text.size() + layout.size()) > settings_.max_output_bytes) throw DocumentError("what the document gives is over max_output_bytes");
    auto evidence = fields({{"schema", media.evidence.is_null() ? "chimera.document-parse/1" : "chimera.document-parse/2"}});
    if (!media.evidence.is_null()) evidence.set("media", media.evidence);
    const auto rest = fields({{"source_sha256", sha}, {"source_url", source.url}, {"text_sha256", sha256_hex(text)}, {"layout_sha256", sha256_hex(layout)}, {"config_digest", digest_},
                                             {"parser_revision", revision_}, {"pipeline", docx ? "docx" : standard ? "standard" : "native"},
                                             {"title_source", answer.find("titled")->as_bool() ? "heading" : "first_text"}, {"page_count", *answer.find("pages")}, {"table_count", *answer.find("tables")},
                                             {"artifact_manifest_digest", standard && !settings_.files.empty() ? json::Value(ai::record_digest(*settings_.record.find("files"))) : json::Value()},
                                             {"language_confidence", 0.0}, {"language_margin", 0.0}, {"language_sample_chars", 0}, {"omitted_links", *answer.find("omitted_links")}});
    for (const auto& [name, value] : rest.members()) evidence.set(name, value);
    json::Array links;
    for (const auto& one : answer.find("references")->as_array()) links.push_back(*one.find("target_url"));
    auto out = fields({{"title", *answer.find("title")}, {"text", text}, {"language", "und"}, {"links", links}, {"document_parse", evidence}, {"references", *answer.find("references")},
                       {"document_layout", fields({{"schema", "chimera.document-layout/1"}, {"docling_json", layout}, {"sha256", sha256_hex(layout)}})}});
    if (!settings_.layouts.empty()) {  // named by its digest, which the item's document_parse carries
        make_dirs(settings_.layouts);
        create_exclusive(settings_.layouts + "/" + sha256_hex(layout) + ".json", json::dump(fields({{"schema", "ghimera.kept-document/1"}, {"document_parse", evidence}, {"references", *answer.find("references")}, {"document_layout", *out.find("document_layout")}})));
    }
    std::lock_guard lock(remembering_);
    if (read_.size() >= 4) read_.erase(read_.begin());
    read_.emplace_back(name, out);
    return out;
}

json::Value Documents::pdf_text(const std::string& body, const std::function<bool()>& cancelled) {
    if (static_cast<long long>(body.size()) > settings_.max_input_bytes) throw DocumentError("the document is over max_input_bytes");
    return ask("pdf_text", fields({{"body_b64", base64_encode(body)}}), cancelled);
}

std::string Documents::language_digest(const std::string& language) const {
    if (std::find(settings_.languages.begin(), settings_.languages.end(), language) == settings_.languages.end()) throw std::invalid_argument("the language " + language + " is not in tesseract_languages");
    return files_.digest(settings_.tessdata + "/" + language + ".traineddata");
}

}  // namespace ghn::docs
