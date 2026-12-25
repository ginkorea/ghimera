#include <algorithm>
#include <chrono>
#include <filesystem>
#include <ostream>

#include "documents.hpp"
#include "docx.hpp"
#include "record_json.hpp"
#include "record_shapes.hpp"
#include "spec.hpp"
#include "util.hpp"

namespace ghn::docs {
namespace {

using ai::fields;

const char* kUsage =
    "ghimera-native document VERB --documents FILE [options]\n"
    "  FILE is ghimera.native-documents/1: the libraries, folders and limits documents are read with.\n\n"
    "  policy                                 its digest, for a site's document_config_sha256, and every setting\n"
    "  read    --file PATH [--url URL] [--type TYPE] [--keep DIR]   one PDF or Word file as text\n"
    "  pages   --file PATH --scale N --keep DIR                     its pages as PNG pictures\n"
    "  check   --pdf PATH --source-url URL --expectations FILE --output-directory DIR\n"
    "          reads a PDF you know and compares it with chimera.pdf-expectations/1: words that must\n"
    "          appear, their order, the number of pages and the least number of tables\n";

std::string type_of(const std::string& file) { return ends_with(ascii_lower(file), ".docx") ? kDocxType : "application/pdf"; }

std::string bytes_of(const std::string& path, long long most) {
    File file(std::fopen(path.c_str(), "rb"), std::fclose);
    if (!file) throw std::invalid_argument("cannot read " + path);
    auto out = read_file_at(file.get(), 0, static_cast<size_t>(most) + 1);
    if (static_cast<long long>(out.size()) > most) throw DocumentError(path + " is over max_input_bytes");
    return out;
}

void keep(const std::string& folder, const std::string& name, const std::string& bytes) {
    if (!create_exclusive(folder + "/" + name, bytes)) throw std::runtime_error(folder + "/" + name + " is there already");
}

json::Value check_pdf(Documents& documents, const std::string& pdf, const std::string& url, const std::string& expectations, const std::string& folder) {
    const auto wanted = record::parse("PdfExpectations", read_file(expectations));
    make_dirs(folder);
    if (!std::filesystem::is_empty(folder)) throw std::invalid_argument(folder + " holds the record of another check");
    const auto body = bytes_of(pdf, documents.settings().max_input_bytes);
    const auto began = std::chrono::steady_clock::now();
    const auto read = documents.read({url, "application/pdf", body});
    const auto& parse = *read.find("document_parse");
    const auto text = read.str("text");
    if (parse.integer("page_count") != wanted.integer("page_count")) throw DocumentError("the PDF was read as " + std::to_string(parse.integer("page_count")) + " pages");
    if (parse.integer("table_count") < wanted.integer("minimum_table_count")) throw DocumentError("only " + std::to_string(parse.integer("table_count")) + " tables were found");
    for (const auto& one : wanted.find("required_text")->as_array())
        if (text.find(one.as_string()) == std::string::npos) throw DocumentError("these words are missing: " + one.as_string());
    size_t from = 0;
    for (const auto& one : wanted.find("ordered_text")->as_array()) {
        const auto at = text.find(one.as_string(), from);
        if (at == std::string::npos) throw DocumentError("these words are missing or stand too early: " + one.as_string());
        from = at + one.as_string().size();
    }
    const auto report = record::read("PdfAcceptanceReport", fields({{"schema", "chimera.pdf-acceptance/1"}, {"source_sha256", sha256_hex(body)}, {"source_url_claim", url}, {"fetch_verified", false},
                                                                    {"expectations_sha256", record::digest(wanted)}, {"seconds", std::chrono::duration<double>(std::chrono::steady_clock::now() - began).count()}, {"parse", parse}}));
    keep(folder, "source.pdf", body);
    keep(folder, "extracted.json", json::dump(read));
    keep(folder, "report.json", record::text(report));
    keep(folder, "expectations.json", record::text(wanted));
    keep(folder, "effective-config.json", json::dump(documents.settings().record));
    return report;
}

}  // namespace

int document_command(const std::vector<std::string>& arguments, std::ostream& out) {
    std::map<std::string, std::string> given;
    std::string verb;
    static const std::vector<std::string> known{"--documents", "--file", "--url", "--type", "--keep", "--scale", "--pdf", "--source-url", "--expectations", "--output-directory"};
    for (size_t i = 0; i < arguments.size(); ++i) {
        const auto& a = arguments[i];
        if (std::find(known.begin(), known.end(), a) != known.end() && i + 1 < arguments.size()) given[a] = arguments[++i];
        else if (verb.empty() && !starts_with(a, "--")) verb = a;
        else { out << kUsage; return 2; }
    }
    const auto needs = [&](std::initializer_list<const char*> names) { return std::all_of(names.begin(), names.end(), [&](const auto* name) { return !given[name].empty(); }); };
    if (!needs({"--documents"}) || !((verb == "policy") || (verb == "read" && needs({"--file"})) || (verb == "pages" && needs({"--file", "--scale", "--keep"})) ||
                                     (verb == "check" && needs({"--pdf", "--source-url", "--expectations", "--output-directory"})))) { out << kUsage; return 2; }
    const auto documents = load_documents(given["--documents"]);
    if (verb == "policy") {
        out << json::dump(fields({{"document_config_sha256", documents->digest()}, {"reads_pdf", documents->reads_pdf()}, {"reads_pictures", documents->reads_pictures()}, {"settings", documents->settings().record}})) << "\n";
        return 0;
    }
    if (verb == "check") {
        out << record::text(check_pdf(*documents, given["--pdf"], given["--source-url"], given["--expectations"], given["--output-directory"])) << "\n";
        return 0;
    }
    const auto body = bytes_of(given["--file"], documents->settings().max_input_bytes);
    if (verb == "read") {
        const auto type = given["--type"].empty() ? type_of(given["--file"]) : given["--type"];
        auto read = documents->read({given["--url"].empty() ? "file:" + std::filesystem::path(given["--file"]).filename().string() : given["--url"], type, body});
        if (!given["--keep"].empty()) {
            make_dirs(given["--keep"]);
            keep(given["--keep"], read.find("document_layout")->str("sha256") + ".json", json::dump(read));
        }
        read.erase("document_layout");
        out << json::dump(read) << "\n";
        return 0;
    }
    make_dirs(given["--keep"]);
    const auto& s = documents->settings();
    const auto limits = fields({{"scale", std::stod(given["--scale"])}, {"max_pages", s.max_pages}, {"max_pixels_per_page", *s.limits.find("max_pixels_per_page")}, {"max_image_bytes", s.max_output_bytes}});
    for (long long next = 0, count = 1; next < count;) {
        const auto drawn = documents->ask("draw_pages", fields({{"body_b64", base64_encode(body)}, {"first", next}, {"limits", limits}}));
        count = drawn.integer("page_count");
        for (const auto& page : drawn.find("pages")->as_array()) {
            const auto name = "page-" + std::to_string(++next) + ".png";
            keep(given["--keep"], name, record::unpack_standard(page.str("png")));
            out << json::dump(fields({{"file", given["--keep"] + "/" + name}, {"page", next}, {"width", *page.find("width")}, {"height", *page.find("height")}, {"sha256", *page.find("sha256")}})) << "\n";
        }
    }
    return 0;
}

std::unique_ptr<Documents> load_documents(const std::string& path) { return std::make_unique<Documents>(toml_to_json(read_file(path))); }

}  // namespace ghn::docs
