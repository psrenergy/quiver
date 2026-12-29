#include "parquet_layout.h"

#include "binary_utils.h"

#include <arrow/array.h>
#include <arrow/buffer.h>
#include <arrow/builder.h>
#include <arrow/io/interfaces.h>
#include <arrow/util/compression.h>
#include <arrow/util/key_value_metadata.h>
#include <parquet/api/reader.h>
#include <parquet/api/writer.h>

#include <algorithm>
#include <bit>
#include <fstream>
#include <limits>
#include <memory>
#include <stdexcept>
#include <string_view>
#include <utility>

namespace quiver::parquet {

namespace {

namespace pq = ::parquet;  // Apache Arrow's parquet module; this namespace shadows its name

static_assert(std::endian::native == std::endian::little, "Parquet stores little-endian values");

const std::string METADATA_KEY = "quiver";
constexpr std::string_view CREATED_BY = "quiver ";  // then the version
constexpr int64_t TARGET_ROWS_PER_GROUP = int64_t{1} << 20;
// A dictionary is per column chunk, so with very many labels a group of few cells would be mostly label names.
// The floor yields once it would make a value page larger than 64 MiB: the writer holds a page in memory.
constexpr int64_t MIN_CELLS_PER_GROUP = 256;
constexpr int64_t MAX_ROWS_OF_MIN_GROUP = int64_t{1} << 23;
constexpr int64_t BATCH_ROWS = int64_t{1} << 16;
constexpr int64_t MAX_PAGE_BYTES = std::numeric_limits<int32_t>::max();  // a page size is an int32
// The header of the single data page of a value chunk is 19 to 31 bytes (it grows with the row count). Two
// pages would take at least 38.
constexpr int64_t MAX_PAGE_HEADER_BYTES = 32;
// Zstandard for the dimension and label columns. The label indices of a row group are one cycle, 0 to
// n_labels - 1, repeated once per cell, and a compressor only removes the repeats it can reach: Snappy and LZ4
// look back 64 KB, a cycle of 30,000 labels is 56 KB and one of 1,000,000 is 2.5 MB. The window is zstd's
// largest that every decoder accepts by default (2^27), and long-distance matching is what finds a repeat that
// far back at this level. The two ids are zstd's stable ZSTD_c_* values; Arrow does not install zstd.h.
constexpr int ZSTD_LEVEL = 3;
constexpr int ZSTD_WINDOW_LOG_ID = 101;  // ZSTD_c_windowLog
constexpr int ZSTD_WINDOW_LOG = 27;
constexpr int ZSTD_LONG_DISTANCE_MATCHING_ID = 160;  // ZSTD_c_enableLongDistanceMatching
// Bounds for decoding a footer nobody has checked yet (validated_footer). A full row group is at least
// TARGET_ROWS_PER_GROUP / 2 rows of 8 bytes, which bounds the row groups a file of a given size can hold.
constexpr int64_t MIN_FULL_GROUP_BYTES = TARGET_ROWS_PER_GROUP / 2 * 8;
// ponytail: the same limit covers the schema list (the root, the dimensions, label and value), so a file has
// at most 253 dimensions; write_skeleton refuses more. Raise both together if that ever matters.
constexpr int64_t MIN_FOOTER_LIST_SIZE = 256;
constexpr size_t MAX_DIMENSIONS = MIN_FOOTER_LIST_SIZE - 3;

// Arrow's file classes read a path as UTF-8 on Windows, where BinaryFile's own streams read it in the active
// code page. These two keep one reading of a path for the whole subsystem.
class Sink : public arrow::io::OutputStream {
public:
    explicit Sink(const std::string& path) : out_(path, std::ios::binary) {}

    bool good() const {
        return out_.good();
    }
    arrow::Status Write(const void* data, int64_t size) override {
        out_.write(static_cast<const char*>(data), size);
        position_ += size;
        return out_ ? arrow::Status::OK() : arrow::Status::IOError("write failed");
    }
    arrow::Status Close() override {
        out_.close();
        return out_ ? arrow::Status::OK() : arrow::Status::IOError("write failed");
    }
    arrow::Result<int64_t> Tell() const override {
        return position_;
    }
    bool closed() const override {
        return !out_.is_open();
    }

private:
    std::ofstream out_;
    int64_t position_ = 0;
};

class Source : public arrow::io::RandomAccessFile {
public:
    explicit Source(const std::string& path) : in_(path, std::ios::binary | std::ios::ate) {
        if (in_) {
            size_ = static_cast<int64_t>(in_.tellg());
        }
    }

    bool good() const {
        return in_.good();
    }
    int64_t size() const {
        return size_;
    }
    arrow::Result<int64_t> GetSize() override {
        return size_;
    }
    arrow::Status Seek(int64_t position) override {
        position_ = position;
        return arrow::Status::OK();
    }
    arrow::Result<int64_t> Tell() const override {
        return position_;
    }
    arrow::Result<int64_t> Read(int64_t size, void* out) override {
        size = std::clamp<int64_t>(size_ - position_, 0, size);
        in_.clear();
        in_.seekg(position_).read(static_cast<char*>(out), size);
        if (!in_) {
            return arrow::Status::IOError("read failed");
        }
        position_ += size;
        return size;
    }
    arrow::Result<std::shared_ptr<arrow::Buffer>> Read(int64_t size) override {
        size = std::clamp<int64_t>(size_ - position_, 0, size);  // never more than the file holds
        ARROW_ASSIGN_OR_RAISE(auto buffer, arrow::AllocateBuffer(size));
        ARROW_RETURN_NOT_OK(Read(size, buffer->mutable_data()));
        return std::shared_ptr<arrow::Buffer>(std::move(buffer));
    }
    arrow::Status Close() override {
        in_.close();
        return arrow::Status::OK();
    }
    bool closed() const override {
        return !in_.is_open();
    }

private:
    std::ifstream in_;
    int64_t size_ = 0;
    int64_t position_ = 0;
};

// Where the doubles of a value chunk of `rows` rows start: it is one uncompressed page, so they are its last
// rows * 8 bytes, after the page header.
int64_t payload_offset(const pq::ColumnChunkMetaData& value, int64_t rows) {
    return value.data_page_offset() + value.total_compressed_size() - rows * 8;
}

std::shared_ptr<pq::WriterProperties> writer_properties() {
    const std::string value(VALUE_COLUMN);
    const auto unlimited = std::numeric_limits<int64_t>::max();
    const auto zstd = std::make_shared<arrow::util::ZstdCodecOptions>();
    zstd->compression_level = ZSTD_LEVEL;
    zstd->compression_context_params = {{ZSTD_WINDOW_LOG_ID, ZSTD_WINDOW_LOG}, {ZSTD_LONG_DISTANCE_MATCHING_ID, 1}};
    pq::WriterProperties::Builder builder;
    builder.created_by(std::string(CREATED_BY) + QUIVER_VERSION)
        ->data_page_version(pq::ParquetDataPageVersion::V1)
        // One data page per column chunk, and a dictionary that never falls back to PLAIN
        ->data_pagesize(unlimited)
        ->max_rows_per_page(unlimited)
        ->dictionary_pagesize_limit(unlimited)
        ->write_batch_size(BATCH_ROWS)
        ->compression(pq::Compression::ZSTD)
        ->codec_options(zstd)
        ->disable_statistics(std::string(LABEL_COLUMN))
        // The value chunk is raw doubles that write() overwrites: nothing derived from them may be stored
        ->compression(value, pq::Compression::UNCOMPRESSED)
        ->codec_options(value, std::make_shared<arrow::util::CodecOptions>())  // Arrow refuses a level here
        ->disable_dictionary(value)
        ->disable_statistics(value)
        ->disable_page_checksum()
        ->disable_write_page_index()
        ->set_size_statistics_level(pq::SizeStatisticsLevel::None);
    return builder.build();
}

// Why a file is not a Quiver binary file. read_footer turns it into the Pattern 1 message.
struct NotQuiver {
    std::string reason;
};

Footer validated_footer(const std::string& path) {
    auto source = std::make_shared<Source>(path);
    if (!source->good()) {
        throw std::runtime_error("File not found: " + path);
    }
    // Arrow decodes the whole footer before any check below runs, and a list of minimal column chunks
    // decodes into about 230 times its size. No list of a Quiver footer is longer than its row groups, so
    // the limit follows the file size. A string is the metadata TOML, which holds every label: Arrow's
    // default of 100 MB would refuse a file write_skeleton made, and no string is longer than its file.
    constexpr int64_t max_limit = std::numeric_limits<int32_t>::max();
    pq::ReaderProperties properties;
    properties.set_thrift_string_size_limit(static_cast<int32_t>(std::min(source->size(), max_limit)));
    properties.set_thrift_container_size_limit(
        static_cast<int32_t>(std::clamp(source->size() / MIN_FULL_GROUP_BYTES + 2, MIN_FOOTER_LIST_SIZE, max_limit))
    );
    // Reads the footer only, and throws what the catch in read_footer maps
    const std::shared_ptr<pq::FileMetaData> file = pq::ParquetFileReader::Open(source, properties)->metadata();
    // Arrow checks the magic that ends the file, not the one that starts it
    char magic[4] = {};
    if (!source->ReadAt(0, sizeof(magic), magic).ok() || std::string_view(magic, sizeof(magic)) != "PAR1") {
        throw NotQuiver{"it does not start with the Parquet magic 'PAR1'"};
    }

    const auto& key_values = file->key_value_metadata();
    if (!key_values || !key_values->Contains(METADATA_KEY)) {
        throw NotQuiver{"its footer has no '" + METADATA_KEY + "' key"};
    }

    Footer footer;
    try {
        footer.metadata = BinaryMetadata::from_toml_content(key_values->Get(METADATA_KEY).ValueOrDie());
    } catch (const std::exception& e) {
        throw NotQuiver{"its '" + METADATA_KEY + "' metadata is invalid: " + e.what()};
    }
    const auto& dimensions = footer.metadata.dimensions;
    const auto n_labels = static_cast<int64_t>(footer.metadata.labels.size());

    // The schema: a flat list of the dimensions, the label and the value
    const pq::SchemaDescriptor& schema = *file->schema();
    const int n_columns = static_cast<int>(dimensions.size()) + 2;
    bool columns_match = schema.num_columns() == n_columns && schema.group_node()->field_count() == n_columns &&
                         schema.Column(n_columns - 2)->name() == LABEL_COLUMN &&
                         schema.Column(n_columns - 1)->name() == VALUE_COLUMN;
    for (int i = 0; columns_match && i < n_columns - 2; ++i) {
        columns_match = schema.Column(i)->name() == dimensions[i].name;
    }
    if (!columns_match) {
        throw NotQuiver{"its columns are not the dimensions followed by 'label' and 'value'"};
    }
    const pq::ColumnDescriptor& value_column = *schema.Column(n_columns - 1);
    if (value_column.physical_type() != pq::Type::DOUBLE || value_column.max_definition_level() != 0 ||
        value_column.max_repetition_level() != 0) {
        throw NotQuiver{"its 'value' column is not a required DOUBLE"};
    }

    // The grid: whole records, in row groups of one size except the last
    int64_t expected_rows = n_labels;
    for (const auto& dimension : dimensions) {
        expected_rows *= dimension.size;
    }
    if (file->num_rows() != expected_rows) {
        throw NotQuiver{
            "it holds " + std::to_string(file->num_rows()) + " rows, its metadata describes " +
            std::to_string(expected_rows)
        };
    }
    const int64_t footer_start =
        source->size() - 8 - file->size();  // the footer, its length and the magic end the file
    int64_t rows_in_groups = 0;
    int64_t full_rows = 0;
    for (int g = 0; g < file->num_row_groups(); ++g) {
        const auto group = file->RowGroup(g);
        const int64_t rows = group->num_rows();
        const std::string where = "row group " + std::to_string(g + 1);
        const bool last = g + 1 == file->num_row_groups();
        if (g == 0) {
            full_rows = rows;
        }
        if (rows <= 0 || rows > MAX_PAGE_BYTES / 8 || rows % n_labels != 0 ||
            (last ? rows > full_rows : rows != full_rows)) {
            throw NotQuiver{where + " does not hold the uniform number of whole records"};
        }
        if (group->num_columns() != n_columns) {
            throw NotQuiver{where + " does not hold one chunk per column"};
        }

        // The value chunk: one page of raw doubles that a write can overwrite without falsifying anything
        const auto value = group->ColumnChunk(n_columns - 1);
        const auto& encodings = value->encodings();
        const bool plain = std::all_of(encodings.begin(), encodings.end(), [](pq::Encoding::type encoding) {
            return encoding == pq::Encoding::PLAIN || encoding == pq::Encoding::RLE;  // RLE: the (absent) levels
        });
        if (value->compression() != pq::Compression::UNCOMPRESSED || !plain || value->has_dictionary_page()) {
            throw NotQuiver{"the value chunk of " + where + " is not PLAIN and uncompressed"};
        }
        if (const auto statistics = value->encoded_statistics();
            statistics && (statistics->has_min || statistics->has_max)) {
            throw NotQuiver{"the value chunk of " + where + " carries min/max statistics"};
        }
        const int64_t header_size = value->total_compressed_size() - rows * 8;
        if (value->num_values() != rows || header_size <= 0 || header_size > MAX_PAGE_HEADER_BYTES) {
            throw NotQuiver{"the value chunk of " + where + " is not a single data page"};
        }
        if (value->data_page_offset() < 4 ||
            value->data_page_offset() > footer_start - value->total_compressed_size()) {
            throw NotQuiver{"the value chunk of " + where + " lies outside the file"};
        }
        // Nothing reads the page header, so a wrong offset would only show as wrong values. The chunks of
        // a row group are written back to back, which pins the value chunk to the end of the label chunk.
        const auto label = group->ColumnChunk(n_columns - 2);
        const int64_t label_start =
            label->has_dictionary_page() ? label->dictionary_page_offset() : label->data_page_offset();
        if (value->data_page_offset() != label_start + label->total_compressed_size()) {
            throw NotQuiver{"the value chunk of " + where + " does not start where its label chunk ends"};
        }
        footer.layout.payload_offsets.push_back(payload_offset(*value, rows));
        rows_in_groups += rows;
    }
    if (rows_in_groups != file->num_rows()) {
        throw NotQuiver{"its row groups do not add up to its row count"};
    }
    // Last, so that a file another tool re-saved is refused for what is wrong with its layout
    if (!file->created_by().starts_with(CREATED_BY)) {
        throw NotQuiver{"it was written by '" + file->created_by() + "', not by Quiver"};
    }
    footer.layout.cells_per_group = full_rows / n_labels;
    return footer;
}

}  // namespace

Layout write_skeleton(const std::string& file_path, const BinaryMetadata& metadata) {
    const std::string toml = metadata.to_toml();  // validates, before the file is created
    const auto& dimensions = metadata.dimensions;
    const auto n_labels = static_cast<int64_t>(metadata.labels.size());
    int64_t cells = 1;
    for (const auto& dimension : dimensions) {
        cells *= dimension.size;
    }

    if (dimensions.size() > MAX_DIMENSIONS) {
        throw std::runtime_error(
            "Cannot open_file: " + std::to_string(dimensions.size()) + " dimensions exceed the " +
            std::to_string(MAX_DIMENSIONS) + " a binary file can have"
        );
    }

    Layout layout;
    const int64_t min_cells = std::clamp<int64_t>(MAX_ROWS_OF_MIN_GROUP / n_labels, 1, MIN_CELLS_PER_GROUP);
    layout.cells_per_group = std::min(cells, std::max(min_cells, TARGET_ROWS_PER_GROUP / n_labels));
    if (layout.cells_per_group * n_labels * 8 > MAX_PAGE_BYTES) {
        throw std::runtime_error(
            "Cannot open_file: a row group of " + std::to_string(layout.cells_per_group) + " cells with " +
            std::to_string(n_labels) + " labels would reach the 2 GiB limit of a Parquet page"
        );
    }

    const std::string path = file_path + std::string(PARQUET_EXTENSION);
    const std::string failure = "Failed to open_file: cannot write '" + path + "'";
    auto sink = std::make_shared<Sink>(path);
    if (!sink->good()) {
        throw std::runtime_error(failure);
    }

    try {
        using pq::Repetition;
        pq::schema::NodeVector columns;
        for (const auto& dimension : dimensions) {
            columns.push_back(pq::schema::PrimitiveNode::Make(dimension.name, Repetition::REQUIRED, pq::Type::INT32));
        }
        columns.push_back(
            pq::schema::PrimitiveNode::Make(
                std::string(LABEL_COLUMN),
                Repetition::REQUIRED,
                pq::LogicalType::String(),
                pq::Type::BYTE_ARRAY
            )
        );
        columns.push_back(
            pq::schema::PrimitiveNode::Make(std::string(VALUE_COLUMN), Repetition::REQUIRED, pq::Type::DOUBLE)
        );
        auto writer = pq::ParquetFileWriter::Open(
            sink,
            std::static_pointer_cast<pq::schema::GroupNode>(
                pq::schema::GroupNode::Make("schema", Repetition::REQUIRED, columns)
            ),
            writer_properties(),
            arrow::key_value_metadata({METADATA_KEY}, {toml})
        );

        // One batch of each column type, refilled as the rows go out: no column is ever whole in memory.
        // The label batch is whole records, as dictionary indices: handing Arrow the dictionary and the indices
        // spares it hashing every label of every row.
        std::vector<int32_t> coordinates(BATCH_ROWS);
        const std::vector<double> nulls(BATCH_ROWS, std::numeric_limits<double>::quiet_NaN());
        const int64_t label_batch_rows = (BATCH_ROWS + n_labels - 1) / n_labels * n_labels;
        arrow::StringBuilder names;
        arrow::Int32Builder cycle;
        PARQUET_THROW_NOT_OK(names.AppendValues(metadata.labels));
        PARQUET_THROW_NOT_OK(cycle.Reserve(label_batch_rows));
        for (int64_t row = 0; row < label_batch_rows; ++row) {
            cycle.UnsafeAppend(static_cast<int32_t>(row % n_labels));
        }
        PARQUET_ASSIGN_OR_THROW(const auto dictionary, names.Finish());
        PARQUET_ASSIGN_OR_THROW(const auto indices, cycle.Finish());
        const arrow::DictionaryArray labels(arrow::dictionary(arrow::int32(), arrow::utf8()), indices, dictionary);
        pq::ArrowWriteContext context(arrow::default_memory_pool(), pq::default_arrow_writer_properties().get());

        auto write = [](pq::ColumnWriter* column, int64_t rows, int64_t batch_rows, auto&& write_batch) {
            for (int64_t row = 0; row < rows; row += batch_rows) {
                write_batch(column, row, std::min(batch_rows, rows - row));
            }
        };

        for (int64_t first_cell = 0; first_cell < cells; first_cell += layout.cells_per_group) {
            const int64_t rows = std::min(layout.cells_per_group, cells - first_cell) * n_labels;
            pq::RowGroupWriter* group = writer->AppendRowGroup();

            int64_t run = cells * n_labels;  // rows between two changes of the dimension's value
            for (const auto& dimension : dimensions) {
                run /= dimension.size;
                write(group->NextColumn(), rows, BATCH_ROWS, [&](pq::ColumnWriter* column, int64_t row, int64_t count) {
                    for (int64_t i = 0; i < count;) {
                        const int64_t file_row = first_cell * n_labels + row + i;
                        const int64_t same = std::min(count - i, run - file_row % run);
                        const auto coordinate = static_cast<int32_t>(file_row / run % dimension.size + 1);
                        std::fill_n(coordinates.begin() + i, same, coordinate);
                        i += same;
                    }
                    static_cast<pq::Int32Writer*>(column)->WriteBatch(count, nullptr, nullptr, coordinates.data());
                });
            }
            write(group->NextColumn(), rows, label_batch_rows, [&](pq::ColumnWriter* column, int64_t, int64_t count) {
                PARQUET_THROW_NOT_OK(
                    column->WriteArrow(nullptr, nullptr, count, *labels.Slice(0, count), &context, false)
                );
            });
            write(group->NextColumn(), rows, BATCH_ROWS, [&](pq::ColumnWriter* column, int64_t, int64_t count) {
                static_cast<pq::DoubleWriter*>(column)->WriteBatch(count, nullptr, nullptr, nulls.data());
            });
        }
        writer->Close();
        PARQUET_THROW_NOT_OK(sink->Close());

        const auto file = writer->metadata();
        for (int g = 0; g < file->num_row_groups(); ++g) {
            const auto group = file->RowGroup(g);
            layout.payload_offsets.push_back(
                payload_offset(*group->ColumnChunk(group->num_columns() - 1), group->num_rows())
            );
        }
    } catch (const std::exception& e) {
        throw std::runtime_error(failure + ": " + e.what());
    }
    return layout;
}

Footer read_footer(const std::string& file_path) {
    const std::string path = file_path + std::string(PARQUET_EXTENSION);
    const std::string not_quiver = "Cannot open_file: '" + path + "' is not a Quiver binary file: ";
    try {
        return validated_footer(path);
    } catch (const NotQuiver& rejection) {
        throw std::runtime_error(not_quiver + rejection.reason);
    } catch (const pq::ParquetException& e) {  // no Parquet envelope, or a footer that does not decode
        std::string_view detail = e.what();
        detail = detail.substr(0, detail.find_last_not_of(" \n") + 1);
        throw std::runtime_error(not_quiver + "it is not a valid Parquet file: " + std::string(detail));
    }
}

}  // namespace quiver::parquet
