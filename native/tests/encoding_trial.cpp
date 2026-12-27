// Isolate encoding cost on sealed, previously audited synthetic research runs.
#include <sys/resource.h>
#include <sys/stat.h>
#include <zstd.h>

#include <chrono>
#include <filesystem>
#include <iostream>
#include <map>
#include <set>

#include "json.hpp"
#include "private_store.hpp"
#include "util.hpp"

namespace fs = std::filesystem;
using namespace ghn;

namespace {
using Clock = std::chrono::steady_clock;

constexpr long long limit = 256LL << 20;

struct Usage {
    long long count = 0, logical = 0, allocated = 0, decoded = 0;
    double encode = 0, decode = 0;
};

void require(bool ok) {
    if (!ok) throw std::runtime_error("encoding trial failed");
}

std::string encode(const std::string& data, const std::string& format) {
    if (format == "json") return data;
    if (format == "gzip") return gzip_deterministic(data);
    std::string out(ZSTD_compressBound(data.size()), '\0');
    auto size = ZSTD_compress(out.data(), out.size(), data.data(), data.size(), format == "zstd3" ? 3 : 9);
    require(!ZSTD_isError(size));
    out.resize(size);
    return out;
}

std::string decode(const std::string& data, size_t length, const std::string& format) {
    if (format == "json") return data;
    if (format == "gzip") return gunzip(data);
    std::string out(length, '\0');
    require(ZSTD_decompress(out.data(), length, data.data(), data.size()) == length);
    return out;
}

void measure(const fs::path& root, const fs::path& output, const std::string& format) {
    static const std::set<std::string> names{"header.json",     "ledger.jsonl",          "summary.json",
                                             "checkpoint.json", "research-control.json", "source-control.json",
                                             "result.json"};
    require(fs::create_directory(output));
    fs::permissions(output, fs::perms::owner_all);
    std::map<std::string, Usage> rows;
    auto all = json::Value::object();
    int count = 0;
    const auto started = Clock::now();
    const auto initial_cpu = std::clock();
    for (const auto& folder : fs::directory_iterator(root / "runs")) {
        auto id = folder.path().filename();
        require(fs::is_regular_file(folder.path() / "summary.json"));
        for (const auto& name : names) {
            const auto file =
                name == "result.json" ? root / "research" / (id.string() + ".output") / name : folder.path() / name;
            if (!fs::exists(file)) {
                require(name == "source-control.json" || name == "research-control.json" || name == "checkpoint.json");
                continue;
            }
            auto& row = rows[name];
            const auto data = read_private_file(file, limit);
            row.decoded += data.size();
            auto start = Clock::now();
            auto stored = encode(data, format);
            auto elapsed = [&] { return std::chrono::duration<double>(Clock::now() - start).count(); };
            row.encode += elapsed();
            const auto target = output / std::to_string(++count);
            write_private_file_once(target, stored);
            struct stat info{};
            require(::lstat(target.c_str(), &info) == 0);
            row.allocated += info.st_blocks * 512;
            row.logical += info.st_size;
            ++row.count;
            auto back = read_private_file(target, limit + (1 << 20));
            require(back == stored);
            start = Clock::now();
            auto reconstructed = decode(back, data.size(), format);
            row.decode += elapsed();
            require(reconstructed == data && sha256_hex(reconstructed) == sha256_hex(data));
        }
    }
    require(count > 0);
    rusage resources{};
    require(::getrusage(RUSAGE_SELF, &resources) == 0);
    all.set("seconds", std::chrono::duration<double>(Clock::now() - started).count());
    all.set("cpu", double(std::clock() - initial_cpu) / CLOCKS_PER_SEC);
    all.set("peak_kib", static_cast<long long>(resources.ru_maxrss));
    all.set("linux_writes", resources.ru_oublock * 512LL);
    all.set("codec", format);
    all.set("zstd_version", ZSTD_versionString());
    auto files = json::Value::object();
    for (const auto& [name, row] : rows) {
        auto record = json::Value::object();
        record.set("verified", row.count);
        record.set("bytes", row.logical);
        record.set("source_bytes", row.decoded);
        record.set("allocated", row.allocated);
        record.set("encode", row.encode);
        record.set("decode", row.decode);
        files.set(name, record);
    }
    all.set("files", std::move(files));
    std::cout << json::dump(all) << '\n';
}
}  // namespace

int main(int argc, char** argv) {
    const std::set<std::string> formats{"json", "gzip", "zstd3", "zstd9"};
    if (argc != 4 || !formats.contains(argv[3])) return 2;
    measure(argv[1], argv[2], argv[3]);
}
