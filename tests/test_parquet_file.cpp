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

int64_t micros(sys_days day, int64_t hour = 0) {
    return duration_cast<microseconds>((day + hours{hour}).time_since_epoch()).count();
}

int64_t days_in(year_month month) {
    return static_cast<unsigned>((month / last).day());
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

    // A column as one array, whatever the row groups
    template <typename ArrayType>
    static std::shared_ptr<ArrayType> column(const std::shared_ptr<arrow::Table>& table, const std::string& name) {
        return std::static_pointer_cast<ArrayType>(
            arrow::Concatenate(table->GetColumnByName(name)->chunks()).ValueOrDie()
        );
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
// Time dimensions: one `datetime` column, and a row only for a calendar cell that exists
// ============================================================================

TEST_F(ParquetFileTest, ASingleTimeDimensionIsTheDatetimeColumn) {
    ParquetMetadata metadata;
    metadata.dimensions = {{"stage", 14, "Monthly stage", TimeFrequency::Monthly}};
    metadata.labels = {{"inflow", "m3/s", ""}};
    metadata.initial_datetime = sys_days{2023y / December / 20} + hours{13};  // mid-month: a period starts on the 1st
    {
        auto file = ParquetFile::open_file(path, 'w', metadata);
        for (int64_t stage = 1; stage <= 14; ++stage) {
            file.write({static_cast<double>(stage)}, {{"stage", stage}});
        }
    }
    std::unique_ptr<parquet::arrow::FileReader> reader;
    const auto table = read_with_arrow(&reader);
    EXPECT_EQ(table->schema()->field_names(), (std::vector<std::string>{"datetime", "inflow"}));
    const auto field = table->schema()->field(0);
    EXPECT_TRUE(field->type()->Equals(arrow::timestamp(arrow::TimeUnit::MICRO)));  // no time zone
    EXPECT_FALSE(field->nullable());
    EXPECT_EQ(field->metadata()->Get("role").ValueOrDie(), "time");
    EXPECT_EQ(field->metadata()->Get("frequency").ValueOrDie(), "monthly");
    EXPECT_EQ(
        field->metadata()->Get("description").ValueOrDie(),
        "The start of the row's monthly period. It combines the time dimensions, outermost first: stage (monthly): "
        "Monthly stage"
    );
    ASSERT_EQ(table->num_rows(), 14);
    const auto datetime = column<arrow::TimestampArray>(table, "datetime");
    EXPECT_EQ(datetime->Value(0), micros(2023y / December / 1));
    EXPECT_EQ(datetime->Value(1), micros(2024y / January / 1));
    EXPECT_EQ(datetime->Value(3), micros(2024y / March / 1));
    EXPECT_EQ(datetime->Value(13), micros(2025y / January / 1));
    // The 'quiver' key still lists the dimension, and says where it is
    const auto json = reader->parquet_reader()->metadata()->key_value_metadata()->Get("quiver").ValueOrDie();
    EXPECT_THAT(json, HasSubstr("\"time_column\": \"datetime\""));
    EXPECT_THAT(json, HasSubstr("\"name\": \"stage\""));
    EXPECT_THAT(json, HasSubstr("\"column\": \"datetime\""));
    const auto layout = reader->parquet_reader()->metadata()->key_value_metadata()->Get("layout").ValueOrDie();
    EXPECT_THAT(layout, HasSubstr("together they are the one column 'datetime'"));
    EXPECT_THAT(layout, testing::Not(HasSubstr("not sorted by 'datetime'")));
    EXPECT_THAT(json, HasSubstr("\"frequency\": \"monthly\""));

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
    EXPECT_EQ(file.read({{"scenario", 2}, {"month", 3}, {"day", 1}}), std::vector<double>{1.0});
    EXPECT_TRUE(std::isnan(file.read({{"scenario", 1}, {"month", 1}, {"day", 1}})[0]));  // before initial_datetime
    EXPECT_TRUE(std::isnan(file.read({{"scenario", 2}, {"month", 3}, {"day", 30}})[0]));
    expect_error(
        [&] { file.read({{"scenario", 1}, {"month", 1}, {"day", 31}}); },
        "Cannot read: dimension 'day' value 31 names a calendar cell that does not exist"
    );

    // 2 x (29 + 31 + 30) rows, not 2 x 3 x 31: a cell that does not exist is not a row
    const auto table = read_with_arrow();
    EXPECT_EQ(table->schema()->field_names(), (std::vector<std::string>{"scenario", "datetime", "price"}));
    ASSERT_EQ(table->num_rows(), 180);
    EXPECT_FALSE(table->schema()->field(1)->nullable());
    EXPECT_EQ(table->schema()->field(1)->metadata()->Get("frequency").ValueOrDie(), "daily");
    const auto scenario = column<arrow::Int32Array>(table, "scenario");
    const auto datetime = column<arrow::TimestampArray>(table, "datetime");
    const auto price = column<arrow::DoubleArray>(table, "price");
    EXPECT_EQ(datetime->null_count(), 0);
    for (int row = 0; row < 180; ++row) {
        EXPECT_EQ(scenario->Value(row), row / 90 + 1);
        // Consecutive days from February 1: before initial_datetime (the 10th) the rows are ordinary
        EXPECT_EQ(datetime->Value(row), micros(sys_days{2024y / February / 1} + days{row % 90}));
    }
    EXPECT_EQ(price->null_count(), 177);
    EXPECT_EQ(price->Value(28), 29.0);       // February 29
    EXPECT_EQ(price->Value(29 + 30), 31.0);  // March 31
    EXPECT_EQ(price->Value(90 + 60), 1.0);   // April 1, scenario 2
}

// Hours of the month: a short month has fewer rows, and what follows it is where its cell says
TEST_F(ParquetFileTest, HoursInsideMonthsAcrossFebruary) {
    ParquetMetadata metadata;
    metadata.dimensions = {{"stage", 3, "", TimeFrequency::Monthly}, {"hour", 744, "", TimeFrequency::Hourly}};
    metadata.labels = {{"load", "MW", ""}, {"price", "", ""}};
    metadata.initial_datetime = sys_days{2025y / January / 1};
    const int64_t month_hours[] = {744, 672, 744};
    {
        auto file = ParquetFile::open_file(path, 'w', metadata);
        for (int64_t stage = 1; stage <= 3; ++stage) {
            for (int64_t hour = 1; hour <= month_hours[stage - 1]; ++hour) {
                file.write({stage * 1000.0 + hour, -1.0 * hour}, {{"stage", stage}, {"hour", hour}});
            }
            if (stage == 2) {
                expect_error(
                    [&] { file.write({0.0, 0.0}, {{"stage", 2}, {"hour", 673}}); },
                    "Cannot write: dimension 'hour' value 673 names a calendar cell that does not exist"
                );
            }
        }
    }
    auto file = ParquetFile::open_file(path, 'r');
    for (int64_t stage = 3; stage >= 1; --stage) {
        for (int64_t hour = 1; hour <= month_hours[stage - 1]; ++hour) {
            ASSERT_EQ(
                file.read({{"stage", stage}, {"hour", hour}}),
                (std::vector<double>{stage * 1000.0 + hour, -1.0 * hour})
            );
        }
    }
    expect_error(
        [&] { file.read({{"stage", 2}, {"hour", 744}}); },
        "Cannot read: dimension 'hour' value 744 names a calendar cell that does not exist"
    );

    const auto table = read_with_arrow();
    ASSERT_EQ(table->num_rows(), 744 + 672 + 744);
    const auto datetime = column<arrow::TimestampArray>(table, "datetime");
    const auto load = column<arrow::DoubleArray>(table, "load");
    EXPECT_EQ(datetime->null_count(), 0);
    EXPECT_EQ(load->null_count(), 0);
    int64_t row = 0;
    for (int64_t stage = 1; stage <= 3; ++stage) {
        for (int64_t hour = 1; hour <= month_hours[stage - 1]; ++hour, ++row) {
            // No gap in February: the hours of the quarter, one after the other
            ASSERT_EQ(datetime->Value(row), micros(2025y / January / 1, row));
            ASSERT_EQ(load->Value(row), stage * 1000.0 + hour);
        }
    }
    EXPECT_EQ(datetime->Value(744 + 672), micros(2025y / March / 1));
}

TEST_F(ParquetFileTest, HoursInDaysInMonthsInYears) {
    ParquetMetadata metadata;
    metadata.dimensions = {
        {"year", 2, "", TimeFrequency::Yearly},
        {"month", 12, "", TimeFrequency::Monthly},
        {"day", 31, "", TimeFrequency::Daily},
        {"hour", 24, "", TimeFrequency::Hourly},
    };
    metadata.labels = {{"value", "", ""}};
    metadata.initial_datetime = sys_days{2023y / June / 15};  // 2023 has 365 days, 2024 has 366
    const auto value_of = [](int64_t y, int64_t m, int64_t d, int64_t h) {
        return static_cast<double>(((y * 100 + m) * 100 + d) * 100 + h);
    };
    {
        auto file = ParquetFile::open_file(path, 'w', metadata);
        for (int64_t y = 1; y <= 2; ++y) {
            for (int64_t m = 1; m <= 12; ++m) {
                const int64_t n_days = days_in(year{static_cast<int>(2022 + y)} / month{static_cast<unsigned>(m)});
                for (int64_t d = 1; d <= n_days; ++d) {
                    for (int64_t h = 1; h <= 24; ++h) {
                        file.write({value_of(y, m, d, h)}, {{"year", y}, {"month", m}, {"day", d}, {"hour", h}});
                    }
                }
            }
        }
    }
    auto file = ParquetFile::open_file(path, 'r');
    EXPECT_EQ(
        file.read({{"year", 1}, {"month", 1}, {"day", 1}, {"hour", 1}}),
        std::vector<double>{value_of(1, 1, 1, 1)}
    );
    EXPECT_EQ(
        file.read({{"year", 1}, {"month", 3}, {"day", 1}, {"hour", 1}}),
        std::vector<double>{value_of(1, 3, 1, 1)}
    );
    EXPECT_EQ(
        file.read({{"year", 2}, {"month", 2}, {"day", 29}, {"hour", 24}}),
        std::vector<double>{value_of(2, 2, 29, 24)}
    );
    EXPECT_EQ(
        file.read({{"year", 2}, {"month", 12}, {"day", 31}, {"hour", 24}}),
        std::vector<double>{value_of(2, 12, 31, 24)}
    );
    expect_error(
        [&] { file.read({{"year", 1}, {"month", 2}, {"day", 29}, {"hour", 1}}); },
        "Cannot read: dimension 'day' value 29 names a calendar cell that does not exist"
    );
    expect_error(
        [&] { file.read({{"year", 2}, {"month", 4}, {"day", 31}, {"hour", 5}}); },
        "Cannot read: dimension 'day' value 31 names a calendar cell that does not exist"
    );

    const auto table = read_with_arrow();
    EXPECT_EQ(table->schema()->field_names(), (std::vector<std::string>{"datetime", "value"}));
    EXPECT_EQ(table->schema()->field(0)->metadata()->Get("frequency").ValueOrDie(), "hourly");
    ASSERT_EQ(table->num_rows(), (365 + 366) * 24);
    const auto datetime = column<arrow::TimestampArray>(table, "datetime");
    const auto value = column<arrow::DoubleArray>(table, "value");
    EXPECT_EQ(value->null_count(), 0);
    for (int64_t row = 0; row < table->num_rows(); ++row) {
        ASSERT_EQ(datetime->Value(row), micros(2023y / January / 1, row));  // every hour of the two years, once
        const year_month_day date{sys_days{2023y / January / 1} + days{row / 24}};
        const int64_t y = static_cast<int>(date.year()) - 2022;
        ASSERT_EQ(
            value->Value(row),
            value_of(y, static_cast<unsigned>(date.month()), static_cast<unsigned>(date.day()), row % 24 + 1)
        );
    }
}

TEST_F(ParquetFileTest, WeeksStartOnTheInitialDay) {
    ParquetMetadata metadata;
    metadata.dimensions = {{"week", 2, "", TimeFrequency::Weekly}, {"hour", 168, "", TimeFrequency::Hourly}};
    metadata.labels = {{"value", "", ""}};
    metadata.initial_datetime = sys_days{2025y / December / 30} + hours{9};  // a Tuesday; week 2 crosses into 2026
    {
        auto file = ParquetFile::open_file(path, 'w', metadata);
        file.write({1.0}, {{"week", 1}, {"hour", 168}});
        file.write({2.0}, {{"week", 2}, {"hour", 1}});
    }
    auto file = ParquetFile::open_file(path, 'r');
    EXPECT_EQ(file.read({{"week", 2}, {"hour", 1}}), std::vector<double>{2.0});
    const auto table = read_with_arrow();
    ASSERT_EQ(table->num_rows(), 336);
    const auto datetime = column<arrow::TimestampArray>(table, "datetime");
    const auto value = column<arrow::DoubleArray>(table, "value");
    for (int64_t row = 0; row < 336; ++row) {
        ASSERT_EQ(datetime->Value(row), micros(2025y / December / 30, row));  // from midnight of the initial day
    }
    EXPECT_EQ(value->Value(167), 1.0);
    EXPECT_EQ(value->Value(168), 2.0);  // January 6, 2026
    EXPECT_EQ(value->null_count(), 334);
}

// stage x scenario x hour: the rows follow the declared order, so `datetime` restarts for each scenario and the
// file is sorted only by what comes before it
TEST_F(ParquetFileTest, APlainDimensionBetweenTwoTimeDimensions) {
    ParquetMetadata metadata;
    metadata.dimensions = {
        {"area", 2, "", {}},
        {"stage", 2, "", TimeFrequency::Monthly},
        {"scenario", 2, "", {}},
        {"hour", 744, "", TimeFrequency::Hourly},
    };
    metadata.labels = {{"load", "MW", ""}};
    metadata.initial_datetime = sys_days{2025y / January / 1};
    const int64_t month_hours[] = {744, 672};
    const auto value_of = [](int64_t area, int64_t stage, int64_t scenario, int64_t hour) {
        return static_cast<double>(((area * 10 + stage) * 10 + scenario) * 1000 + hour);
    };
    const auto each_cell = [&](auto&& visit) {
        for (int64_t area = 1; area <= 2; ++area) {
            for (int64_t stage = 1; stage <= 2; ++stage) {
                for (int64_t scenario = 1; scenario <= 2; ++scenario) {
                    for (int64_t hour = 1; hour <= month_hours[stage - 1]; ++hour) {
                        visit(area, stage, scenario, hour);
                    }
                }
            }
        }
    };
    {
        auto file = ParquetFile::open_file(path, 'w', metadata);
        each_cell([&](int64_t area, int64_t stage, int64_t scenario, int64_t hour) {
            file.write(
                {value_of(area, stage, scenario, hour)},
                {{"area", area}, {"stage", stage}, {"scenario", scenario}, {"hour", hour}}
            );
        });
        expect_error(
            [&] { file.write({0.0}, {{"area", 2}, {"stage", 2}, {"scenario", 2}, {"hour", 673}}); },
            "Cannot write: dimension 'hour' value 673 names a calendar cell that does not exist"
        );
    }
    auto file = ParquetFile::open_file(path, 'r');
    each_cell([&](int64_t area, int64_t stage, int64_t scenario, int64_t hour) {
        ASSERT_EQ(
            file.read({{"area", area}, {"stage", stage}, {"scenario", scenario}, {"hour", hour}}),
            std::vector<double>{value_of(area, stage, scenario, hour)}
        );
    });

    std::unique_ptr<parquet::arrow::FileReader> reader;
    const auto table = read_with_arrow(&reader);
    // `datetime` stands where the first time dimension is declared
    EXPECT_EQ(table->schema()->field_names(), (std::vector<std::string>{"area", "datetime", "scenario", "load"}));
    ASSERT_EQ(table->num_rows(), 2 * 2 * (744 + 672));
    const auto area_column = column<arrow::Int32Array>(table, "area");
    const auto datetime = column<arrow::TimestampArray>(table, "datetime");
    const auto scenario_column = column<arrow::Int32Array>(table, "scenario");
    const auto load = column<arrow::DoubleArray>(table, "load");
    int64_t row = 0;
    each_cell([&](int64_t area, int64_t stage, int64_t scenario, int64_t hour) {
        ASSERT_EQ(area_column->Value(row), area);
        ASSERT_EQ(scenario_column->Value(row), scenario);
        ASSERT_EQ(datetime->Value(row), micros(2025y / January / 1, (stage - 1) * 744 + hour - 1));
        ASSERT_EQ(load->Value(row), value_of(area, stage, scenario, hour));
        ++row;
    });
    // Sorted by area only: within an area, `datetime` goes back to the start of the month for scenario 2
    EXPECT_LT(datetime->Value(744), datetime->Value(743));
    const auto group = reader->parquet_reader()->metadata()->RowGroup(0);
    EXPECT_EQ(group->sorting_columns(), (std::vector<parquet::SortingColumn>{{0, false, false}}));
    // and the file says so itself
    const auto layout = reader->parquet_reader()->metadata()->key_value_metadata()->Get("layout").ValueOrDie();
    EXPECT_THAT(layout, HasSubstr("the rows are not sorted by 'datetime'"));
}

// A nested time dimension may be declared below what its parent's period holds: the period stops at the size
TEST_F(ParquetFileTest, ANestedTimeDimensionSmallerThanItsPeriod) {
    ParquetMetadata metadata;
    metadata.dimensions = {{"month", 2, "", TimeFrequency::Monthly}, {"day", 28, "", TimeFrequency::Daily}};
    metadata.labels = {{"price", "", ""}};
    metadata.initial_datetime = sys_days{2025y / January / 1};
    {
        auto file = ParquetFile::open_file(path, 'w', metadata);
        file.write({1.0}, {{"month", 1}, {"day", 28}});
        file.write({2.0}, {{"month", 2}, {"day", 1}});
    }
    const auto table = read_with_arrow();
    ASSERT_EQ(table->num_rows(), 56);  // January 29 to 31 have no row
    const auto datetime = column<arrow::TimestampArray>(table, "datetime");
    EXPECT_EQ(datetime->Value(27), micros(2025y / January / 28));
    EXPECT_EQ(datetime->Value(28), micros(2025y / February / 1));
    auto file = ParquetFile::open_file(path, 'r');
    EXPECT_EQ(file.read({{"month", 1}, {"day", 28}}), std::vector<double>{1.0});
    EXPECT_EQ(file.read({{"month", 2}, {"day", 1}}), std::vector<double>{2.0});
}

TEST_F(ParquetFileTest, PlainDimensionsBeforeAndAfterTheTimeDimensions) {
    ParquetMetadata metadata;
    metadata.dimensions = {
        {"scenario", 2, "", {}},
        {"month", 2, "", TimeFrequency::Monthly},
        {"day", 31, "", TimeFrequency::Daily},
        {"block", 3, "", {}},
    };
    metadata.labels = {{"price", "", ""}};
    metadata.initial_datetime = sys_days{2025y / January / 1};
    const int64_t month_days[] = {31, 28};
    const auto value_of = [](int64_t scenario, int64_t month, int64_t day, int64_t block) {
        return static_cast<double>(((scenario * 10 + month) * 100 + day) * 10 + block);
    };
    const auto each_cell = [&](auto&& visit) {
        for (int64_t scenario = 1; scenario <= 2; ++scenario) {
            for (int64_t month = 1; month <= 2; ++month) {
                for (int64_t day = 1; day <= month_days[month - 1]; ++day) {
                    for (int64_t block = 1; block <= 3; ++block) {
                        visit(scenario, month, day, block);
                    }
                }
            }
        }
    };
    {
        auto file = ParquetFile::open_file(path, 'w', metadata);
        each_cell([&](int64_t scenario, int64_t month, int64_t day, int64_t block) {
            file.write(
                {value_of(scenario, month, day, block)},
                {{"scenario", scenario}, {"month", month}, {"day", day}, {"block", block}}
            );
        });
    }
    auto file = ParquetFile::open_file(path, 'r');
    each_cell([&](int64_t scenario, int64_t month, int64_t day, int64_t block) {
        ASSERT_EQ(
            file.read({{"scenario", scenario}, {"month", month}, {"day", day}, {"block", block}}),
            std::vector<double>{value_of(scenario, month, day, block)}
        );
    });
    expect_error(
        [&] { file.read({{"scenario", 1}, {"month", 2}, {"day", 29}, {"block", 1}}); },
        "Cannot read: dimension 'day' value 29 names a calendar cell that does not exist"
    );

    std::unique_ptr<parquet::arrow::FileReader> reader;
    const auto table = read_with_arrow(&reader);
    EXPECT_EQ(table->schema()->field_names(), (std::vector<std::string>{"scenario", "datetime", "block", "price"}));
    ASSERT_EQ(table->num_rows(), 2 * (31 + 28) * 3);
    const auto scenario_column = column<arrow::Int32Array>(table, "scenario");
    const auto datetime = column<arrow::TimestampArray>(table, "datetime");
    const auto block_column = column<arrow::Int32Array>(table, "block");
    const auto price = column<arrow::DoubleArray>(table, "price");
    int64_t row = 0;
    each_cell([&](int64_t scenario, int64_t month, int64_t day, int64_t block) {
        ASSERT_EQ(scenario_column->Value(row), scenario);
        ASSERT_EQ(datetime->Value(row), micros(sys_days{2025y / January / 1} + days{(month - 1) * 31 + day - 1}));
        ASSERT_EQ(block_column->Value(row), block);
        ASSERT_EQ(price->Value(row), value_of(scenario, month, day, block));
        ++row;
    });
    // The time dimensions are next to each other, so every dimension column is a sort key
    const auto group = reader->parquet_reader()->metadata()->RowGroup(0);
    EXPECT_EQ(
        group->sorting_columns(),
        (std::vector<parquet::SortingColumn>{{0, false, false}, {1, false, false}, {2, false, false}})
    );
}

TEST_F(ParquetFileTest, SeveralRowGroupsWithATimeDimension) {
    // One label: a row group holds 2^20 rows. 50 scenarios of 30 months of hours are a little more.
    ParquetMetadata metadata;
    metadata.dimensions = {
        {"scenario", 50, "", {}},
        {"stage", 30, "", TimeFrequency::Monthly},
        {"hour", 744, "", TimeFrequency::Hourly},
    };
    metadata.labels = {{"value", "", ""}};
    metadata.initial_datetime = sys_days{2024y / January / 1};
    std::vector<int64_t> stage_start = {0};  // the hours before each stage
    for (int stage = 0; stage < 30; ++stage) {
        stage_start.push_back(stage_start.back() + 24 * days_in(2024y / January + months{stage}));
    }
    const int64_t scenario_rows = stage_start.back();
    const int64_t rows = 50 * scenario_rows;
    ASSERT_GT(rows, int64_t{1} << 20);
    // The last hour of February and of the last stage, in every scenario; everything else stays null
    {
        auto file = ParquetFile::open_file(path, 'w', metadata);
        for (int64_t scenario = 1; scenario <= 50; ++scenario) {
            file.write({scenario + 0.25}, {{"scenario", scenario}, {"stage", 2}, {"hour", 696}});
            file.write({scenario + 0.75}, {{"scenario", scenario}, {"stage", 30}, {"hour", 720}});
        }
    }
    auto file = ParquetFile::open_file(path, 'r');
    for (int64_t scenario = 50; scenario >= 1; --scenario) {
        ASSERT_EQ(
            file.read({{"scenario", scenario}, {"stage", 30}, {"hour", 720}}),
            std::vector<double>{scenario + 0.75}
        );
        ASSERT_EQ(
            file.read({{"scenario", scenario}, {"stage", 2}, {"hour", 696}}),
            std::vector<double>{scenario + 0.25}
        );
        ASSERT_TRUE(std::isnan(file.read({{"scenario", scenario}, {"stage", 3}, {"hour", 1}})[0]));
    }
    expect_error([&] { file.read({{"scenario", 50}, {"stage", 30}, {"hour", 721}}); }, "does not exist");

    std::unique_ptr<parquet::arrow::FileReader> reader;
    const auto table = read_with_arrow(&reader);
    const auto footer = reader->parquet_reader()->metadata();
    EXPECT_EQ(footer->num_rows(), rows);
    ASSERT_EQ(footer->num_row_groups(), 2);
    EXPECT_EQ(footer->RowGroup(0)->num_rows(), int64_t{1} << 20);
    const auto datetime = column<arrow::TimestampArray>(table, "datetime");
    const auto value = column<arrow::DoubleArray>(table, "value");
    EXPECT_EQ(datetime->null_count(), 0);
    EXPECT_EQ(value->null_count(), rows - 100);
    for (int64_t scenario = 1; scenario <= 50; ++scenario) {
        const int64_t first = (scenario - 1) * scenario_rows;
        const int64_t february = first + stage_start[1] + 695;
        EXPECT_EQ(value->Value(february), scenario + 0.25);
        EXPECT_EQ(datetime->Value(february), micros(2024y / February / 29, 23));
        EXPECT_EQ(datetime->Value(february + 1), micros(2024y / March / 1));
        EXPECT_EQ(value->Value(first + scenario_rows - 1), scenario + 0.75);
        EXPECT_EQ(datetime->Value(first + scenario_rows - 1), micros(2026y / June / 30, 23));
    }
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

    // Columns: the dimensions, then the labels. No time dimension, so no `datetime`.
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
    EXPECT_THAT(key_values.Get("layout").ValueOrDie(), testing::Not(HasSubstr("datetime")));  // nor a word about it
    const auto json = key_values.Get("quiver").ValueOrDie();
    EXPECT_THAT(json, HasSubstr("\"format\": \"quiver parquet file\""));
    EXPECT_THAT(json, HasSubstr("\"name\": \"scenario\""));
    EXPECT_THAT(json, HasSubstr("\"size\": 3"));
    EXPECT_THAT(json, HasSubstr("\"column\": \"scenario\""));
    EXPECT_THAT(json, HasSubstr("\"unit\": \"GWh\""));
    EXPECT_THAT(json, testing::Not(HasSubstr("time_column")));  // no time dimension, no `datetime`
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
    // `datetime` is the time column's name, in a file that has one or not
    const std::string reserved = "' is reserved: 'datetime' is the column that holds the time dimensions";
    rejects([](auto& m) { m.dimensions[0].name = "datetime"; }, "the name 'datetime" + reserved);
    rejects([](auto& m) { m.labels[0].name = "DateTime"; }, "the name 'DateTime" + reserved);
    rejects(
        [](auto& m) {
            m = simple_metadata();
            m.labels[1].name = "datetime";
        },
        "the name 'datetime" + reserved
    );
    rejects([](auto& m) { m.dimensions[0].size = 0; }, "dimension 'scenario' has size 0");
    rejects([](auto& m) { m.labels.clear(); }, "at least one label is required");
    rejects([](auto& m) { m.initial_datetime.reset(); }, "initial_datetime is required");
    rejects([](auto& m) { m.dimensions[2].size = 32; }, "invalid time dimensions: ");
    rejects([](auto& m) { std::swap(m.dimensions[1], m.dimensions[2]); }, "invalid time dimensions: ");
    rejects(
        [](auto& m) { *m.initial_datetime += milliseconds{500}; },
        "initial_datetime must be a whole second in the years 1678 to 2261"
    );
    rejects([](auto& m) { m.labels[0].unit = "A\xE7\xE3o"; }, "a name, unit or description is not valid UTF-8");
    // 2^31 x 2^31 x 2^31 cells do not fit in an int64
    rejects(
        [](auto& m) {
            m.dimensions = {{"a", 2147483647, "", {}}, {"b", 2147483647, "", {}}, {"c", 2147483647, "", {}}};
        },
        "the dimensions hold more cells than a file can have"
    );
    // More combinations of the time indices than the table of them may hold
    rejects(
        [](auto& m) { m.dimensions = {{"hour", (int64_t{1} << 27) + 1, "", TimeFrequency::Hourly}}; },
        "the time dimensions hold 134217729 cells; the most a file can have is 134217728"
    );
    // The timestamps stop at the year 2261, the last one a nanosecond clock holds whole. From 2024-02-10T07:00:
    const std::string late = ", which from initial_datetime ends after the year 2261";
    const auto outermost = [](TimeFrequency frequency, int64_t size) {
        return [=](auto& m) { m.dimensions = {{"t", size, "", frequency}}; };
    };
    rejects(outermost(TimeFrequency::Yearly, 239), "dimension 't' has size 239" + late);
    rejects(outermost(TimeFrequency::Monthly, 238 * 12 + 12), "dimension 't' has size 2868" + late);
    const int64_t days_left = (sys_days{2262y / January / 1} - sys_days{2024y / February / 10}).count();
    rejects(outermost(TimeFrequency::Weekly, days_left / 7 + 1), "dimension 't' has size");
    rejects(outermost(TimeFrequency::Daily, days_left + 1), "dimension 't' has size");
    rejects(
        outermost(TimeFrequency::Hourly, days_left * 24 - 6),
        "dimension 't' has size " + std::to_string(days_left * 24 - 6) + late
    );
    EXPECT_FALSE(fs::exists(path + ".parquet"));  // rejected before the file is created
    {
        auto metadata = nested_metadata();
        outermost(TimeFrequency::Yearly, 238)(metadata);  // the last year is 2261
        ParquetFile::open_file(path, 'w', metadata).close();
        const auto datetime = column<arrow::TimestampArray>(read_with_arrow(), "datetime");
        EXPECT_EQ(datetime->Value(237), micros(2261y / January / 1));
        fs::remove(path + ".parquet");
    }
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

    // With time dimensions the row count is the cells that exist: 2 x (29 + 31 + 30), not 2 x 3 x 31
    ParquetFile::open_file(path, 'w', nested_metadata()).close();
    const auto nested = read_with_arrow(&reader);
    const std::string nested_json =
        reader->parquet_reader()->metadata()->key_value_metadata()->Get("quiver").ValueOrDie();
    reader.reset();
    ASSERT_EQ(nested->num_rows(), 180);
    forge(nested, nested_json);
    EXPECT_NO_THROW(open());
    forge(arrow::ConcatenateTables({nested, nested->Slice(0, 6)}).ValueOrDie(), nested_json);  // a row per cell
    expect_error(open, mismatch);
    forge(nested->Slice(0, 179), nested_json);
    expect_error(open, mismatch);
    const auto nullable = arrow::field("datetime", arrow::timestamp(arrow::TimeUnit::MICRO), true);
    forge(nested->SetColumn(1, nullable, nested->column(1)).ValueOrDie(), nested_json);
    expect_error(open, mismatch);  // `datetime` is required
    forge(nested->RenameColumns({"scenario", "day", "price"}).ValueOrDie(), nested_json);
    expect_error(open, mismatch);

    // A few bytes of metadata that declare 2 million hours (228 years) over one row: refused by the row count, before
    // the table of those hours is built (it took seconds and gigabytes)
    auto one_hour = simple_metadata();
    one_hour.dimensions = {{"hour", 1, "", TimeFrequency::Hourly}};
    one_hour.initial_datetime = sys_days{2025y / January / 1};
    ParquetFile::open_file(path, 'w', one_hour).close();
    const auto one_row = read_with_arrow(&reader);
    std::string many_hours = reader->parquet_reader()->metadata()->key_value_metadata()->Get("quiver").ValueOrDie();
    reader.reset();
    forge(one_row, many_hours);
    EXPECT_NO_THROW(open());
    many_hours.replace(many_hours.find("\"size\": 1"), 9, "\"size\": 2000000");
    forge(one_row, many_hours);
    const auto before = std::chrono::steady_clock::now();
    expect_error(open, mismatch);
    EXPECT_LT(std::chrono::steady_clock::now() - before, seconds{2});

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
