#include <arrow/api.h>
#include <arrow/io/file.h>
#include <arrow/util/key_value_metadata.h>
#include <gmock/gmock.h>
#include <gtest/gtest.h>
#include <parquet/arrow/reader.h>
#include <parquet/arrow/writer.h>
#include <parquet/column_page.h>
#include <parquet/column_reader.h>
#include <parquet/file_reader.h>
#include <parquet/metadata.h>
#include <parquet/page_index.h>
#include <parquet/statistics.h>
#include <quiver/parquet/parquet_file.h>

#include <chrono>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <limits>
#include <string>
#include <vector>

using namespace quiver;
using namespace std::chrono;
using ::testing::HasSubstr;
namespace fs = std::filesystem;

namespace {

const double NaN = std::numeric_limits<double>::quiet_NaN();

int64_t micros(sys_days day, int hour = 0) {
    return duration_cast<microseconds>((day + hours{hour}).time_since_epoch()).count();
}

class ParquetFileTest : public ::testing::Test {
protected:
    void SetUp() override {
        path = (fs::temp_directory_path() / "quiver_parquet_file_test").string();
    }

    void TearDown() override {
        fs::remove(path + ".parquet");
    }

    std::string path;

    static ParquetMetadata simple_metadata() {
        ParquetMetadata metadata;
        metadata.description = "Generation by plant";
        metadata.dimensions = {{"scenario", 3, "Inflow scenario", {}}, {"block", 2, "", {}}};
        metadata.labels = {{"plant_a", "MW", "Run-of-river plant"}, {"plant_b", "GWh", ""}};
        return metadata;
    }

    // month x day, starting in a leap February so that days 30 and 31 of the first month do not exist
    static ParquetMetadata nested_metadata() {
        ParquetMetadata metadata;
        metadata.dimensions = {
            {"scenario", 2, "", {}},
            {"month", 3, "", TimeFrequency::Monthly},
            {"day", 31, "", TimeFrequency::Daily},
        };
        metadata.labels = {{"price", "$/MWh", ""}};
        metadata.initial_datetime = sys_days{2024y / February / 10} + hours{7};
        return metadata;
    }

    std::shared_ptr<arrow::Table> read_with_arrow(std::unique_ptr<parquet::arrow::FileReader>* keep = nullptr) const {
        auto source = arrow::io::ReadableFile::Open(path + ".parquet").ValueOrDie();
        auto reader = parquet::arrow::OpenFile(source, arrow::default_memory_pool()).ValueOrDie();
        auto table = reader->ReadTable().ValueOrDie();
        if (keep) {
            *keep = std::move(reader);
        }
        return table;
    }

    template <typename F>
    static void expect_error(F&& call, const std::string& message) {
        try {
            call();
            FAIL() << "expected an error containing: " << message;
        } catch (const std::runtime_error& e) {
            EXPECT_THAT(e.what(), HasSubstr(message));
        }
    }
};

}  // namespace

// ============================================================================
// Round trips
// ============================================================================

TEST_F(ParquetFileTest, WriteThenReadEveryCell) {
    {
        auto file = ParquetFile::open_file(path, 'w', simple_metadata());
        EXPECT_EQ(file.get_file_path(), path);
        for (int64_t scenario = 1; scenario <= 3; ++scenario) {
            for (int64_t block = 1; block <= 2; ++block) {
                file.write({scenario * 10.0 + block, -0.5 * block}, {{"scenario", scenario}, {"block", block}});
            }
        }
    }
    auto file = ParquetFile::open_file(path, 'r');
    // In any order: reads are random access
    for (int64_t scenario = 3; scenario >= 1; --scenario) {
        for (int64_t block = 1; block <= 2; ++block) {
            EXPECT_EQ(
                file.read({{"scenario", scenario}, {"block", block}}),
                (std::vector<double>{scenario * 10.0 + block, -0.5 * block})
            );
        }
    }
}

TEST_F(ParquetFileTest, AFileWithNoDimensionsIsOneCell) {
    ParquetMetadata metadata;
    metadata.labels = {{"total", "MWh", ""}};
    ParquetFile::open_file(path, 'w', metadata).write({7.0}, {});
    EXPECT_EQ(ParquetFile::open_file(path, 'r').read({}), std::vector<double>{7.0});
    EXPECT_EQ(read_with_arrow()->num_rows(), 1);
}

TEST_F(ParquetFileTest, ReopenRestoresMetadata) {
    auto metadata = nested_metadata();
    metadata.description = "Spot prices";
    metadata.dimensions[1].description = "Calendar month";
    ParquetFile::open_file(path, 'w', metadata).close();

    const auto file = ParquetFile::open_file(path, 'r');
    const auto& read = file.get_metadata();
    EXPECT_EQ(read.description, "Spot prices");
    EXPECT_EQ(read.initial_datetime, metadata.initial_datetime);
    ASSERT_EQ(read.dimensions.size(), 3u);
    EXPECT_EQ(read.dimensions[0].name, "scenario");
    EXPECT_EQ(read.dimensions[0].size, 2);
    EXPECT_FALSE(read.dimensions[0].frequency);
    EXPECT_EQ(read.dimensions[1].description, "Calendar month");
    EXPECT_EQ(read.dimensions[1].frequency, TimeFrequency::Monthly);
    EXPECT_EQ(read.dimensions[2].frequency, TimeFrequency::Daily);
    EXPECT_EQ(read.dimensions[2].size, 31);
    ASSERT_EQ(read.labels.size(), 1u);
    EXPECT_EQ(read.labels[0].name, "price");
    EXPECT_EQ(read.labels[0].unit, "$/MWh");
    EXPECT_EQ(read.labels[0].description, "");
}

TEST_F(ParquetFileTest, NanSkippedAndUnwrittenCellsAreNulls) {
    {
        auto file = ParquetFile::open_file(path, 'w', simple_metadata());
        file.write({1.0, NaN}, {{"scenario", 1}, {"block", 2}});  // skips (1, 1)
        file.write({NaN, 4.0}, {{"scenario", 2}, {"block", 2}});  // skips (2, 1); scenario 3 is never written
        file.close();
        file.close();  // idempotent
    }
    auto file = ParquetFile::open_file(path, 'r');
    const auto expect = [&](int64_t scenario, int64_t block, bool first_null, bool second_null) {
        const auto data = file.read({{"scenario", scenario}, {"block", block}});
        EXPECT_EQ(std::isnan(data[0]), first_null) << scenario << "," << block;
        EXPECT_EQ(std::isnan(data[1]), second_null) << scenario << "," << block;
    };
    expect(1, 1, true, true);
    expect(1, 2, false, true);
    expect(2, 1, true, true);
    expect(2, 2, true, false);
    expect(3, 1, true, true);
    expect(3, 2, true, true);

    // They are real nulls in the file, not NaN values
    const auto table = read_with_arrow();
    EXPECT_EQ(table->GetColumnByName("plant_a")->null_count(), 5);
    EXPECT_EQ(table->GetColumnByName("plant_b")->null_count(), 5);
}

TEST_F(ParquetFileTest, ManyLabels) {
    ParquetMetadata metadata;
    metadata.dimensions = {{"stage", 4, "", {}}};
    for (int i = 0; i < 300; ++i) {
        metadata.labels.push_back({"agent_" + std::to_string(i), "MW", ""});
    }
    std::vector<double> data(300);
    {
        auto file = ParquetFile::open_file(path, 'w', metadata);
        for (int64_t stage = 1; stage <= 4; ++stage) {
            for (int i = 0; i < 300; ++i) {
                data[i] = stage * 1000.0 + i;
            }
            file.write(data, {{"stage", stage}});
        }
    }
    auto file = ParquetFile::open_file(path, 'r');
    const auto read = file.read({{"stage", 3}});
    ASSERT_EQ(read.size(), 300u);
    EXPECT_EQ(read[0], 3000.0);
    EXPECT_EQ(read[299], 3299.0);
    EXPECT_EQ(read_with_arrow()->num_columns(), 301);
}

TEST_F(ParquetFileTest, SeveralRowGroups) {
    // One label: a row group holds 2^20 rows
    const int64_t rows = (int64_t{1} << 20) + 1000;
    const int64_t boundary = int64_t{1} << 20;
    ParquetMetadata metadata;
    metadata.dimensions = {{"index", rows, "", {}}};
    metadata.labels = {{"value", "", ""}};
    const std::vector<int64_t> written = {1, 2, boundary - 1, boundary, boundary + 1, boundary + 2, rows};
    {
        auto file = ParquetFile::open_file(path, 'w', metadata);
        for (const int64_t index : written) {
            file.write({static_cast<double>(index)}, {{"index", index}});
        }
    }
    auto file = ParquetFile::open_file(path, 'r');
    // Jumping between the two groups, in both directions
    for (const int64_t index : {rows, int64_t{1}, boundary + 1, boundary, boundary + 2, int64_t{2}, boundary - 1}) {
        EXPECT_EQ(file.read({{"index", index}}), std::vector<double>{static_cast<double>(index)});
    }
    EXPECT_TRUE(std::isnan(file.read({{"index", 3}})[0]));
    EXPECT_TRUE(std::isnan(file.read({{"index", rows - 1}})[0]));

    std::unique_ptr<parquet::arrow::FileReader> reader;
    read_with_arrow(&reader);
    const auto footer = reader->parquet_reader()->metadata();
    EXPECT_EQ(footer->num_rows(), rows);
    ASSERT_EQ(footer->num_row_groups(), 2);
    EXPECT_EQ(footer->RowGroup(0)->num_rows(), boundary);
    // Small pages, so that the page index can skip most of a column chunk
    EXPECT_GT(
        reader->parquet_reader()->GetPageIndexReader()->RowGroup(0)->GetOffsetIndex(1)->page_locations().size(),
        10u
    );
}

// ============================================================================
// Time dimensions
// ============================================================================

TEST_F(ParquetFileTest, TimeDimensionIsATimestampColumn) {
    ParquetMetadata metadata;
    metadata.dimensions = {{"stage", 14, "", TimeFrequency::Monthly}};
    metadata.labels = {{"inflow", "m3/s", ""}};
    metadata.initial_datetime = sys_days{2023y / December / 20} + hours{13};  // mid-month: a period starts on the 1st
    {
        auto file = ParquetFile::open_file(path, 'w', metadata);
        for (int64_t stage = 1; stage <= 14; ++stage) {
            file.write({static_cast<double>(stage)}, {{"stage", stage}});
        }
    }
    const auto table = read_with_arrow();
    const auto field = table->schema()->field(0);
    EXPECT_TRUE(field->type()->Equals(arrow::timestamp(arrow::TimeUnit::MICRO)));  // no time zone
    EXPECT_FALSE(field->nullable());
    EXPECT_EQ(field->metadata()->Get("frequency").ValueOrDie(), "monthly");
    const auto stage = std::static_pointer_cast<arrow::TimestampArray>(table->column(0)->chunk(0));
    EXPECT_EQ(stage->Value(0), micros(2023y / December / 1));
    EXPECT_EQ(stage->Value(1), micros(2024y / January / 1));
    EXPECT_EQ(stage->Value(3), micros(2024y / March / 1));
    EXPECT_EQ(stage->Value(13), micros(2025y / January / 1));

    auto file = ParquetFile::open_file(path, 'r');
    EXPECT_EQ(file.read({{"stage", 14}}), std::vector<double>{14.0});
}

TEST_F(ParquetFileTest, NestedTimeDimensionsAndCellsThatDoNotExist) {
    {
        auto file = ParquetFile::open_file(path, 'w', nested_metadata());
        // February 2024 has 29 days
        file.write({29.0}, {{"scenario", 1}, {"month", 1}, {"day", 29}});
        expect_error(
            [&] { file.write({30.0}, {{"scenario", 1}, {"month", 1}, {"day", 30}}); },
            "Cannot write: dimension 'day' value 30 names a calendar cell that does not exist"
        );
        file.write({31.0}, {{"scenario", 1}, {"month", 2}, {"day", 31}});  // March 31
        file.write({1.0}, {{"scenario", 2}, {"month", 3}, {"day", 1}});    // April 1
        expect_error(
            [&] { file.write({31.0}, {{"scenario", 2}, {"month", 3}, {"day", 31}}); },
            "names a calendar cell that does not exist"
        );
    }
    auto file = ParquetFile::open_file(path, 'r');
    EXPECT_EQ(file.read({{"scenario", 1}, {"month", 1}, {"day", 29}}), std::vector<double>{29.0});
    EXPECT_EQ(file.read({{"scenario", 1}, {"month", 2}, {"day", 31}}), std::vector<double>{31.0});
    EXPECT_TRUE(std::isnan(file.read({{"scenario", 1}, {"month", 1}, {"day", 1}})[0]));  // before initial_datetime
    expect_error(
        [&] { file.read({{"scenario", 1}, {"month", 1}, {"day", 31}}); },
        "Cannot read: dimension 'day' value 31 names a calendar cell that does not exist"
    );

    // The file is dense: 2 x 3 x 31 rows. A cell that does not exist is a row whose inner timestamp is null.
    const auto table = read_with_arrow();
    ASSERT_EQ(table->num_rows(), 186);
    EXPECT_FALSE(table->schema()->field(1)->nullable());
    EXPECT_TRUE(table->schema()->field(2)->nullable());
    const auto month = std::static_pointer_cast<arrow::TimestampArray>(table->column(1)->chunk(0));
    const auto day = std::static_pointer_cast<arrow::TimestampArray>(table->column(2)->chunk(0));
    const auto price = std::static_pointer_cast<arrow::DoubleArray>(table->column(3)->chunk(0));
    EXPECT_EQ(month->null_count(), 0);
    EXPECT_EQ(day->null_count(), 2 * (2 + 0 + 1));  // February 30 and 31, April 31, in both scenarios
    EXPECT_EQ(month->Value(0), micros(2024y / February / 1));
    EXPECT_EQ(day->Value(0), micros(2024y / February / 1));
    EXPECT_EQ(day->Value(28), micros(2024y / February / 29));
    EXPECT_EQ(price->Value(28), 29.0);
    EXPECT_TRUE(day->IsNull(29));
    EXPECT_TRUE(day->IsNull(30));
    EXPECT_EQ(month->Value(30), micros(2024y / February / 1));  // the outer period still names the row
    EXPECT_EQ(month->Value(31), micros(2024y / March / 1));
    EXPECT_EQ(day->Value(61), micros(2024y / March / 31));
    EXPECT_EQ(price->Value(61), 31.0);
    EXPECT_EQ(day->Value(93 + 62), micros(2024y / April / 1));
    EXPECT_EQ(price->Value(93 + 62), 1.0);
    EXPECT_TRUE(day->IsNull(185));
}

TEST_F(ParquetFileTest, HoursInsideMonthsOfANonLeapYear) {
    ParquetMetadata metadata;
    metadata.dimensions = {{"stage", 2, "", TimeFrequency::Monthly}, {"hour", 744, "", TimeFrequency::Hourly}};
    metadata.labels = {{"load", "MW", ""}};
    metadata.initial_datetime = sys_days{2025y / January / 1};
    {
        auto file = ParquetFile::open_file(path, 'w', metadata);
        file.write({1.0}, {{"stage", 1}, {"hour", 744}});  // January 31, 23:00
        file.write({2.0}, {{"stage", 2}, {"hour", 672}});  // February 28, 23:00
        expect_error([&] { file.write({3.0}, {{"stage", 2}, {"hour", 673}}); }, "does not exist");
    }
    const auto table = read_with_arrow();
    const auto hour = std::static_pointer_cast<arrow::TimestampArray>(table->column(1)->chunk(0));
    EXPECT_EQ(hour->Value(743), micros(2025y / January / 31, 23));
    EXPECT_EQ(hour->Value(744), micros(2025y / February / 1));
    EXPECT_EQ(hour->Value(744 + 671), micros(2025y / February / 28, 23));
    EXPECT_EQ(hour->null_count(), 72);  // the three days February 2025 does not have
}

TEST_F(ParquetFileTest, DaysInsideYearsAcrossAPlainDimension) {
    ParquetMetadata metadata;
    metadata.dimensions = {
        {"year", 2, "", TimeFrequency::Yearly},
        {"scenario", 2, "", {}},
        {"day", 366, "", TimeFrequency::Daily},
    };
    metadata.labels = {{"value", "", ""}};
    metadata.initial_datetime = sys_days{2023y / June / 15};  // 2023 has 365 days, 2024 has 366
    {
        auto file = ParquetFile::open_file(path, 'w', metadata);
        expect_error([&] { file.write({1.0}, {{"year", 1}, {"scenario", 1}, {"day", 366}}); }, "does not exist");
        file.write({366.0}, {{"year", 2}, {"scenario", 2}, {"day", 366}});
    }
    const auto table = read_with_arrow();
    ASSERT_EQ(table->num_rows(), 2 * 2 * 366);
    const auto year = std::static_pointer_cast<arrow::TimestampArray>(table->column(0)->chunk(0));
    const auto day = std::static_pointer_cast<arrow::TimestampArray>(table->column(2)->chunk(0));
    const auto value = std::static_pointer_cast<arrow::DoubleArray>(table->column(3)->chunk(0));
    EXPECT_EQ(day->null_count(), 2);  // day 366 of 2023, in both scenarios
    EXPECT_EQ(year->Value(0), micros(2023y / January / 1));
    EXPECT_EQ(day->Value(0), micros(2023y / January / 1));       // before initial_datetime: an ordinary row
    EXPECT_EQ(day->Value(366 + 59), micros(2023y / March / 1));  // scenario 2, day 60
    EXPECT_TRUE(day->IsNull(365));
    EXPECT_EQ(year->Value(2 * 366), micros(2024y / January / 1));
    EXPECT_EQ(day->Value(2 * 366 + 59), micros(2024y / February / 29));
    EXPECT_EQ(day->Value(4 * 366 - 1), micros(2024y / December / 31));
    EXPECT_EQ(value->Value(4 * 366 - 1), 366.0);
    EXPECT_EQ(value->null_count(), 4 * 366 - 1);
}

TEST_F(ParquetFileTest, WeeksStartOnTheInitialDay) {
    ParquetMetadata metadata;
    metadata.dimensions = {{"week", 2, "", TimeFrequency::Weekly}, {"day", 7, "", TimeFrequency::Daily}};
    metadata.labels = {{"value", "", ""}};
    metadata.initial_datetime = sys_days{2025y / December / 30};  // a Tuesday; week 2 crosses into 2026
    ParquetFile::open_file(path, 'w', metadata).close();
    const auto table = read_with_arrow();
    const auto week = std::static_pointer_cast<arrow::TimestampArray>(table->column(0)->chunk(0));
    const auto day = std::static_pointer_cast<arrow::TimestampArray>(table->column(1)->chunk(0));
    EXPECT_EQ(day->null_count(), 0);
    EXPECT_EQ(week->Value(7), micros(2026y / January / 6));
    EXPECT_EQ(day->Value(2), micros(2026y / January / 1));
    EXPECT_EQ(day->Value(13), micros(2026y / January / 12));
}

// ============================================================================
// What a generic reader sees
// ============================================================================

TEST_F(ParquetFileTest, ArrowReadsASelfDescribingFile) {
    {
        auto file = ParquetFile::open_file(path, 'w', simple_metadata());
        file.write({1.5, 2.5}, {{"scenario", 1}, {"block", 1}});
        file.write({NaN, 3.5}, {{"scenario", 3}, {"block", 2}});
    }
    std::unique_ptr<parquet::arrow::FileReader> reader;
    const auto table = read_with_arrow(&reader);
    const auto& schema = *table->schema();

    // Columns: the dimensions, then the labels
    EXPECT_EQ(schema.field_names(), (std::vector<std::string>{"scenario", "block", "plant_a", "plant_b"}));
    EXPECT_TRUE(schema.field(0)->type()->Equals(arrow::int32()));
    EXPECT_FALSE(schema.field(0)->nullable());
    EXPECT_TRUE(schema.field(2)->type()->Equals(arrow::float64()));
    EXPECT_TRUE(schema.field(2)->nullable());

    // Field metadata
    EXPECT_EQ(schema.field(0)->metadata()->Get("role").ValueOrDie(), "dimension");
    EXPECT_EQ(schema.field(0)->metadata()->Get("description").ValueOrDie(), "Inflow scenario");
    EXPECT_FALSE(schema.field(1)->metadata()->Contains("description"));
    EXPECT_EQ(schema.field(2)->metadata()->Get("role").ValueOrDie(), "value");
    EXPECT_EQ(schema.field(2)->metadata()->Get("unit").ValueOrDie(), "MW");
    EXPECT_EQ(schema.field(2)->metadata()->Get("description").ValueOrDie(), "Run-of-river plant");
    EXPECT_EQ(schema.field(3)->metadata()->Get("unit").ValueOrDie(), "GWh");

    // Footer key-values
    const auto footer = reader->parquet_reader()->metadata();
    const auto& key_values = *footer->key_value_metadata();
    EXPECT_EQ(key_values.Get("description").ValueOrDie(), "Generation by plant");
    EXPECT_THAT(key_values.Get("layout").ValueOrDie(), HasSubstr("One row per cell"));
    const auto json = key_values.Get("quiver").ValueOrDie();
    EXPECT_THAT(json, HasSubstr("\"format\": \"quiver parquet file\""));
    EXPECT_THAT(json, HasSubstr("\"name\": \"scenario\""));
    EXPECT_THAT(json, HasSubstr("\"size\": 3"));
    EXPECT_THAT(json, HasSubstr("\"unit\": \"GWh\""));
    EXPECT_TRUE(key_values.Contains("ARROW:schema"));
    EXPECT_THAT(footer->created_by(), testing::StartsWith("quiver "));

    // Values: 1-based indices, sorted, dense
    ASSERT_EQ(table->num_rows(), 6);
    const auto scenario = std::static_pointer_cast<arrow::Int32Array>(table->column(0)->chunk(0));
    const auto block = std::static_pointer_cast<arrow::Int32Array>(table->column(1)->chunk(0));
    const auto plant_a = std::static_pointer_cast<arrow::DoubleArray>(table->column(2)->chunk(0));
    const auto plant_b = std::static_pointer_cast<arrow::DoubleArray>(table->column(3)->chunk(0));
    for (int row = 0; row < 6; ++row) {
        EXPECT_EQ(scenario->Value(row), row / 2 + 1);
        EXPECT_EQ(block->Value(row), row % 2 + 1);
    }
    EXPECT_EQ(plant_a->Value(0), 1.5);
    EXPECT_EQ(plant_b->Value(0), 2.5);
    EXPECT_EQ(plant_a->null_count(), 5);
    EXPECT_TRUE(plant_a->IsNull(5));
    EXPECT_EQ(plant_b->Value(5), 3.5);
    EXPECT_EQ(plant_b->null_count(), 4);

    // The format features
    EXPECT_EQ(footer->version(), parquet::ParquetVersion::PARQUET_2_6);
    const auto group = footer->RowGroup(0);
    EXPECT_EQ(group->sorting_columns(), (std::vector<parquet::SortingColumn>{{0, false, false}, {1, false, false}}));
    for (int column = 0; column < 4; ++column) {
        const auto chunk = group->ColumnChunk(column);
        EXPECT_EQ(chunk->compression(), parquet::Compression::ZSTD);
        EXPECT_TRUE(chunk->is_stats_set());
        EXPECT_TRUE(chunk->GetColumnIndexLocation().has_value());
        EXPECT_TRUE(chunk->GetOffsetIndexLocation().has_value());
        EXPECT_THAT(
            chunk->encodings(),
            testing::Contains(column < 2 ? parquet::Encoding::DELTA_BINARY_PACKED : parquet::Encoding::PLAIN)
        );
    }
    EXPECT_EQ(group->ColumnChunk(2)->statistics()->null_count(), 5);
    // A V2 data page; reading it with verification on checks its CRC
    parquet::ReaderProperties properties;
    properties.set_page_checksum_verification(true);
    const auto checked = parquet::ParquetFileReader::OpenFile(path + ".parquet", false, properties);
    const auto page = checked->RowGroup(0)->GetColumnPageReader(2)->NextPage();
    EXPECT_EQ(page->type(), parquet::PageType::DATA_PAGE_V2);
}

// ============================================================================
// Errors
// ============================================================================

TEST_F(ParquetFileTest, WritesMustComeInIncreasingOrder) {
    auto file = ParquetFile::open_file(path, 'w', simple_metadata());
    file.write({1.0, 2.0}, {{"scenario", 2}, {"block", 1}});
    const std::string message = "Cannot write: cells must be written in increasing order";
    expect_error([&] { file.write({1.0, 2.0}, {{"scenario", 2}, {"block", 1}}); }, message);  // the same cell
    expect_error([&] { file.write({1.0, 2.0}, {{"scenario", 1}, {"block", 2}}); }, message);  // a skipped one
    file.write({3.0, 4.0}, {{"scenario", 2}, {"block", 2}});
    file.close();

    auto read = ParquetFile::open_file(path, 'r');
    EXPECT_EQ(read.read({{"scenario", 2}, {"block", 1}}), (std::vector<double>{1.0, 2.0}));
    EXPECT_EQ(read.read({{"scenario", 2}, {"block", 2}}), (std::vector<double>{3.0, 4.0}));
}

TEST_F(ParquetFileTest, RejectsBadDimsDataAndMode) {
    auto file = ParquetFile::open_file(path, 'w', simple_metadata());
    expect_error([&] { file.write({1.0, 2.0}, {{"scenario", 1}}); }, "Cannot write: expected 2 dimensions, got 1");
    expect_error(
        [&] { file.write({1.0, 2.0}, {{"scenario", 1}, {"blok", 1}}); },
        "Cannot write: missing dimension 'block'"
    );
    expect_error(
        [&] { file.write({1.0, 2.0}, {{"scenario", 4}, {"block", 1}}); },
        "Cannot write: dimension 'scenario' value 4 is out of bounds [1, 3]"
    );
    expect_error(
        [&] { file.write({1.0, 2.0}, {{"scenario", 1}, {"block", 0}}); },
        "Cannot write: dimension 'block' value 0 is out of bounds [1, 2]"
    );
    expect_error(
        [&] { file.write({1.0}, {{"scenario", 1}, {"block", 1}}); },
        "Cannot write: data has 1 values, the file has 2 labels"
    );
    expect_error(
        [&] { file.read({{"scenario", 1}, {"block", 1}}); },
        "Cannot read: '" + path + ".parquet' is open in mode 'w'"
    );
    file.close();
    expect_error([&] { file.write({1.0, 2.0}, {{"scenario", 1}, {"block", 1}}); }, "is closed");

    auto read = ParquetFile::open_file(path, 'r');
    expect_error(
        [&] { read.write({1.0, 2.0}, {{"scenario", 1}, {"block", 1}}); },
        "Cannot write: '" + path + ".parquet' is open in mode 'r'"
    );
    expect_error([&] { read.read({{"scenario", 9}, {"block", 1}}); }, "Cannot read: dimension 'scenario' value 9");
}

TEST_F(ParquetFileTest, OpenValidatesItsArguments) {
    expect_error([&] { ParquetFile::open_file(path, 'w'); }, "Cannot open_file: metadata is required");
    expect_error([&] { ParquetFile::open_file(path, 'a', simple_metadata()); }, "Cannot open_file: invalid mode 'a'");
    expect_error(
        [&] { ParquetFile::open_file(path, 'r', simple_metadata()); },
        "Cannot open_file: metadata is read from"
    );

    const auto rejects = [&](auto&& change, const std::string& message) {
        auto metadata = nested_metadata();
        change(metadata);
        expect_error([&] { ParquetFile::open_file(path, 'w', metadata); }, "Cannot open_file: " + message);
    };
    rejects([](auto& m) { m.dimensions[0].name = ""; }, "a dimension has an empty name");
    rejects([](auto& m) { m.labels[0].name = ""; }, "a label has an empty name");
    rejects([](auto& m) { m.dimensions[2].name = "MONTH"; }, "the name 'MONTH' is used more than once");
    rejects([](auto& m) { m.labels[0].name = "Scenario"; }, "the name 'Scenario' is used more than once");
    rejects([](auto& m) { m.labels.push_back({"PRICE", "", ""}); }, "the name 'PRICE' is used more than once");
    rejects([](auto& m) { m.dimensions[0].size = 0; }, "dimension 'scenario' has size 0");
    rejects([](auto& m) { m.labels.clear(); }, "at least one label is required");
    rejects([](auto& m) { m.initial_datetime.reset(); }, "initial_datetime is required");
    rejects([](auto& m) { m.dimensions[2].size = 32; }, "invalid time dimensions: ");
    rejects([](auto& m) { std::swap(m.dimensions[1], m.dimensions[2]); }, "invalid time dimensions: ");
    rejects(
        [](auto& m) { *m.initial_datetime += milliseconds{500}; },
        "initial_datetime must be a whole second in the years 0001 to 9999"
    );
    rejects([](auto& m) { m.labels[0].unit = "A\xE7\xE3o"; }, "a name, unit or description is not valid UTF-8");
    // 2^31 x 2^31 x 2^31 cells do not fit in an int64
    rejects(
        [](auto& m) {
            m.dimensions = {{"a", 2147483647, "", {}}, {"b", 2147483647, "", {}}, {"c", 2147483647, "", {}}};
        },
        "the dimensions hold more cells than a file can have"
    );
    EXPECT_FALSE(fs::exists(path + ".parquet"));  // rejected before the file is created
}

TEST_F(ParquetFileTest, RefusesFilesItDidNotWrite) {
    const std::string full_path = path + ".parquet";
    expect_error([&] { ParquetFile::open_file(path, 'r'); }, "Failed to open_file: '" + full_path + "'");

    std::ofstream(full_path, std::ios::binary) << "this is not a parquet file at all";
    expect_error(
        [&] { ParquetFile::open_file(path, 'r'); },
        "Cannot open_file: '" + full_path + "' is not a Quiver Parquet file: it is not a valid Parquet file"
    );

    // A valid Parquet file from another writer
    const auto schema = arrow::schema({arrow::field("x", arrow::int32())});
    arrow::Int32Builder builder;
    ASSERT_TRUE(builder.AppendValues({1, 2, 3}).ok());
    const auto table = arrow::Table::Make(schema, {builder.Finish().ValueOrDie()});
    auto sink = arrow::io::FileOutputStream::Open(full_path).ValueOrDie();
    ASSERT_TRUE(parquet::arrow::WriteTable(*table, arrow::default_memory_pool(), sink).ok());
    ASSERT_TRUE(sink->Close().ok());
    expect_error(
        [&] { ParquetFile::open_file(path, 'r'); },
        "Cannot open_file: '" + full_path + "' is not a Quiver Parquet file: it was not written by ParquetFile"
    );
}

// A file that claims to be ParquetFile's (created_by and the 'quiver' key) and is not what its metadata says
TEST_F(ParquetFileTest, RefusesAFileThatDoesNotMatchItsMetadata) {
    const std::string full_path = path + ".parquet";
    ParquetFile::open_file(path, 'w', simple_metadata()).close();
    std::unique_ptr<parquet::arrow::FileReader> reader;
    const auto table = read_with_arrow(&reader);
    const std::string json = reader->parquet_reader()->metadata()->key_value_metadata()->Get("quiver").ValueOrDie();
    reader.reset();

    const auto forge = [&](const std::shared_ptr<arrow::Table>& forged, const std::string& quiver_json) {
        const auto with_key = forged->ReplaceSchemaMetadata(arrow::key_value_metadata({"quiver"}, {quiver_json}));
        auto sink = arrow::io::FileOutputStream::Open(full_path).ValueOrDie();
        const auto properties = parquet::WriterProperties::Builder().created_by("quiver 0.0.0")->build();
        // Arrow writes the schema's key-values only along with its own schema
        const auto arrow_properties = parquet::ArrowWriterProperties::Builder().store_schema()->build();
        const auto pool = arrow::default_memory_pool();
        ASSERT_TRUE(parquet::arrow::WriteTable(*with_key, pool, sink, 1 << 20, properties, arrow_properties).ok());
        ASSERT_TRUE(sink->Close().ok());
    };
    const std::string not_quiver = "Cannot open_file: '" + full_path + "' is not a Quiver Parquet file: ";
    const std::string mismatch = not_quiver + "its rows and columns are not the ones its metadata describes";
    const auto open = [&] { ParquetFile::open_file(path, 'r'); };

    forge(table, json);
    EXPECT_NO_THROW(open());  // the forgery itself is sound: only what each case changes is refused

    forge(table, "{ not json");
    expect_error(open, not_quiver + "its 'quiver' metadata is invalid: ");
    std::string fractional = json;
    fractional.replace(fractional.find("\"size\": 3"), 9, "\"size\": 3.9");
    forge(table, fractional);
    expect_error(open, not_quiver + "its 'quiver' metadata is invalid: a dimension size is not an integer");

    forge(table->RenameColumns({"scenario", "block", "plant_a", "other"}).ValueOrDie(), json);
    expect_error(open, mismatch);
    arrow::StringBuilder strings;
    ASSERT_TRUE(strings.AppendValues(std::vector<std::string>(6, "x")).ok());
    const auto text = std::make_shared<arrow::ChunkedArray>(strings.Finish().ValueOrDie());
    forge(table->SetColumn(3, arrow::field("plant_b", arrow::utf8()), text).ValueOrDie(), json);
    expect_error(open, mismatch);  // read() would decode it as doubles
    forge(table->Slice(0, 5), json);
    expect_error(open, mismatch);

    // Half of a file this class wrote
    ParquetFile::open_file(path, 'w', simple_metadata()).close();
    fs::resize_file(full_path, fs::file_size(full_path) / 2);
    expect_error(open, not_quiver + "it is not a valid Parquet file");
}

TEST_F(ParquetFileTest, MoveAssignmentClosesTheFileItReplaces) {
    auto file = ParquetFile::open_file(path, 'w', simple_metadata());
    file.write({1.0, 2.0}, {{"scenario", 1}, {"block", 1}});
    const std::string other = path + "_other";
    file = ParquetFile::open_file(other, 'w', simple_metadata());  // completes the first file
    EXPECT_EQ(ParquetFile::open_file(path, 'r').read({{"scenario", 1}, {"block", 1}}), (std::vector<double>{1.0, 2.0}));
    file.close();
    fs::remove(other + ".parquet");
}
