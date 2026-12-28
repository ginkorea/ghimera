// Compare sealed files from the synthetic ports import in a private scratch directory.
#include <sys/resource.h>
#include <sys/stat.h>
#include <arrow/api.h>
#include <arrow/io/memory.h>
#include <arrow/json/api.h>
#include <parquet/arrow/reader.h>
#include <parquet/arrow/writer.h>
#include <zstd.h>

#include <algorithm>
#include <iostream>
#include <stdexcept>
#include <string>
#include <vector>

#include "json.hpp"
#include "private_store.hpp"
#include "util.hpp"

namespace {
using ghn::json::Value;

void check(const arrow::Status& status) {
    if (!status.ok()) throw std::runtime_error(status.ToString());
}

template <class T> T take(arrow::Result<T> result) {
    check(result.status());
    return *std::move(result);
}

// Comparing Arrow tables alone misses loss during JSON inference. Rebuild the
// original wire representation from the decoded columns and check every byte.
Value restore(const arrow::Scalar& cell) {
    if (!cell.is_valid) return nullptr;
    switch (cell.type->id()) {
    case arrow::Type::STRING:
        return std::string(static_cast<const arrow::StringScalar&>(cell).view());
    case arrow::Type::INT64:
        return static_cast<const arrow::Int64Scalar&>(cell).value;
    case arrow::Type::DOUBLE:
        return static_cast<const arrow::DoubleScalar&>(cell).value;
    case arrow::Type::BOOL:
        return static_cast<const arrow::BooleanScalar&>(cell).value;
    case arrow::Type::STRUCT: {
        auto record = Value::object();
        const auto& members = static_cast<const arrow::StructScalar&>(cell).value;
        for (int i = 0; i < cell.type->num_fields(); ++i)
            record.set(cell.type->field(i)->name(), restore(*members.at(i)));
        return record;
    }
    case arrow::Type::LIST: {
        auto list = Value::array();
        const auto& values = static_cast<const arrow::ListScalar&>(cell).value;
        for (int64_t i = 0; i < values->length(); ++i)
            list.push(restore(*take(values->GetScalar(i))));
        return list;
    }
    default:
        throw std::runtime_error("unexpected column in ports fixture");
    }
}

long long linux_writes() {
    rusage usage{};
    if (getrusage(RUSAGE_SELF, &usage)) throw std::runtime_error("cannot read write counters");
    return 512LL * usage.ru_oublock;
}

struct Storage {
    long long length = 0, allocated = 0, charged = 0;

    std::string readback(const std::string& path, const std::string& data) {
        auto before = linux_writes();
        ghn::write_private_file_once(path, data);
        charged += linux_writes() - before;
        struct stat info{};
        if (lstat(path.c_str(), &info)) throw std::runtime_error("cannot measure allocation");
        length += info.st_size;
        allocated += 512LL * info.st_blocks;
        auto back = ghn::read_private_file(path, data.size());
        if (back != data) throw std::runtime_error("stored bytes changed");
        return back;
    }

    Value report() const {
        auto out = Value::object();
        out.set("bytes", length);
        out.set("allocated", allocated);
        out.set("linux_writes", charged);
        return out;
    }
};

void parquet_trial(const std::string& path, const std::string& source, Storage& costs) {
    auto input = std::make_shared<arrow::io::BufferReader>(arrow::Buffer::Wrap(source.data(), source.size()));
    auto pool = arrow::default_memory_pool();
    auto options = arrow::json::ReadOptions::Defaults();
    options.use_threads = false;
    auto parser = take(arrow::json::TableReader::Make(pool, input, options, arrow::json::ParseOptions::Defaults()));
    auto table = take(parser->Read());
    auto output = take(arrow::io::BufferOutputStream::Create());
    auto properties = parquet::WriterProperties::Builder()
                          .compression(parquet::Compression::ZSTD)
                          ->compression_level(3)
                          ->disable_dictionary()
                          ->build();
    check(parquet::arrow::WriteTable(*table, pool, output, table->num_rows(), properties));
    auto encoded = take(output->Finish());
    auto stored = arrow::Buffer::FromString(costs.readback(path, encoded->ToString()));
    auto reader = take(parquet::arrow::OpenFile(std::make_shared<arrow::io::BufferReader>(stored), pool));
    auto decoded = take(reader->ReadTable());
    std::string recovered;
    recovered.reserve(source.size());
    for (int64_t row = 0; row < decoded->num_rows(); ++row) {
        auto record = Value::object();
        for (int col = 0; col < decoded->num_columns(); ++col)
            record.set(decoded->field(col)->name(), restore(*take(decoded->column(col)->GetScalar(row))));
        recovered += ghn::json::dump(record) + '\n';
    }
    if (recovered != source) throw std::runtime_error("Parquet changed the evidence");
}

void zstd_trial(const std::string& path, const std::string& source, Storage& costs) {
    std::string encoded(ZSTD_compressBound(source.size()), '\0');
    auto bytes = ZSTD_compress(encoded.data(), encoded.size(), source.data(), source.size(), 3);
    if (ZSTD_isError(bytes)) throw std::runtime_error(ZSTD_getErrorName(bytes));
    encoded.resize(bytes);
    auto stored = costs.readback(path, encoded);
    std::string back(source.size(), '\0');
    if (ZSTD_decompress(back.data(), back.size(), stored.data(), stored.size()) != source.size() || back != source)
        throw std::runtime_error("Zstandard changed the evidence");
}

void compare(const std::string& directory, const std::string& source, const std::vector<size_t>& offsets,
             size_t batch) {
    Storage gzip, zstd, parquet;
    const size_t rows = offsets.size() - 1;
    for (size_t start = 0; start < rows; start += batch) {
        auto end = offsets[std::min(start + batch, rows)];
        auto part = source.substr(offsets[start], end - offsets[start]);
        auto prefix = directory + "/" + std::to_string(batch) + "-" + std::to_string(start);
        auto compressed = gzip.readback(prefix + ".jsonl.gz", ghn::gzip_deterministic(part));
        if (ghn::gunzip(compressed) != part) throw std::runtime_error("gzip changed the evidence");
        zstd_trial(prefix + ".jsonl.zst", part, zstd);
        parquet_trial(prefix + ".parquet", part, parquet);
    }
    auto result = Value::object();
    result.set("arrow", ARROW_VERSION_STRING);
    result.set("verified_rows", static_cast<long long>(rows));
    result.set("max_rows_per_file", static_cast<long long>(batch));
    result.set("files", static_cast<long long>((rows + batch - 1) / batch));
    result.set("jsonl", static_cast<long long>(source.size()));
    result.set("jsonl_gzip6", gzip.report());
    result.set("jsonl_zstd3", zstd.report());
    result.set("parquet_zstd3", parquet.report());
    std::cout << ghn::json::dump(result) << '\n';
}
}  // namespace

int main(int argc, char** argv) try {
    if (argc != 2) throw std::runtime_error("supply a private scratch directory");
    constexpr size_t rows = 4000;
    std::string input;
    std::vector<size_t> offsets{0};
    char line[4097];
    while (std::cin.getline(line, sizeof(line))) {
        if (std::cin.eof() || std::cin.gcount() < 2 || offsets.size() > rows)
            throw std::runtime_error("invalid ports row or missing final newline");
        input.append(line, std::cin.gcount() - 1);
        input += '\n';
        offsets.push_back(input.size());
    }
    if (std::cin.bad() || !std::cin.eof() || offsets.size() != rows + 1)
        throw std::runtime_error("expected 4,000 ports rows");
    for (size_t batch : {64, 512, 1000, 2000, 4000})
        compare(argv[1], input, offsets, batch);
    return 0;
} catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
}
