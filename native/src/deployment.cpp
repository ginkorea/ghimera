#include "deployment.hpp"
#include "retained.hpp"
#include "state.hpp"

#include <elf.h>
#include <unistd.h>

#include <filesystem>
#include <fstream>

#include "corpus.hpp"
#include "research_command.hpp"
#include "run_tools.hpp"
#include "record_shapes.hpp"
#include "record_json.hpp"
#include "util.hpp"

namespace ghn::deployment {
using json::Value;
namespace fs = std::filesystem;
namespace {
// Reject launch scripts and incompatible executables before any job is admitted.
// Administrators still approve the actual package, model files and browser digest.
void executable(const std::string& path, bool isolation) {
    std::error_code error;
    const auto resolved = fs::canonical(path, error);
    const auto name = resolved.filename().string();
    auto incompatible = [&] {
        throw std::invalid_argument(
            isolation ? "--native-only requires an installed native bubblewrap executable for the selected helper"
                      : "--native-only requires the pinned Chromium ELF executable, without a launcher script");
    };
    if (error || !fs::is_regular_file(resolved, error) || ::access(path.c_str(), X_OK) ||
        (isolation && name != "bwrap" && name != "bubblewrap") || name.starts_with("python") ||
        name.starts_with("pypy"))
        incompatible();
    Elf64_Ehdr header{};
    std::ifstream file(resolved, std::ios::binary);
    if (!file.read(reinterpret_cast<char*>(&header), sizeof header) ||
        std::string_view(reinterpret_cast<const char*>(header.e_ident), SELFMAG) != ELFMAG ||
        header.e_ident[EI_CLASS] != ELFCLASS64 || header.e_ident[EI_DATA] != ELFDATA2LSB ||
#if defined(__aarch64__)
        header.e_machine != EM_AARCH64 ||
#elif defined(__x86_64__)
        header.e_machine != EM_X86_64 ||
#endif
        (header.e_type != ET_EXEC && header.e_type != ET_DYN))
        incompatible();
}
}  // namespace

void isolator(const std::string& path) {
    executable(path, true);
}

void browser(const Value& policy) {
    isolator(policy.str("isolator"));
    executable(policy.str("executable"), false);
}

void store(const corpus::CorpusConfig& config) {
    if (!config.reranking) return;
    const auto& policy = *config.reranking;
    // The same factory enforces schema, build options and tokenizer support at execution.
    corpus::make_reranker(policy);
    isolator(policy.record.str("bubblewrap"));
    if (!corpus::artifact_problem(policy).empty())
        throw std::invalid_argument("store.reranking requires the exact approved model and tokenizer files");
}

void research_tools(const research::Recipe& recipe, const std::string& documents) {
    for (const auto* name : {"document_extraction", "visuals"})
        if (recipe.section(name) && documents.empty())
            throw std::invalid_argument(std::string("--native-only requires --documents for research.") + name);
    CurlServiceWire services;
    ai::RunTools tools(
        recipe.raw,
        ai::RunTools::Given{.documents = documents, .assistance = {}, .local_documents = {}, .now = {}, .connect = {}},
        services, [] { return false; });
    if (tools.documents) isolator(tools.documents->settings().bubblewrap);
    if (tools.browser) browser(tools.browser->policy());
    tools.files->check(recipe.collect, recipe.scoring);
    research::check_credentials(recipe, tools.files->services());
}

Value storage() {
    return ai::fields({{"new_state_page_bytes", State::initial_page_bytes()},
                       {"outbox_storage", retained::compress(retained::Store::outbox) ? "gzip" : "plain"},
                       {"receipt_storage", retained::compress(retained::Store::receipts) ? "gzip" : "plain"},
                       {"journal_storage", retained::compress(retained::Store::journal) ? "gzip" : "plain"},
                       {"result_storage", retained::compress(retained::Store::result) ? "gzip" : "plain"}});
}

Value operations(const Value& native, bool native_only, bool plugin, bool sealed_pages, bool publication,
                 bool delivery_queue, bool s3, const Value& service) {
    auto selected = ai::fields({{"acquisition", "native"},
                                {"maintenance", "native"},
                                {"verification", "native"},
                                {"delivery", delivery_queue ? "native_outbox"
                                             : s3           ? "native_s3"
                                                            : "native_directory"}});
    if (sealed_pages) selected.set("pages", "isolated_native");
    if (publication) selected.set("publication", "native_publisher");
    if (plugin) selected.set("worker", "external_plugin");
    for (const auto& op : native.as_array())
        selected.set(op.as_string(), "native");
    if (!service.is_null()) {
        selected.set("research", "same_executable");
        selected.set("models", "native_service_client");
        if (auto* corpus = service.find("corpus"); corpus && record::given(*corpus, "reranking"))
            selected.set("reranking", corpus->find("reranking")->str("runtime"));
    }
    auto runtime = storage();
    runtime.set("schema", "ghimera.deployment/1");
    runtime.set("native_only", native_only);
    runtime.set("operations", std::move(selected));
    return runtime;
}
}  // namespace ghn::deployment
