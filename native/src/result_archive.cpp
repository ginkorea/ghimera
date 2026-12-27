#include "result_archive.hpp"

#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <cstring>
#include <filesystem>
#include <vector>

#include "retained.hpp"
#include "record_json.hpp"
#include "record_shapes.hpp"
#include "research_recipe.hpp"

namespace ghn::research {

using ai::fields;

namespace {

void bound(long long bytes) {
    if (bytes <= 0) throw std::invalid_argument("a byte limit is above 0");
}

std::vector<std::string> files_in(const std::string& path) {
    std::vector<std::string> out;
    for (const auto& entry : std::filesystem::directory_iterator(path)) out.push_back(entry.path().filename().string());
    std::sort(out.begin(), out.end());
    return out;
}

Value read_file_of(const std::string& path, const char* name, const char* shape, long long most) {
    return record::parse(shape, read_private_file(path + "/" + name, most));
}

}  // namespace

std::string bounded_file(const std::string& path, long long most_bytes) {
    bound(most_bytes);
    const Descriptor file(::open(path.c_str(), O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC));
    if (!file) throw DatabaseError("cannot open " + path + ": " + std::strerror(errno));
    struct stat info{};
    if (::fstat(file.get(), &info) || !S_ISREG(info.st_mode) || info.st_size > most_bytes) throw std::invalid_argument(path + " is no plain file within its byte limit");
    std::string out(static_cast<size_t>(info.st_size) + 1, '\0');
    size_t held = 0;
    for (ssize_t n; held < out.size() && (n = ::read(file.get(), out.data() + held, out.size() - held)) != 0;) {
        if (n < 0) throw DatabaseError("cannot read " + path);
        held += static_cast<size_t>(n);
    }
    if (held > static_cast<size_t>(info.st_size)) throw std::invalid_argument(path + " grew while it was read");
    out.resize(held);
    return out;
}

ResultArchive::ResultArchive(std::string path, std::string run_id) : path_(std::move(path)), run_id_(std::move(run_id)) {
    if (!path_.starts_with('/')) throw std::invalid_argument("the output directory is an absolute path");
    check_private_directory(path_);
    directory_.reset(::open(path_.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC));
    if (!directory_) throw DatabaseError("cannot open " + path_);
}

void ResultArchive::lock() {
    if (::flock(directory_.get(), LOCK_EX | LOCK_NB)) throw DatabaseError("another process is using " + path_);
}

ResultArchive ResultArchive::create(const std::string& path, const std::string& run_id) {
    if (!path.starts_with('/')) throw std::invalid_argument("the output directory is an absolute path");
    if (!valid_run_id(run_id)) throw std::invalid_argument("this is no name of a run: " + run_id);
    refuse_symlinks(path);
    if (::mkdir(path.c_str(), 0700)) throw DatabaseError("cannot make " + path + ": " + std::strerror(errno));
    sync_directory(std::filesystem::path(path).parent_path().string());
    return ResultArchive(path, run_id);
}

ResultArchive ResultArchive::reserve(const std::string& path, const Value& reservation, long long most_bytes) {
    const auto data = record::text(record::read("ArchiveReservation", reservation));
    bound(most_bytes);
    if (static_cast<long long>(data.size()) > most_bytes) throw std::invalid_argument("the output's reservation does not fit its byte limit");
    auto archive = create(path, reservation.str("run_id"));
    archive.lock();
    write_private_file_once(path + "/reservation.json", data);
    return archive;
}

ResultArchive ResultArchive::resume(const std::string& path, const Value& reservation, long long most_bytes) {
    bound(most_bytes);
    ResultArchive archive(path, reservation.str("run_id"));
    archive.lock();
    if (files_in(path) != std::vector<std::string>{"reservation.json"} || !(read_file_of(path, "reservation.json", "ArchiveReservation", most_bytes) == record::read("ArchiveReservation", reservation)))
        throw std::invalid_argument(path + " is not the unfinished output of this run, question and recipe");
    return archive;
}

Value ResultArchive::write(const Value& result, long long most_bytes) {
    bound(most_bytes);
    const auto data = record::text(record::read("ResearchResult", result));
    if (static_cast<long long>(data.size()) > most_bytes) throw std::invalid_argument("the result is " + std::to_string(data.size()) + " bytes, over max_result_bytes");
    auto receipt = record::read("ArchiveReceipt", fields({{"schema", "chimera.research-archive/1"}, {"run_id", run_id_}, {"result_sha256", sha256_hex(data)}, {"result_bytes", data.size()},
                                                          {"status", result.str("status")}, {"documents", result.find("harvest")->find("documents")->size()}}));
    retained::save(path_ + "/result.json", data, retained::compress(retained::Store::result));
    write_private_file_once(path_ + "/receipt.json", record::text(receipt));
    return receipt;
}

Value reservation_of(const std::string& run_id, const Recipe& recipe, const Value& request) {
    return fields({{"schema", "ghimera.command-output/1"}, {"run_id", run_id}, {"config_sha256", record::digest(recipe.record)}, {"request_sha256", ai::content_digest_of(request)}});
}

Sealed read_archive(const std::string& path, long long most_bytes) {
    bound(most_bytes);
    check_private_directory(path);
    Sealed out{read_file_of(path, "receipt.json", "ArchiveReceipt", most_bytes), {}};
    const auto declared = out.receipt.integer("result_bytes");
    if (declared <= 0 || declared > most_bytes) throw std::invalid_argument("archive result exceeds its read allowance");
    const auto data = retained::read(path + "/result.json", declared);
    if (static_cast<long long>(data.size()) != out.receipt.integer("result_bytes") || sha256_hex(data) != out.receipt.str("result_sha256"))
        throw std::invalid_argument(path + ": the result is not the one its receipt names");
    out.result = record::parse("ResearchResult", data);
    const auto& harvest = *out.result.find("harvest");
    if (out.receipt.str("status") != out.result.str("status") || out.receipt.integer("documents") != static_cast<long long>(harvest.find("documents")->size()))
        throw std::invalid_argument(path + ": the receipt does not describe the result");
    if (std::filesystem::exists(path + "/reservation.json")) {
        const auto reservation = read_file_of(path, "reservation.json", "ArchiveReservation", most_bytes);
        if (reservation.str("run_id") != out.receipt.str("run_id") || reservation.str("config_sha256") != record::digest(*harvest.find("receipt")->find("effective_config")))
            throw std::invalid_argument(path + ": the result is of another run or recipe than the output was made for");
    }
    return out;
}

Sealed finished_output(const std::string& path, const Value& reservation, long long most_bytes, long long most_reservation_bytes) {
    bound(most_reservation_bytes);
    const auto result = retained::required(path + "/result.json").filename().string();
    if (files_in(path) != std::vector<std::string>{"receipt.json", "reservation.json", result} ||
        !(read_file_of(path, "reservation.json", "ArchiveReservation", most_reservation_bytes) == record::read("ArchiveReservation", reservation)))
        throw std::invalid_argument(path + " is not the finished output of this run, question and recipe");
    return read_archive(path, most_bytes);
}

}  // namespace ghn::research
