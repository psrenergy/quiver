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
// The one column all the time dimensions of a file share. Reserved: no dimension or label can have this name.
const std::string TIME_COLUMN = "datetime";
// The layout footer text, for a reader with nothing but the file. LAYOUT_TIME is left out of a file with no time
// dimension, and LAYOUT_UNSORTED is added to one whose time column is not sorted (see sorted_columns).
const std::string LAYOUT_HEAD =
    "One row per cell. A cell is one combination of the dimension values, and the dimensions are listed in order, "
    "with their sizes and the column each is in, in the 'quiver' key (a JSON document). A dimension without a "
    "frequency is a column of its own that holds a 1-based index; it has no duration and no calendar meaning in "
    "this file, wherever it is listed. ";
const std::string LAYOUT_TIME =
    "The dimensions with a frequency are the time dimensions, each nested in the time dimension before it (such as "
    "hours in months in years), and they have no column of their own: together they are the one column 'datetime', "
    "which stands where the first of them is listed. 'datetime' is a timestamp without time zone, to be read as "
    "written and not localized: this calendar has no daylight-saving shifts and every day has 24 hours. It is the "
    "start of the row's period of the innermost time dimension, a period that lasts one unit of that dimension's "
    "frequency, and it is never null. The period of an outer yearly, monthly, daily or hourly dimension is "
    "date_trunc of it, as in date_trunc('month', datetime), for grouping and filtering. A weekly dimension is not "
    "the calendar week and date_trunc('week', datetime) is not its period: a week is seven days counted from the "
    "day of initial_datetime, so its index is floor((date of datetime - date of initial_datetime) / 7 days) + 1. "
    "The index of any other time dimension is the position of its period inside the outer one (hour 1 to 744 of "
    "the month), and for the outermost it counts from the period that contains initial_datetime. initial_datetime "
    "(in the 'quiver' key) is as the author gave it and only anchors the calendar: the first period is the whole "
    "period that contains it, and the rows of that period before initial_datetime are ordinary rows, their values "
    "written by the author like any other. There is a row for every combination that exists on the calendar and "
    "for no other, whether it has values or not, so the row count is not the product of the dimension sizes: the "
    "size of a nested time dimension is at most what its parent's period can hold (up to 31 days or 744 hours in a "
    "month); a period shorter than the size has fewer rows, and one longer than the size stops at the size. ";
const std::string LAYOUT_ORDER =
    "After the dimension columns comes one DOUBLE column per label (a label is a value column: one series). Rows "
    "are in dimension order, the first dimension outermost, and the sorting_columns of the row groups name the "
    "columns that order sorts. ";
const std::string LAYOUT_UNSORTED =
    "In this file a dimension without a frequency is listed between two time dimensions, so 'datetime' restarts "
    "for each of its values and goes back and forth through the file: the rows are not sorted by 'datetime', and "
    "must be sorted before their order is relied on. ";
const std::string LAYOUT_TAIL =
    "Column names are the names as given and may need quoting in SQL. A null in a value column means the cell has "
    "no value: the author skipped it or gave NaN. The file holds no NaN, so null is the only mark of a missing "
    "value, and no dimension column is null. Each column's unit and description are in its field metadata (Arrow "
    "schema) and in the 'quiver' key, and the file's description, if it has one, is in the 'description' key. In "
    "DuckDB: SELECT decode(value) FROM parquet_kv_metadata('<file>') WHERE decode(key) = 'quiver'.";

// A writer holds one row group in memory, and a reader decodes one: 64 MiB of values, at most 2^20 rows.
constexpr int64_t MAX_GROUP_VALUES = int64_t{1} << 23;
constexpr int64_t MAX_GROUP_ROWS = int64_t{1} << 20;
constexpr int64_t MAX_BATCH_VALUES = int64_t{1} << 18;
constexpr int64_t MAX_BATCH_ROWS = int64_t{1} << 13;
// ponytail: opening a file builds a table of every combination of the time indices (Impl's time_rank, and for a
// writer timestamps), so that the row of a cell is computed and not searched. This is the ceiling: 8 bytes each to
// read, 1 GiB, and 16 to write, 2 GiB.
// A calendar inside FIRST_YEAR to LAST_YEAR (see validate) stays far under it: 584 years of hours are 2^22.3.
// A file with more would need the calendar computed per row again, or a table per time dimension.
constexpr int64_t MAX_TIME_CELLS = int64_t{1} << 27;
// ponytail: the calendar is computed in std::chrono::system_clock::time_point, which counts nanoseconds in an int64
// on libstdc++ and so holds 1677-09-21 to 2262-04-11 there (MSVC and libc++ hold far more). These are the whole
// years every platform holds; a wider calendar needs the calendar code to count in seconds.
constexpr int FIRST_YEAR = 1678;
constexpr int LAST_YEAR = 2261;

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
        if (lower == TIME_COLUMN) {
            cannot(
                operation,
                "the name '" + name + "' is reserved: '" + TIME_COLUMN +
                    "' is the column that holds the time dimensions"
            );
        }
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
    int64_t time_cells = 1;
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
        if (dimension.frequency) {
            has_time = true;
            time_cells *= dimension.size;
        }
    }
    if (time_cells > MAX_TIME_CELLS) {
        cannot(
            operation,
            "the time dimensions hold " + std::to_string(time_cells) + " cells; the most a file can have is " +
                std::to_string(MAX_TIME_CELLS)
        );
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
    if (metadata.initial_datetime) {
        const int year{chrono::year_month_day{chrono::floor<chrono::days>(*metadata.initial_datetime)}.year()};
        std::tm tm{};
        if (year < FIRST_YEAR || year > LAST_YEAR ||
            !datetime::parse_iso8601(datetime::format_utc(*metadata.initial_datetime), tm) ||
            datetime::tm_to_time_point(tm) != *metadata.initial_datetime) {
            cannot(
                operation,
                "initial_datetime must be a whole second in the years " + std::to_string(FIRST_YEAR) + " to " +
                    std::to_string(LAST_YEAR)
            );
        }
    }
    try {
        calendar_of(metadata).validate_time_dimension_metadata();
    } catch (const std::exception& e) {
        cannot(operation, std::string("invalid time dimensions: ") + e.what());
    }
    // The outermost time dimension is the one whose size no calendar rule bounds, and past LAST_YEAR the
    // timestamps wrap around where the clock counts nanoseconds
    const auto outermost =
        std::ranges::find_if(metadata.dimensions, [](const auto& d) { return d.frequency.has_value(); });
    if (outermost != metadata.dimensions.end()) {
        const auto day = chrono::floor<chrono::days>(*metadata.initial_datetime);
        const chrono::year_month_day date{day};
        const int64_t days = day.time_since_epoch().count();
        const int64_t hour = chrono::floor<chrono::hours>(*metadata.initial_datetime - day).count();
        const int64_t last_day = chrono::sys_days{chrono::year{LAST_YEAR} / 12 / 31}.time_since_epoch().count();
        const int64_t size = outermost->size;
        bool ends_late = false;
        switch (*outermost->frequency) {
        case TimeFrequency::Yearly:
            ends_late = static_cast<int>(date.year()) + size > LAST_YEAR + 1;
            break;
        case TimeFrequency::Monthly:
            ends_late = static_cast<int>(date.year()) * 12 + static_cast<unsigned>(date.month()) - 1 + size >
                        (LAST_YEAR + 1) * 12;
            break;
        case TimeFrequency::Weekly:
            ends_late = days + size * 7 > last_day + 1;
            break;
        case TimeFrequency::Daily:
            ends_late = days + size > last_day + 1;
            break;
        case TimeFrequency::Hourly:
            ends_late = days * 24 + hour + size > (last_day + 1) * 24;
            break;
        }
        if (ends_late) {
            cannot(
                operation,
                "dimension '" + outermost->name + "' has size " + std::to_string(size) +
                    ", which from initial_datetime ends after the year " + std::to_string(LAST_YEAR)
            );
        }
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
    if (std::ranges::any_of(metadata.dimensions, [](const auto& d) { return d.frequency.has_value(); })) {
        json["time_column"] = TIME_COLUMN;  // for a reader: where the dimensions with a frequency are
    }
    json["dimensions"] = Json::array();
    for (const auto& dimension : metadata.dimensions) {
        Json entry;
        entry["name"] = dimension.name;
        entry["size"] = dimension.size;
        entry["column"] = dimension.frequency ? TIME_COLUMN : dimension.name;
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

// The dimension columns in file order: a dimension without a frequency, or, where the first time dimension is
// declared, nullptr for the one time column.
std::vector<const ParquetDimension*> dimension_columns(const ParquetMetadata& metadata) {
    std::vector<const ParquetDimension*> columns;
    bool has_time = false;
    for (const auto& dimension : metadata.dimensions) {
        if (!dimension.frequency) {
            columns.push_back(&dimension);
        } else if (!has_time) {
            columns.push_back(nullptr);
            has_time = true;
        }
    }
    return columns;
}

// How many of the dimension columns the rows are sorted by. Rows are in dimension order and the time column grows
// with the time dimensions taken together, so a dimension declared between two time dimensions breaks the order
// from the time column on: the innermost time restarts for each of its values.
size_t sorted_columns(const ParquetMetadata& metadata) {
    size_t before_time = 0;
    bool has_time = false;
    bool after_time = false;  // a dimension without a frequency follows a time dimension
    for (const auto& dimension : metadata.dimensions) {
        if (!dimension.frequency) {
            before_time += has_time ? 0 : 1;
            after_time = has_time;
        } else if (after_time) {
            return before_time;
        } else {
            has_time = true;
        }
    }
    return dimension_columns(metadata).size();
}

// What a generic reader sees: the column names and types, and every description and unit as field metadata
std::shared_ptr<arrow::Schema> arrow_schema(const ParquetMetadata& metadata) {
    // The time column stands for every time dimension, so its description names them
    std::string frequency;
    std::string time_description;
    for (const auto& dimension : metadata.dimensions) {
        if (dimension.frequency) {
            frequency = frequency_to_string(*dimension.frequency);
            time_description += (time_description.empty() ? "" : "; ") + dimension.name + " (" + frequency + ")" +
                                (dimension.description.empty() ? "" : ": " + dimension.description);
        }
    }
    time_description = "The start of the row's " + frequency +
                       " period. It combines the time dimensions, outermost first: " + time_description;

    arrow::FieldVector fields;
    for (const auto* dimension : dimension_columns(metadata)) {
        if (dimension) {
            fields.push_back(with_metadata(
                arrow::field(dimension->name, arrow::int32(), false),
                {{"role", "dimension"}, {"description", dimension->description}}
            ));
        } else {
            fields.push_back(with_metadata(
                arrow::field(TIME_COLUMN, arrow::timestamp(arrow::TimeUnit::MICRO), false),
                {{"role", "time"}, {"frequency", frequency}, {"description", time_description}}
            ));
        }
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
    key_values->Append(
        LAYOUT_KEY,
        LAYOUT_HEAD + (frequency.empty() ? "" : LAYOUT_TIME) + LAYOUT_ORDER +
            (sorted_columns(metadata) < dimension_columns(metadata).size() ? LAYOUT_UNSORTED : "") + LAYOUT_TAIL
    );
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
    for (const auto* dimension : dimension_columns(metadata)) {
        builder.encoding(dimension ? dimension->name : TIME_COLUMN, pq::Encoding::DELTA_BINARY_PACKED);
    }
    std::vector<pq::SortingColumn> sorting;
    for (size_t i = 0; i < sorted_columns(metadata); ++i) {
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
    int64_t cells = 1;        // every combination of the dimension values, whether it exists on the calendar or not
    int64_t plain_cells = 1;  // the same over the dimensions without a frequency
    int64_t time_cells = 1;   // and over the time dimensions
    int64_t rows = 0;
    // A time cell is one combination of the time indices, numbered with the first time dimension outermost.
    // time_rank[t] is how many of the time cells before t exist on the calendar, and one more entry closes it, so
    // the time cells [a, b) hold time_rank[b] - time_rank[a] that exist. A file with no time dimension has one
    // time cell. For a writer, timestamps holds, for the ones that exist, the start of the innermost period in
    // microseconds since the epoch.
    std::vector<int64_t> time_rank;
    std::vector<int64_t> timestamps;
    int64_t existing_time_cells = 0;
    bool open = true;

    // Mode 'w'
    std::shared_ptr<arrow::Schema> schema;
    std::shared_ptr<arrow::io::FileOutputStream> sink;
    std::unique_ptr<pq::arrow::FileWriter> writer;
    std::vector<std::unique_ptr<arrow::ArrayBuilder>> builders;  // one per column, holding the rows not yet written
    int64_t batch_rows = 0;
    int64_t next_cell = 0;
    std::vector<int64_t> row_indices;  // of the row being appended; kept to save an allocation per row

    // Mode 'r'
    std::unique_ptr<pq::ParquetFileReader> reader;
    std::vector<int64_t> group_ends;  // per row group, the row after its last
    int cached_group = -1;
    std::vector<double> cache;  // the label columns of cached_group, one after the other

    void set_metadata(ParquetMetadata value) {
        validate(value);
        metadata = std::move(value);
        for (const auto& dimension : metadata.dimensions) {
            cells *= dimension.size;
            (dimension.frequency ? time_cells : plain_cells) *= dimension.size;
        }
    }

    // Walks the calendar. Apart from set_metadata because it costs time and memory by the sizes the metadata
    // declares, which open_reader first holds against the file (see there).
    void build_time_table() {
        const auto calendar = calendar_of(metadata);
        time_rank.reserve(time_cells + 1);
        if (mode == 'w') {
            timestamps.reserve(time_cells);
        }
        add_time_cells(calendar, 0, calendar.initial_datetime, time_cells);
        time_rank.push_back(existing_time_cells);
        rows = existing_time_cells * plain_cells;
    }

    // Appends to time_rank and timestamps the `span` time cells that share the time indices before dimension
    // `from`; `datetime` is the start of the period those indices name. A position past the real length of the
    // parent's period is a calendar cell that does not exist, and so is everything nested in it.
    void add_time_cells(
        const BinaryMetadata& calendar,
        size_t from,
        chrono::system_clock::time_point datetime,
        int64_t span
    ) {
        while (from < calendar.dimensions.size() && !calendar.dimensions[from].time) {
            ++from;
        }
        if (from == calendar.dimensions.size()) {
            time_rank.push_back(existing_time_cells++);
            if (mode == 'w') {
                timestamps.push_back(chrono::duration_cast<chrono::microseconds>(datetime.time_since_epoch()).count());
            }
            return;
        }
        const auto& dimension = calendar.dimensions[from];
        span /= dimension.size;
        for (int64_t index = 1; index <= dimension.size; ++index) {
            const auto start = dimension.time->add_offset_from_int(datetime, index);
            if (dimension.time->parent_dimension_index == -1 || position_in_parent(calendar, from, start) == index) {
                add_time_cells(calendar, from + 1, start, span);
            } else {
                time_rank.insert(time_rank.end(), span, existing_time_cells);
            }
        }
    }

    struct Location {
        int64_t row = 0;
        int64_t time_cell = 0;
        int missing = -1;  // the time dimension whose index names a calendar cell that does not exist, if any
    };

    // Where the cell with these 0-based indices is. Whether a cell exists depends on its time indices only, so
    // the rows before it are counted from time_rank, one step per dimension.
    Location locate(const std::vector<int64_t>& indices) const {
        Location at;
        int64_t span = time_cells;      // the time cells that share the time indices so far
        int64_t repeats = plain_cells;  // the rows of each of them that share the other indices so far
        for (size_t i = 0; i < indices.size(); ++i) {
            const auto& dimension = metadata.dimensions[i];
            if (!dimension.frequency) {
                repeats /= dimension.size;
                at.row += indices[i] * repeats * (time_rank[at.time_cell + span] - time_rank[at.time_cell]);
                continue;
            }
            span /= dimension.size;
            const int64_t first = at.time_cell;
            at.time_cell += indices[i] * span;
            at.row += (time_rank[at.time_cell] - time_rank[first]) * repeats;
            if (time_rank[at.time_cell + span] == time_rank[at.time_cell]) {
                at.missing = static_cast<int>(i);
                return at;
            }
        }
        return at;
    }

    struct Cell {
        int64_t cell;  // among every combination of the dimension values: the order writes must follow
        int64_t row;
    };

    // The cell `dims` names
    Cell cell_of(const std::unordered_map<std::string, int64_t>& dims, const std::string& operation) const {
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
        std::vector<int64_t> indices;  // 0-based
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
            indices.push_back(it->second - 1);
        }
        const auto at = locate(indices);
        if (at.missing != -1) {
            const auto& dimension = metadata.dimensions[at.missing];
            cannot(
                operation,
                "dimension '" + dimension.name + "' value " + std::to_string(indices[at.missing] + 1) +
                    " names a calendar cell that does not exist: it is past the end of the period it is in"
            );
        }
        return {cell, at.row};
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

    // data is one value per label, or null for a cell nobody wrote. A calendar cell that does not exist is no row.
    void append_row(int64_t cell, const double* data) {
        row_indices.resize(metadata.dimensions.size());
        for (size_t i = row_indices.size(); i-- > 0; cell /= metadata.dimensions[i].size) {
            row_indices[i] = cell % metadata.dimensions[i].size;
        }
        const auto at = locate(row_indices);
        if (at.missing != -1) {
            return;
        }
        size_t column = 0;
        bool has_time = false;
        for (size_t i = 0; i < row_indices.size(); ++i) {
            if (!metadata.dimensions[i].frequency) {
                const auto index = static_cast<int32_t>(row_indices[i] + 1);
                check(static_cast<arrow::Int32Builder&>(*builders[column++]).Append(index), "write", path);
            } else if (!has_time) {
                const int64_t timestamp = timestamps[time_rank[at.time_cell]];
                check(static_cast<arrow::TimestampBuilder&>(*builders[column++]).Append(timestamp), "write", path);
                has_time = true;
            }
        }
        for (size_t i = 0; i < metadata.labels.size(); ++i) {
            auto& builder = static_cast<arrow::DoubleBuilder&>(*builders[column + i]);
            check(!data || std::isnan(data[i]) ? builder.AppendNull() : builder.Append(data[i]), "write", path);
        }
        if (builders[0]->length() == batch_rows) {
            flush();
        }
    }

    // Hands the buffered rows to Arrow, which starts a new row group whenever the current one is full
    void flush() {
        const int64_t batch = builders[0]->length();
        if (batch == 0) {
            return;
        }
        arrow::ArrayVector columns;
        for (auto& builder : builders) {
            columns.push_back(value_of(builder->Finish(), "write", path));
        }
        check(writer->WriteRecordBatch(*arrow::RecordBatch::Make(schema, batch, std::move(columns))), "write", path);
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
        // read() relies on all of this: the row of a cell, a DOUBLE with nulls per label, a bounded row group.
        // The time table comes last, and only for a file with about the rows its metadata declares: nothing in a
        // footer is checksummed, and the table of a few bytes of JSON that declare 60 million hours takes seconds
        // and half a gigabyte to build. The calendar drops less than one cell in eight (28 days of 31 is the most).
        const auto dimensions = dimension_columns(metadata);
        const size_t n_dimensions = dimensions.size();
        const auto n_columns = static_cast<int>(n_dimensions + metadata.labels.size());
        const auto& columns = *footer->schema();
        bool matches = footer->num_rows() <= cells && footer->num_rows() >= cells - cells / 8 &&
                       columns.num_columns() == n_columns && columns.group_node()->field_count() == n_columns;
        for (size_t i = 0; matches && i < static_cast<size_t>(n_columns); ++i) {
            const auto* column = columns.Column(static_cast<int>(i));
            if (i < n_dimensions) {
                const auto* dimension = dimensions[i];
                matches = column->name() == (dimension ? dimension->name : TIME_COLUMN) &&
                          column->physical_type() == (dimension ? pq::Type::INT32 : pq::Type::INT64) &&
                          column->max_definition_level() == 0 && column->max_repetition_level() == 0;
            } else {
                matches = column->name() == metadata.labels[i - n_dimensions].name &&
                          column->physical_type() == pq::Type::DOUBLE && column->max_definition_level() == 1 &&
                          column->max_repetition_level() == 0;
            }
        }
        int64_t group_end = 0;
        for (int group = 0; matches && group < footer->num_row_groups(); ++group) {
            const int64_t group_rows = footer->RowGroup(group)->num_rows();
            matches = group_rows <= max_group_rows(metadata.labels.size());
            group_ends.push_back(group_end += group_rows);
        }
        if (matches) {
            build_time_table();
        }
        if (!matches || group_end != rows || footer->num_rows() != rows) {
            cannot("open_file", not_quiver + "its rows and columns are not the ones its metadata describes");
        }
    }

    // ponytail: a read decodes every label column of the cell's row group (at most MAX_GROUP_VALUES doubles)
    // and keeps only that one group, so reads that jump between row groups decode a group each. Reads in file
    // order decode each group once. If random reads matter, use the page index to decode one page per column.
    void decode_group(int group) {
        const auto group_reader = reader->RowGroup(group);
        const int64_t group_rows = group_reader->metadata()->num_rows();
        const auto n_dimensions = static_cast<int>(dimension_columns(metadata).size());
        cache.assign(group_rows * metadata.labels.size(), NaN);
        std::vector<int16_t> defined(group_rows);
        std::vector<double> values(group_rows);
        for (size_t label = 0; label < metadata.labels.size(); ++label) {
            const auto column = std::static_pointer_cast<pq::DoubleReader>(
                group_reader->Column(n_dimensions + static_cast<int>(label))
            );
            double* out = cache.data() + label * group_rows;
            for (int64_t row = 0; row < group_rows;) {
                int64_t n_values = 0;
                const int64_t n_rows =
                    column->ReadBatch(group_rows - row, defined.data(), nullptr, values.data(), &n_values);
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
        impl->build_time_table();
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
    const int64_t row = impl.cell_of(dims, "read").row;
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
    const int64_t cell = impl.cell_of(dims, "write").cell;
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
