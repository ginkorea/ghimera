#include "publication_codec.hpp"

#include "util.hpp"

#ifdef GHN_ZSTD
#include <zstd.h>
#endif
#ifdef GHN_PARQUET
#include <arrow/api.h>
#include <arrow/util/compression.h>
#include <arrow/io/memory.h>
#include <parquet/arrow/reader.h>
#include <parquet/arrow/writer.h>
#endif

namespace ghn::publication {
namespace {
long long validate(const std::vector<RowGroup>& groups) {
    require(!groups.empty() && groups.size() <= archive_max_entries, "archive_group_limit");
    long long count = 0;
    for (const auto& g : groups) {
        require(g.sequence > 0 && digest(g.delivery) && g.rows > 0 && g.rows <= archive_max_rows - count,
                "archive_row_limit");
        count += g.rows;
    }
    return count;
}

#ifdef GHN_ZSTD
constexpr auto json_lines = "jsonl-zstd";

std::string_view line(std::string_view& text) {
    const auto end = text.find('\n');
    require(end && end != text.npos && text[end - 1] != '\r', "archive_line_mismatch");
    const auto row = text.substr(0, end);
    text.remove_prefix(end + 1);
    return row;
}

json::Value fields(std::string_view wire) {
    const std::string row(wire);
    require(utf8_sanitize(row) == row, "archive_encoding_error");
    auto value = json::parse(row);
    require(value.is_object(), "invalid_archive_record");
    unique_fields(value);
    return value;
}

std::string compress(const std::string& data) {
    std::string output(ZSTD_compressBound(data.size()), '\0');
    auto length = ZSTD_compress(output.data(), output.size(), data.data(), data.size(), 3);
    require(!ZSTD_isError(length), "archive_compression_error");
    output.resize(length);
    return output;
}

void expand(const std::string& data, size_t length, std::vector<RowGroup>& groups) {
    require(ZSTD_findFrameCompressedSize(data.data(), data.size()) == data.size() &&
                ZSTD_getFrameContentSize(data.data(), data.size()) == length,
            "archive_frame_mismatch");
    std::string bytes(length, '\0');
    require(ZSTD_decompress(bytes.data(), length, data.data(), data.size()) == length, "archive_decompression_error");
    std::string_view input(bytes);
    for (auto& g : groups) {
        auto start = input;
        for (long long i = 0; i < g.rows; ++i)
            fields(line(input));
        g.jsonl = start.substr(0, start.size() - input.size());
    }
    require(input.empty(), "archive_row_mismatch");
}
#endif

#ifdef GHN_PARQUET
constexpr auto parquet_rows = "parquet-zstd";

void check(const arrow::Status& status) {
    require(status.ok(), "parquet_codec_error");
}

template <class T> T take(arrow::Result<T> result) {
    check(result.status());
    return *std::move(result);
}

auto schema() {
    using arrow::field;
    return arrow::schema({field("delivery_id", arrow::utf8(), false), field("sequence", arrow::int64(), false),
                          field("ordinal", arrow::int64(), false), field("item_id", arrow::utf8()),
                          field("version", arrow::int64()), field("record_json", arrow::utf8(), false)});
}

std::string pack(const std::vector<RowGroup>& groups) {
    arrow::StringBuilder deliveries, items, records;
    arrow::Int64Builder sequences, positions, versions;
    for (const auto& g : groups) {
        std::string_view input(g.jsonl);
        for (long long i = 0; i < g.rows; ++i) {
            auto row = line(input);
            const auto record = fields(row);
            const auto* item = record.find("item_id");
            const auto* version = record.find("version");
            check(deliveries.Append(g.delivery));
            check(sequences.Append(g.sequence));
            check(positions.Append(i));
            check(item && item->is_string() ? items.Append(item->as_string()) : items.AppendNull());
            check(version && version->is_int() ? versions.Append(record.integer("version")) : versions.AppendNull());
            check(records.Append(row));
        }
        require(input.empty(), "archive_row_mismatch");
    }
    auto table =
        arrow::Table::Make(schema(), {take(deliveries.Finish()), take(sequences.Finish()), take(positions.Finish()),
                                      take(items.Finish()), take(versions.Finish()), take(records.Finish())});
    auto out = take(arrow::io::BufferOutputStream::Create());
    auto options = parquet::WriterProperties::Builder()
                       .compression(parquet::Compression::ZSTD)
                       ->compression_level(3)
                       ->created_by("ghimera.archive-rows/1")
                       ->disable_statistics()
                       ->disable_dictionary()
                       ->build();
    check(parquet::arrow::WriteTable(*table, arrow::default_memory_pool(), out, table->num_rows(), options));
    return take(out->Finish())->ToString();
}

void unpack(const std::string& data, long long expanded, long long count, std::vector<RowGroup>& groups) {
    auto file = std::make_shared<arrow::io::BufferReader>(arrow::Buffer::Wrap(data.data(), data.size()));
    parquet::ReaderProperties options;
    options.set_thrift_string_size_limit(1 << 16);
    options.set_thrift_container_size_limit(1024);
    parquet::arrow::FileReaderBuilder builder;
    check(builder.Open(file, options));
    auto reader = take(builder.Build());
    reader->set_use_threads(false);
    const auto meta = reader->parquet_reader()->metadata();
    require(meta->num_rows() == count && meta->num_row_groups() == 1 && meta->num_columns() == 6 &&
                meta->created_by() == "ghimera.archive-rows/1",
            "archive_schema_mismatch");
    const auto group = meta->RowGroup(0);
    long long remaining = 2 * expanded + 128 * count + 65536;
    for (int i = 0; i < group->num_columns(); ++i) {
        const auto column = group->ColumnChunk(i);
        const auto size = column->total_uncompressed_size();
        require(column->file_path().empty() && column->compression() == parquet::Compression::ZSTD && size >= 0 &&
                    size <= remaining && column->num_values() == count,
                "archive_column_mismatch");
        remaining -= size;
    }
    std::shared_ptr<arrow::Schema> layout;
    check(reader->GetSchema(&layout));
    require(layout->Equals(*schema()), "archive_schema_mismatch");
    const auto table = take(reader->ReadTable());
    check(table->ValidateFull());
    auto rows = take(table->CombineChunksToBatch());
    require(rows->num_rows() == count, "archive_row_mismatch");
    const auto& deliveries = static_cast<const arrow::StringArray&>(*rows->column(0));
    const auto& sequences = static_cast<const arrow::Int64Array&>(*rows->column(1));
    const auto& positions = static_cast<const arrow::Int64Array&>(*rows->column(2));
    const auto& items = static_cast<const arrow::StringArray&>(*rows->column(3));
    const auto& versions = static_cast<const arrow::Int64Array&>(*rows->column(4));
    const auto& records = static_cast<const arrow::StringArray&>(*rows->column(5));
    long long n = 0;
    for (auto& g : groups) {
        for (long long i = 0; i < g.rows; ++i, ++n) {
            require(deliveries.IsValid(n) && deliveries.GetView(n) == g.delivery && sequences.IsValid(n) &&
                        sequences.Value(n) == g.sequence && positions.IsValid(n) && positions.Value(n) == i &&
                        records.IsValid(n),
                    "archive_index_mismatch");
            const auto wire = records.GetView(n);
            require(wire.size() < static_cast<size_t>(expanded) && wire.find('\n') == wire.npos &&
                        !wire.ends_with('\r'),
                    "archive_line_mismatch");
            const auto record = fields(wire);
            const auto* item = record.find("item_id");
            const auto* version = record.find("version");
            require((item && item->is_string()) == items.IsValid(n) &&
                        (!items.IsValid(n) || item->as_string() == items.GetView(n)) &&
                        (version && version->is_int()) == versions.IsValid(n) &&
                        (!versions.IsValid(n) || record.integer("version") == versions.Value(n)),
                    "archive_index_mismatch");
            g.jsonl.append(wire).push_back('\n');
            expanded -= wire.size() + 1;
        }
    }
    require(!expanded, "archive_length_mismatch");
}
#endif
}  // namespace

bool archive_supported(const std::string& encoding) {
#ifdef GHN_ZSTD
    if (encoding == json_lines) return true;
#endif
#ifdef GHN_PARQUET
    if (encoding == parquet_rows) return arrow::util::Codec::IsAvailable(arrow::Compression::ZSTD);
#endif
    return false;
}

std::string encode_rows(const std::string& encoding, const std::vector<RowGroup>& groups) {
    require(archive_supported(encoding), "archive_codec_unavailable");
    validate(groups);
    size_t total = 0;
    for (const auto& g : groups) {
        require(g.jsonl.size() <= archive_max_bytes - total, "archive_expansion_limit");
        total += g.jsonl.size();
    }
    std::string result;
#ifdef GHN_PARQUET
    if (encoding == parquet_rows) result = pack(groups);
#endif
#ifdef GHN_ZSTD
    if (encoding == json_lines) {
        std::string body;
        body.reserve(total);
        for (const auto& g : groups) {
            std::string_view input(g.jsonl);
            for (long long i = 0; i < g.rows; ++i)
                fields(line(input));
            require(input.empty(), "archive_row_mismatch");
            body += g.jsonl;
        }
        result = compress(body);
    }
#endif
    require(!result.empty() && result.size() <= archive_max_bytes, "archive_file_limit");
    return result;
}

void decode_rows(const std::string& encoding, const std::string& data, long long expanded,
                 std::vector<RowGroup>& groups) {
    require(archive_supported(encoding), "archive_codec_unavailable");
    require(!data.empty() && data.size() <= archive_max_bytes && expanded > 0 && expanded <= archive_max_bytes,
            "archive_expansion_limit");
    [[maybe_unused]] const auto count = validate(groups);
    for (auto& g : groups)
        g.jsonl.clear();
#ifdef GHN_ZSTD
    if (encoding == json_lines) expand(data, expanded, groups);
#endif
#ifdef GHN_PARQUET
    if (encoding == parquet_rows) {
        try {
            unpack(data, expanded, count, groups);
        } catch (const Refusal&) {
            throw;
        } catch (const std::exception&) {
            throw Refusal("parquet_codec_error");
        }
    }
#endif
}
}  // namespace ghn::publication
