#include "quiver/parquet/parquet_file.h"

#include "binary/binary_utils.h"
#include "utils/datetime.h"

#include <arrow/api.h>
#include <arrow/io/file.h>
#include <arrow/util/key_value_metadata.h>
#include <nlohmann/json.hpp>
#include <parquet/api/reader.h>
#include <parquet/arrow/writer.h>
#include <parquet/properties.h>

#include <algorithm>
#include <cmath>
#include <limits>
#include <stdexcept>
#include <unordered_set>

namespace quiver {

namespace {

namespace pq = ::parquet;
using Json = nlohmann::ordered_json;

constexpr std::string_view PARQUET_EXTENSION = ".parquet";
constexpr std::string_view CREATED_BY = "quiver ";  // then the version
// The footer keys. METADATA_KEY is what open_file reads back; the other two are for a reader with no Quiver code.
const std::string METADATA_KEY = "quiver";
const std::string DESCRIPTION_KEY = "description";
const std::string LAYOUT_KEY = "layout";
const std::string FORMAT_NAME = "quiver parquet file";
constexpr int FORMAT_VERSION = 1;
const std::string LAYOUT_TEXT =
    "One row per cell (a cell is one combination of the dimension values), and every cell is a row, so the row "
    "count is the product of the dimension sizes. The columns are the dimensions, in order, then one DOUBLE "
    "column per label (a label is a value column: one series). Column names are the names as given and may need "
    "quoting in SQL. Rows are sorted by the dimension columns, the first one outermost. A dimension column holds "
    "a 1-based index. A time dimension column holds instead a timestamp without time zone (wall-clock time as the "
    "author meant it): the start of the period the row is in, which lasts one unit of the column's frequency. The "
    "innermost time column is therefore the row's own time, and the outer ones are the periods around it, for "
    "grouping and filtering. Years and months are calendar periods; a week is seven days counted from the day of "
    "initial_datetime. initial_datetime (in the 'quiver' key) only anchors the calendar: the first period of the "
    "outermost time dimension is the one that contains it, and rows of that period before it are ordinary rows. "
    "The size of a time dimension nested in another is the most its parent's period can hold (31 days or 744 "
    "hours in a month), so a shorter period is padded: on a row whose calendar position does not exist (such as "
    "day 31 of a 30-day month) that time column and the ones nested in it are null, and so is every label. WHERE "
    "<innermost time column> IS NOT NULL drops those rows. A null in a label column is a missing value (never "
    "written); NaN is never written. Each column's unit and description are in its field metadata (Arrow schema) "
    "and, with the dimension sizes, in the 'quiver' key, a JSON document. In DuckDB: SELECT decode(value) FROM "
    "parquet_kv_metadata('<file>') WHERE decode(key) = 'quiver'.";

// A writer holds one row group in memory, and a reader decodes one: 64 MiB of values, at most 2^20 rows.
constexpr int64_t MAX_GROUP_VALUES = int64_t{1} << 23;
constexpr int64_t MAX_GROUP_ROWS = int64_t{1} << 20;
constexpr int64_t MAX_BATCH_VALUES = int64_t{1} << 18;
constexpr int64_t MAX_BATCH_ROWS = int64_t{1} << 13;

const double NaN = std::numeric_limits<double>::quiet_NaN();

int64_t max_group_rows(size_t n_labels) {
    return std::clamp<int64_t>(MAX_GROUP_VALUES / static_cast<int64_t>(n_labels), 1, MAX_GROUP_ROWS);
}

[[noreturn]] void cannot(const std::string& operation, const std::string& reason) {
    throw std::runtime_error("Cannot " + operation + ": " + reason);
}

void check(const arrow::Status& status, const std::string& operation, const std::string& path) {
    if (!status.ok()) {
        throw std::runtime_error("Failed to " + operation + ": '" + path + "': " + status.ToString());
    }
}

template <typename T>
T value_of(arrow::Result<T> result, const std::string& operation, const std::string& path) {
    check(result.status(), operation, path);
    return std::move(result).ValueUnsafe();
}

// The dimensions as the binary subsystem describes them, so its calendar rules (BinaryMetadata's time
// validation, TimeProperties::add_offset_from_int, position_in_parent) apply unchanged. A time dimension's
// parent is the time dimension before it.
BinaryMetadata calendar_of(const ParquetMetadata& metadata) {
    BinaryMetadata calendar;
    int64_t parent = -1;
    for (size_t i = 0; i < metadata.dimensions.size(); ++i) {
        const auto& dimension = metadata.dimensions[i];
        Dimension entry{dimension.name, dimension.size, std::nullopt};
        if (dimension.frequency) {
            entry.time = TimeProperties{*dimension.frequency, 0, parent};
            parent = static_cast<int64_t>(i);
        }
        calendar.dimensions.push_back(std::move(entry));
    }
    calendar.initial_datetime = metadata.initial_datetime.value_or(std::chrono::system_clock::time_point{});
    return calendar;
}

void validate(const ParquetMetadata& metadata) {
    const std::string operation = "open_file";
    // Dimensions and labels are the file's column names, and DuckDB matches column names ignoring case
    std::unordered_set<std::string> names;
    const auto add_name = [&](const std::string& name, const std::string& kind) {
        if (name.empty()) {
            cannot(operation, "a " + kind + " has an empty name");
        }
        std::string lower = name;
        std::transform(lower.begin(), lower.end(), lower.begin(), [](char c) {
            return c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c;
        });
        if (!names.insert(std::move(lower)).second) {
            cannot(
                operation,
                "the name '" + name +
                    "' is used more than once; dimension and label names are column names and must be unique "
                    "ignoring ASCII case"
            );
        }
    };

    bool has_time = false;
    int64_t cells = 1;
    for (const auto& dimension : metadata.dimensions) {
        add_name(dimension.name, "dimension");
        if (dimension.size < 1 || dimension.size > std::numeric_limits<int32_t>::max()) {
            cannot(
                operation,
                "dimension '" + dimension.name + "' has size " + std::to_string(dimension.size) +
                    "; a size must be between 1 and 2147483647"
            );
        }
        if (cells > std::numeric_limits<int64_t>::max() / dimension.size) {
            cannot(operation, "the dimensions hold more cells than a file can have");
        }
        cells *= dimension.size;
        has_time = has_time || dimension.frequency.has_value();
    }
    if (metadata.labels.empty()) {
        cannot(operation, "at least one label is required");
    }
    for (const auto& label : metadata.labels) {
        add_name(label.name, "label");
    }
    if (has_time && !metadata.initial_datetime) {
        cannot(operation, "initial_datetime is required when a dimension has a frequency");
    }
    // It is stored as ISO text, so what cannot be written that way would not be the same after a reopen
    std::tm tm{};
    if (metadata.initial_datetime && (!datetime::parse_iso8601(datetime::format_utc(*metadata.initial_datetime), tm) ||
                                      datetime::tm_to_time_point(tm) != *metadata.initial_datetime)) {
        cannot(operation, "initial_datetime must be a whole second in the years 0001 to 9999");
    }
    try {
        calendar_of(metadata).validate_time_dimension_metadata();
    } catch (const std::exception& e) {
        cannot(operation, std::string("invalid time dimensions: ") + e.what());
    }
}

void set_if_present(Json& json, const std::string& key, const std::string& value) {
    if (!value.empty()) {
        json[key] = value;
    }
}

std::string to_json(const ParquetMetadata& metadata) {
    Json json;
    json["format"] = FORMAT_NAME;
    json["version"] = FORMAT_VERSION;
    set_if_present(json, "description", metadata.description);
    if (metadata.initial_datetime) {
        json["initial_datetime"] = datetime::format_utc(*metadata.initial_datetime);
    }
    json["dimensions"] = Json::array();
    for (const auto& dimension : metadata.dimensions) {
        Json entry;
        entry["name"] = dimension.name;
        entry["size"] = dimension.size;
        if (dimension.frequency) {
            entry["frequency"] = frequency_to_string(*dimension.frequency);
        }
        set_if_present(entry, "description", dimension.description);
        json["dimensions"].push_back(std::move(entry));
    }
    json["labels"] = Json::array();
    for (const auto& label : metadata.labels) {
        Json entry;
        entry["name"] = label.name;
        set_if_present(entry, "unit", label.unit);
        set_if_present(entry, "description", label.description);
        json["labels"].push_back(std::move(entry));
    }
    return json.dump(2);
}

// Throws (nlohmann's or std's exceptions) on anything to_json would not have written
ParquetMetadata from_json(const std::string& content) {
    const Json json = Json::parse(content);
    if (json.at("format") != FORMAT_NAME || json.at("version") != FORMAT_VERSION) {
        throw std::runtime_error("unsupported format or version");
    }
    ParquetMetadata metadata;
    metadata.description = json.value("description", "");
    if (json.contains("initial_datetime")) {
        std::tm tm{};
        if (!datetime::parse_iso8601(json.at("initial_datetime").get<std::string>(), tm)) {
            throw std::runtime_error("invalid initial_datetime");
        }
        metadata.initial_datetime = datetime::tm_to_time_point(tm);
    }
    for (const auto& entry : json.at("dimensions")) {
        if (!entry.at("size").is_number_integer()) {
            throw std::runtime_error("a dimension size is not an integer");
        }
        ParquetDimension dimension{entry.at("name"), entry.at("size"), entry.value("description", ""), std::nullopt};
        if (entry.contains("frequency")) {
            dimension.frequency = frequency_from_string(entry.at("frequency"));
        }
        metadata.dimensions.push_back(std::move(dimension));
    }
    for (const auto& entry : json.at("labels")) {
        metadata.labels.push_back({entry.at("name"), entry.value("unit", ""), entry.value("description", "")});
    }
    return metadata;
}

std::shared_ptr<arrow::Field> with_metadata(
    std::shared_ptr<arrow::Field> field,
    std::vector<std::pair<std::string, std::string>> entries
) {
    auto key_values = std::make_shared<arrow::KeyValueMetadata>();
    for (auto& [key, value] : entries) {
        if (!value.empty()) {
            key_values->Append(key, value);
        }
    }
    return field->WithMetadata(std::move(key_values));
}

// What a generic reader sees: the column names and types, and every description and unit as field metadata
std::shared_ptr<arrow::Schema> arrow_schema(const ParquetMetadata& metadata) {
    arrow::FieldVector fields;
    bool outermost_time = true;
    for (const auto& dimension : metadata.dimensions) {
        std::shared_ptr<arrow::Field> field;
        std::string frequency;
        if (dimension.frequency) {
            // Only an inner time dimension has calendar cells that do not exist, which are nulls
            field = arrow::field(dimension.name, arrow::timestamp(arrow::TimeUnit::MICRO), !outermost_time);
            frequency = frequency_to_string(*dimension.frequency);
            outermost_time = false;
        } else {
            field = arrow::field(dimension.name, arrow::int32(), false);
        }
        fields.push_back(with_metadata(
            std::move(field),
            {{"role", "dimension"}, {"frequency", frequency}, {"description", dimension.description}}
        ));
    }
    for (const auto& label : metadata.labels) {
        fields.push_back(with_metadata(
            arrow::field(label.name, arrow::float64(), true),
            {{"role", "value"}, {"unit", label.unit}, {"description", label.description}}
        ));
    }

    auto key_values = std::make_shared<arrow::KeyValueMetadata>();
    if (!metadata.description.empty()) {
        key_values->Append(DESCRIPTION_KEY, metadata.description);
    }
    key_values->Append(LAYOUT_KEY, LAYOUT_TEXT);
    key_values->Append(METADATA_KEY, to_json(metadata));
    return arrow::schema(std::move(fields), std::move(key_values));
}

// Encodings as measured (docs/parquet_files.md): the sorted dimension columns are near-constant deltas, and
// PLAIN + Zstandard is the one choice for doubles that is never far from the best. BYTE_STREAM_SPLIT wins 4% to
// 13% on full-precision values and loses 26% to 72% on values that repeat; a dictionary is the reverse.
std::shared_ptr<pq::WriterProperties> writer_properties(const ParquetMetadata& metadata) {
    pq::WriterProperties::Builder builder;
    builder.created_by(std::string(CREATED_BY) + QUIVER_VERSION)
        ->version(pq::ParquetVersion::PARQUET_2_6)
        ->data_page_version(pq::ParquetDataPageVersion::V2)
        ->compression(pq::Compression::ZSTD)
        ->disable_dictionary()
        ->encoding(pq::Encoding::PLAIN)
        ->enable_statistics()
        ->enable_write_page_index()
        ->enable_page_checksum()
        ->max_row_group_length(max_group_rows(metadata.labels.size()));
    std::vector<pq::SortingColumn> sorting;
    for (size_t i = 0; i < metadata.dimensions.size(); ++i) {
        builder.encoding(metadata.dimensions[i].name, pq::Encoding::DELTA_BINARY_PACKED);
        sorting.push_back({static_cast<int32_t>(i), false, false});
    }
    builder.set_sorting_columns(std::move(sorting));
    return builder.build();
}

}  // namespace

struct ParquetFile::Impl {
    std::string file_path;  // as the caller gave it
    std::string path;       // with the extension
    char mode;
    ParquetMetadata metadata;
    BinaryMetadata calendar;
    int64_t cells = 1;
    bool open = true;

    // Mode 'w'
    std::shared_ptr<arrow::Schema> schema;
    std::shared_ptr<arrow::io::FileOutputStream> sink;
    std::unique_ptr<pq::arrow::FileWriter> writer;
    std::vector<std::unique_ptr<arrow::ArrayBuilder>> builders;  // one per column, holding the rows not yet written
    int64_t batch_rows = 0;
    int64_t next_cell = 0;

    // Mode 'r'
    std::unique_ptr<pq::ParquetFileReader> reader;
    std::vector<int64_t> group_ends;  // per row group, the row after its last
    int cached_group = -1;
    std::vector<double> cache;  // the label columns of cached_group, one after the other

    void set_metadata(ParquetMetadata value) {
        validate(value);
        metadata = std::move(value);
        calendar = calendar_of(metadata);
        for (const auto& dimension : metadata.dimensions) {
            cells *= dimension.size;
        }
    }

    // What the dimension columns hold on the row of `cell`: the 1-based index, or for a time dimension the
    // start of its period in microseconds since the epoch. nullopt is a calendar cell that does not exist: a
    // position past the real length of the parent's period, and everything nested inside it.
    std::vector<std::optional<int64_t>> dimension_values(int64_t cell) const {
        std::vector<std::optional<int64_t>> values;
        int64_t stride = cells;
        auto datetime = calendar.initial_datetime;
        bool exists = true;
        for (size_t i = 0; i < calendar.dimensions.size(); ++i) {
            const auto& dimension = calendar.dimensions[i];
            stride /= dimension.size;
            const int64_t index = cell / stride % dimension.size + 1;
            if (!dimension.time) {
                values.emplace_back(index);
                continue;
            }
            if (exists) {
                datetime = dimension.time->add_offset_from_int(datetime, index);
                exists =
                    dimension.time->parent_dimension_index == -1 || position_in_parent(calendar, i, datetime) == index;
            }
            if (exists) {
                values.emplace_back(chrono::duration_cast<chrono::microseconds>(datetime.time_since_epoch()).count());
            } else {
                values.emplace_back(std::nullopt);
            }
        }
        return values;
    }

    // The row of the cell `dims` names
    int64_t cell_of(const std::unordered_map<std::string, int64_t>& dims, const std::string& operation) const {
        const char other = operation == "read" ? 'w' : 'r';
        if (!open) {
            cannot(operation, "'" + path + "' is closed");
        }
        if (mode == other) {
            cannot(operation, "'" + path + "' is open in mode '" + std::string(1, mode) + "'");
        }
        if (dims.size() != metadata.dimensions.size()) {
            cannot(
                operation,
                "expected " + std::to_string(metadata.dimensions.size()) + " dimensions, got " +
                    std::to_string(dims.size())
            );
        }
        int64_t cell = 0;
        for (const auto& dimension : metadata.dimensions) {
            const auto it = dims.find(dimension.name);
            if (it == dims.end()) {
                cannot(operation, "missing dimension '" + dimension.name + "'");
            }
            if (it->second < 1 || it->second > dimension.size) {
                cannot(
                    operation,
                    "dimension '" + dimension.name + "' value " + std::to_string(it->second) +
                        " is out of bounds [1, " + std::to_string(dimension.size) + "]"
                );
            }
            cell = cell * dimension.size + it->second - 1;
        }
        const auto values = dimension_values(cell);
        for (size_t i = 0; i < values.size(); ++i) {
            if (!values[i]) {
                const auto& dimension = metadata.dimensions[i];
                cannot(
                    operation,
                    "dimension '" + dimension.name + "' value " + std::to_string(dims.at(dimension.name)) +
                        " names a calendar cell that does not exist: it is past the end of the period it is in"
                );
            }
        }
        return cell;
    }

    void open_writer() {
        const std::string operation = "open_file";
        try {
            schema = arrow_schema(metadata);
        } catch (const Json::exception&) {  // the only thing that fails to serialize
            cannot(operation, "a name, unit or description is not valid UTF-8");
        }
        sink = value_of(arrow::io::FileOutputStream::Open(path), operation, path);
        pq::ArrowWriterProperties::Builder arrow_properties;
        arrow_properties.store_schema();  // the Arrow schema carries the field metadata
        writer = value_of(
            pq::arrow::FileWriter::Open(
                *schema,
                arrow::default_memory_pool(),
                sink,
                writer_properties(metadata),
                arrow_properties.build()
            ),
            operation,
            path
        );
        for (const auto& field : schema->fields()) {
            builders.push_back(value_of(arrow::MakeBuilder(field->type()), operation, path));
        }
        batch_rows = std::clamp<int64_t>(MAX_BATCH_VALUES / schema->num_fields(), 1, MAX_BATCH_ROWS);
    }

    // data is one value per label, or null for a cell nobody wrote
    void append_row(int64_t cell, const double* data) {
        const auto values = dimension_values(cell);
        const size_t n_dimensions = values.size();
        for (size_t i = 0; i < n_dimensions; ++i) {
            if (!values[i]) {
                check(builders[i]->AppendNull(), "write", path);
            } else if (metadata.dimensions[i].frequency) {
                check(static_cast<arrow::TimestampBuilder&>(*builders[i]).Append(*values[i]), "write", path);
            } else {
                const auto index = static_cast<int32_t>(*values[i]);
                check(static_cast<arrow::Int32Builder&>(*builders[i]).Append(index), "write", path);
            }
        }
        for (size_t i = 0; i < metadata.labels.size(); ++i) {
            auto& builder = static_cast<arrow::DoubleBuilder&>(*builders[n_dimensions + i]);
            check(!data || std::isnan(data[i]) ? builder.AppendNull() : builder.Append(data[i]), "write", path);
        }
        if (builders[0]->length() == batch_rows) {
            flush();
        }
    }

    // Hands the buffered rows to Arrow, which starts a new row group whenever the current one is full
    void flush() {
        const int64_t rows = builders[0]->length();
        if (rows == 0) {
            return;
        }
        arrow::ArrayVector columns;
        for (auto& builder : builders) {
            columns.push_back(value_of(builder->Finish(), "write", path));
        }
        check(writer->WriteRecordBatch(*arrow::RecordBatch::Make(schema, rows, std::move(columns))), "write", path);
    }

    void write_nulls_until(int64_t cell) {
        for (; next_cell < cell; ++next_cell) {
            append_row(next_cell, nullptr);
        }
    }

    void open_reader() {
        const std::string not_quiver = "'" + path + "' is not a Quiver Parquet file: ";
        auto source = value_of(arrow::io::ReadableFile::Open(path), "open_file", path);
        const int64_t size = value_of(source->GetSize(), "open_file", path);
        // Arrow decodes the whole footer before any check below runs, and a crafted list decodes into hundreds
        // of times its size. A string is never longer than its file, and the longest list of a file this class
        // wrote is its columns, each of which takes far more than 64 bytes of file.
        constexpr int64_t max_limit = std::numeric_limits<int32_t>::max();
        pq::ReaderProperties properties;
        properties.set_thrift_string_size_limit(static_cast<int32_t>(std::min(size, max_limit)));
        properties.set_thrift_container_size_limit(static_cast<int32_t>(std::min(size / 64 + 16, max_limit)));
        properties.set_page_checksum_verification(true);
        std::shared_ptr<pq::FileMetaData> footer;
        try {
            reader = pq::ParquetFileReader::Open(std::move(source), properties);
            footer = reader->metadata();
        } catch (const pq::ParquetException& e) {
            cannot("open_file", not_quiver + "it is not a valid Parquet file: " + e.what());
        }
        const auto& key_values = footer->key_value_metadata();
        if (!footer->created_by().starts_with(CREATED_BY) || !key_values || !key_values->Contains(METADATA_KEY)) {
            cannot("open_file", not_quiver + "it was not written by ParquetFile");
        }
        try {
            set_metadata(from_json(key_values->Get(METADATA_KEY).ValueOrDie()));
        } catch (const std::exception& e) {
            cannot("open_file", not_quiver + "its '" + METADATA_KEY + "' metadata is invalid: " + e.what());
        }
        // read() relies on all of this: the row of a cell, a DOUBLE with nulls per label, a bounded row group
        const size_t n_dimensions = metadata.dimensions.size();
        const auto n_columns = static_cast<int>(n_dimensions + metadata.labels.size());
        const auto& columns = *footer->schema();
        bool matches = footer->num_rows() == cells && columns.num_columns() == n_columns &&
                       columns.group_node()->field_count() == n_columns;
        for (size_t i = 0; matches && i < static_cast<size_t>(n_columns); ++i) {
            const auto* column = columns.Column(static_cast<int>(i));
            if (i < n_dimensions) {
                const auto& dimension = metadata.dimensions[i];
                matches = column->name() == dimension.name &&
                          column->physical_type() == (dimension.frequency ? pq::Type::INT64 : pq::Type::INT32);
            } else {
                matches = column->name() == metadata.labels[i - n_dimensions].name &&
                          column->physical_type() == pq::Type::DOUBLE && column->max_definition_level() == 1 &&
                          column->max_repetition_level() == 0;
            }
        }
        int64_t rows = 0;
        for (int group = 0; matches && group < footer->num_row_groups(); ++group) {
            const int64_t group_rows = footer->RowGroup(group)->num_rows();
            matches = group_rows <= max_group_rows(metadata.labels.size());
            group_ends.push_back(rows += group_rows);
        }
        if (!matches || rows != cells) {
            cannot("open_file", not_quiver + "its rows and columns are not the ones its metadata describes");
        }
    }

    // ponytail: a read decodes every label column of the cell's row group (at most MAX_GROUP_VALUES doubles)
    // and keeps only that one group, so reads that jump between row groups decode a group each. Reads in file
    // order decode each group once. If random reads matter, use the page index to decode one page per column.
    void decode_group(int group) {
        const auto group_reader = reader->RowGroup(group);
        const int64_t rows = group_reader->metadata()->num_rows();
        const auto n_dimensions = static_cast<int>(metadata.dimensions.size());
        cache.assign(rows * metadata.labels.size(), NaN);
        std::vector<int16_t> defined(rows);
        std::vector<double> values(rows);
        for (size_t label = 0; label < metadata.labels.size(); ++label) {
            const auto column = std::static_pointer_cast<pq::DoubleReader>(
                group_reader->Column(n_dimensions + static_cast<int>(label))
            );
            double* out = cache.data() + label * rows;
            for (int64_t row = 0; row < rows;) {
                int64_t n_values = 0;
                const int64_t n_rows = column->ReadBatch(rows - row, defined.data(), nullptr, values.data(), &n_values);
                if (n_rows == 0) {
                    throw pq::ParquetException("a column chunk is shorter than its row group");
                }
                for (int64_t i = 0, value = 0; i < n_rows; ++i) {
                    if (defined[i]) {
                        out[row + i] = values[value++];
                    }
                }
                row += n_rows;
            }
        }
        cached_group = group;
    }
};

ParquetFile::ParquetFile(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}

ParquetFile::~ParquetFile() {
    try {
        close();
    } catch (...) {  // NOLINT(bugprone-empty-catch) a destructor cannot report; call close() to see the error
    }
}

ParquetFile::ParquetFile(ParquetFile&& other) noexcept = default;

ParquetFile& ParquetFile::operator=(ParquetFile&& other) noexcept {
    if (this != &other) {
        const ParquetFile closing(std::move(*this));  // closes the file this one held
        impl_ = std::move(other.impl_);
    }
    return *this;
}

ParquetFile ParquetFile::open_file(
    const std::string& file_path,
    char mode,
    const std::optional<ParquetMetadata>& metadata
) {
    auto impl = std::make_unique<Impl>();
    impl->file_path = file_path;
    impl->path = file_path + std::string(PARQUET_EXTENSION);
    impl->mode = mode;
    if (mode == 'w') {
        if (!metadata) {
            cannot("open_file", "metadata is required to open a file for writing");
        }
        impl->set_metadata(*metadata);  // validates, before the file is created
        impl->open_writer();
    } else if (mode == 'r') {
        if (metadata) {
            cannot("open_file", "metadata is read from the file when opening for reading; do not pass it");
        }
        impl->open_reader();
    } else {
        cannot("open_file", "invalid mode '" + std::string(1, mode) + "'; use 'r' or 'w'");
    }
    return ParquetFile(std::move(impl));
}

void ParquetFile::close() {
    if (!impl_ || !impl_->open) {
        return;
    }
    impl_->open = false;
    if (impl_->mode == 'r') {
        impl_->reader.reset();
        return;
    }
    impl_->write_nulls_until(impl_->cells);
    impl_->flush();
    check(impl_->writer->Close(), "close", impl_->path);
    check(impl_->sink->Close(), "close", impl_->path);
}

std::vector<double> ParquetFile::read(const std::unordered_map<std::string, int64_t>& dims) {
    auto& impl = *impl_;
    const int64_t row = impl.cell_of(dims, "read");
    const auto group_end = std::upper_bound(impl.group_ends.begin(), impl.group_ends.end(), row);
    const auto group = static_cast<int>(group_end - impl.group_ends.begin());
    if (group != impl.cached_group) {
        try {
            impl.decode_group(group);
        } catch (const pq::ParquetException& e) {
            impl.cached_group = -1;
            throw std::runtime_error("Failed to read: '" + impl.path + "': " + e.what());
        }
    }
    const int64_t group_start = group == 0 ? 0 : impl.group_ends[group - 1];
    const int64_t group_rows = *group_end - group_start;
    std::vector<double> data(impl.metadata.labels.size());
    for (size_t label = 0; label < data.size(); ++label) {
        data[label] = impl.cache[label * group_rows + row - group_start];
    }
    return data;
}

void ParquetFile::write(const std::vector<double>& data, const std::unordered_map<std::string, int64_t>& dims) {
    auto& impl = *impl_;
    const int64_t cell = impl.cell_of(dims, "write");
    if (data.size() != impl.metadata.labels.size()) {
        cannot(
            "write",
            "data has " + std::to_string(data.size()) + " values, the file has " +
                std::to_string(impl.metadata.labels.size()) + " labels"
        );
    }
    if (cell < impl.next_cell) {
        cannot(
            "write",
            "cells must be written in increasing order (first dimension outermost): this cell is at or before the "
            "last one written or skipped"
        );
    }
    impl.write_nulls_until(cell);
    impl.append_row(cell, data.data());
    impl.next_cell = cell + 1;
}

const ParquetMetadata& ParquetFile::get_metadata() const {
    return impl_->metadata;
}

const std::string& ParquetFile::get_file_path() const {
    return impl_->file_path;
}

}  // namespace quiver
