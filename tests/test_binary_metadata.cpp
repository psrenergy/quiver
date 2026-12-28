#include <gmock/gmock.h>
#include <gtest/gtest.h>
#include <quiver/binary/binary_metadata.h>
#include <quiver/binary/dimension.h>
#include <quiver/binary/time_properties.h>
#include <quiver/element.h>

#include <chrono>
#include <sstream>
#include <string>

using namespace quiver;
using namespace std::chrono;
using testing::HasSubstr;
using testing::ThrowsMessage;

// ============================================================================
// Helper
// ============================================================================

static std::string make_valid_toml() {
    return R"(
version = "2"
dimensions = ["stage", "block"]
dimension_sizes = [4, 31]
time_dimensions = ["stage", "block"]
frequencies = ["monthly", "daily"]
initial_datetime = "2025-01-01T00:00:00"
unit = "MW"
labels = ["plant_1", "plant_2"]
)";
}

static Element make_valid_element() {
    return Element()
        .set("version", "2")
        .set("initial_datetime", "2025-01-01T00:00:00")
        .set("unit", "MW")
        .set("dimensions", {"stage", "block"})
        .set("dimension_sizes", {4, 31})
        .set("time_dimensions", {"stage", "block"})
        .set("frequencies", {"monthly", "daily"})
        .set("labels", {"plant_1", "plant_2"});
}

// make_valid_toml() with the line assigning `key` removed.
static std::string valid_toml_without(const std::string& key) {
    std::istringstream in(make_valid_toml());
    std::string out;
    std::string line;
    while (std::getline(in, line)) {
        if (line.rfind(key + " =", 0) != 0) {
            out += line + "\n";
        }
    }
    return out;
}

// ============================================================================
// BinaryMetadataFromTomlContent
// ============================================================================

TEST(BinaryMetadataFromTomlContent, AllFieldsPopulated) {
    auto md = BinaryMetadata::from_toml_content(make_valid_toml());
    EXPECT_EQ(md.version, "2");
    EXPECT_EQ(md.unit, "MW");
    EXPECT_EQ(md.labels.size(), 2u);
    EXPECT_EQ(md.labels[0], "plant_1");
    EXPECT_EQ(md.labels[1], "plant_2");
    EXPECT_EQ(md.dimensions.size(), 2u);
    EXPECT_EQ(md.dimensions[0].name, "stage");
    EXPECT_EQ(md.dimensions[0].size, 4);
    EXPECT_EQ(md.dimensions[1].name, "block");
    EXPECT_EQ(md.dimensions[1].size, 31);
    EXPECT_EQ(md.number_of_time_dimensions(), 2);
}

TEST(BinaryMetadataFromTomlContent, TimeDimensionsMarked) {
    auto md = BinaryMetadata::from_toml_content(make_valid_toml());
    EXPECT_TRUE(md.dimensions[0].is_time_dimension());
    EXPECT_TRUE(md.dimensions[1].is_time_dimension());
}

TEST(BinaryMetadataFromTomlContent, FrequenciesAssigned) {
    auto md = BinaryMetadata::from_toml_content(make_valid_toml());
    EXPECT_EQ(md.dimensions[0].time->frequency, TimeFrequency::Monthly);
    EXPECT_EQ(md.dimensions[1].time->frequency, TimeFrequency::Daily);
}

TEST(BinaryMetadataFromTomlContent, ParentIndicesSet) {
    auto md = BinaryMetadata::from_toml_content(make_valid_toml());
    EXPECT_EQ(md.dimensions[0].time->parent_dimension_index, -1);
    EXPECT_EQ(md.dimensions[1].time->parent_dimension_index, 0);
}

TEST(BinaryMetadataFromTomlContent, InitialValuesJan1st) {
    auto md = BinaryMetadata::from_toml_content(make_valid_toml());
    // Outermost time dim always starts at 1
    EXPECT_EQ(md.dimensions[0].time->initial_value, 1);
    // Daily under monthly, Jan 1st → day 1
    EXPECT_EQ(md.dimensions[1].time->initial_value, 1);
}

TEST(BinaryMetadataFromTomlContent, InitialValuesNonJan1st) {
    std::string toml = R"(
version = "2"
dimensions = ["stage", "block"]
dimension_sizes = [4, 31]
time_dimensions = ["stage", "block"]
frequencies = ["monthly", "daily"]
initial_datetime = "2025-03-15T00:00:00"
unit = "MW"
labels = ["val"]
)";
    auto md = BinaryMetadata::from_toml_content(toml);
    EXPECT_EQ(md.dimensions[0].time->initial_value, 1);
    EXPECT_EQ(md.dimensions[1].time->initial_value, 15);
}

TEST(BinaryMetadataFromTomlContent, InitialValuesHourlyOffset) {
    std::string toml = R"(
version = "2"
dimensions = ["month", "day", "hour"]
dimension_sizes = [12, 31, 24]
time_dimensions = ["month", "day", "hour"]
frequencies = ["monthly", "daily", "hourly"]
initial_datetime = "2025-01-01T10:00:00"
unit = "MW"
labels = ["val"]
)";
    auto md = BinaryMetadata::from_toml_content(toml);
    EXPECT_EQ(md.dimensions[0].time->initial_value, 1);
    EXPECT_EQ(md.dimensions[1].time->initial_value, 1);
    EXPECT_EQ(md.dimensions[2].time->initial_value, 11);  // hour 10 → 10+1=11
}

TEST(BinaryMetadataFromTomlContent, InitialValuesUnderWeeklyCountFromInitialDatetime) {
    // Saturday 2025-03-15 was day 4 of a week counted from January 1. A week now starts on the day of
    // initial_datetime, so the day starts at 1 and the hour at hour-of-day + 1.
    auto daily = BinaryMetadata::from_toml_content(R"(
version = "2"
dimensions = ["week", "day"]
dimension_sizes = [60, 7]
time_dimensions = ["week", "day"]
frequencies = ["weekly", "daily"]
initial_datetime = "2025-03-15T06:00:00"
unit = "MW"
labels = ["val"]
)");
    EXPECT_EQ(daily.dimensions[1].time->initial_value, 1);

    auto hourly = BinaryMetadata::from_toml_content(R"(
version = "2"
dimensions = ["week", "hour"]
dimension_sizes = [60, 168]
time_dimensions = ["week", "hour"]
frequencies = ["weekly", "hourly"]
initial_datetime = "2025-03-15T06:00:00"
unit = "MW"
labels = ["val"]
)");
    EXPECT_EQ(hourly.dimensions[1].time->initial_value, 7);
}

TEST(BinaryMetadataDeriveInitialValues, RecomputesFromCurrentInitialDatetime) {
    auto md = BinaryMetadata::from_toml_content(make_valid_toml());
    ASSERT_EQ(md.dimensions[1].time->initial_value, 1);

    md.initial_datetime = sys_days{2025y / March / 15d};
    md.derive_initial_values();

    EXPECT_EQ(md.dimensions[0].time->initial_value, 1);   // the outermost time dimension always starts at 1
    EXPECT_EQ(md.dimensions[1].time->initial_value, 15);  // day of the month
}

TEST(BinaryMetadataFromTomlContent, MixedTimeAndNonTime) {
    std::string toml = R"(
version = "2"
dimensions = ["stage", "scenario", "block"]
dimension_sizes = [4, 3, 31]
time_dimensions = ["stage", "block"]
frequencies = ["monthly", "daily"]
initial_datetime = "2025-01-01T00:00:00"
unit = "MW"
labels = ["val"]
)";
    auto md = BinaryMetadata::from_toml_content(toml);
    EXPECT_EQ(md.dimensions.size(), 3u);
    EXPECT_TRUE(md.dimensions[0].is_time_dimension());
    EXPECT_FALSE(md.dimensions[1].is_time_dimension());
    EXPECT_TRUE(md.dimensions[2].is_time_dimension());
    EXPECT_EQ(md.number_of_time_dimensions(), 2);
    // A time dimension chains to the previous *time* dimension, skipping the non-time "scenario"
    EXPECT_EQ(md.dimensions[0].time->parent_dimension_index, -1);
    EXPECT_EQ(md.dimensions[2].time->parent_dimension_index, 0);
}

TEST(BinaryMetadataFromTomlContent, ErrorTimeDimensionNotInDimensions) {
    std::string toml = R"(
version = "2"
dimensions = ["stage", "block"]
dimension_sizes = [4, 31]
time_dimensions = ["stage", "nonexistent"]
frequencies = ["monthly", "daily"]
initial_datetime = "2025-01-01T00:00:00"
unit = "MW"
labels = ["val"]
)";
    EXPECT_THAT(
        [&] { BinaryMetadata::from_toml_content(toml); },
        ThrowsMessage<std::runtime_error>(
            HasSubstr("Cannot from_toml_content: time dimension 'nonexistent' is not in dimensions")
        )
    );
}

TEST(BinaryMetadataFromTomlContent, ErrorTimeDimensionsOutOfOrder) {
    std::string toml = R"(
version = "2"
dimensions = ["stage", "block"]
dimension_sizes = [4, 31]
time_dimensions = ["block", "stage"]
frequencies = ["daily", "monthly"]
initial_datetime = "2025-01-01T00:00:00"
unit = "MW"
labels = ["val"]
)";
    EXPECT_THAT(
        [&] { BinaryMetadata::from_toml_content(toml); },
        ThrowsMessage<std::runtime_error>(
            HasSubstr("Cannot from_toml_content: time dimensions must appear in the same order as dimensions")
        )
    );
}

TEST(BinaryMetadataFromTomlContent, ErrorUnknownFrequency) {
    std::string toml = R"(
version = "2"
dimensions = ["stage"]
dimension_sizes = [4]
time_dimensions = ["stage"]
frequencies = ["invalid_freq"]
initial_datetime = "2025-01-01T00:00:00"
unit = "MW"
labels = ["val"]
)";
    EXPECT_THAT(
        [&] { BinaryMetadata::from_toml_content(toml); },
        ThrowsMessage<std::invalid_argument>(HasSubstr("Unknown frequency: invalid_freq"))
    );
}

TEST(BinaryMetadataFromTomlContent, ErrorInvalidInitialDatetime) {
    std::string toml = R"(
version = "2"
dimensions = ["row"]
dimension_sizes = [3]
time_dimensions = []
frequencies = []
initial_datetime = "not-a-date"
unit = "MW"
labels = ["val"]
)";
    EXPECT_THAT(
        [&] { BinaryMetadata::from_toml_content(toml); },
        ThrowsMessage<std::runtime_error>(HasSubstr("Failed to parse initial_datetime: not-a-date"))
    );
}

TEST(BinaryMetadataFromTomlContent, InvalidFrequencyLayoutReportsTheValidatorMessage) {
    // validate() runs before the initial values are computed, so an inner yearly dimension or a repeated frequency
    // gets the validator's message instead of an std::logic_error from the initial-value calculation
    auto toml_with = [](const std::string& frequencies) {
        return "version = \"2\"\ndimensions = [\"a\", \"b\"]\ndimension_sizes = [12, 31]\n"
               "time_dimensions = [\"a\", \"b\"]\nfrequencies = " +
               frequencies + "\ninitial_datetime = \"2025-01-01T00:00:00\"\nunit = \"MW\"\nlabels = [\"val\"]\n";
    };
    auto message_of = [](const std::string& toml) -> std::string {
        try {
            BinaryMetadata::from_toml_content(toml);
        } catch (const std::runtime_error& e) {
            return e.what();
        }
        return "no exception";
    };
    EXPECT_EQ(
        message_of(toml_with(R"(["monthly", "yearly"])")),
        "Time dimension frequencies must be ordered from lowest to highest frequency."
    );
    EXPECT_EQ(
        message_of(toml_with(R"(["daily", "daily"])")),
        "Time dimension frequencies must be unique. Duplicate: daily"
    );
}

TEST(BinaryMetadataFromTomlContent, NoTimeDimensions) {
    std::string toml = R"(
version = "2"
dimensions = ["row", "col"]
dimension_sizes = [3, 2]
time_dimensions = []
frequencies = []
initial_datetime = "2025-01-01T00:00:00"
unit = "MW"
labels = ["val"]
)";
    auto md = BinaryMetadata::from_toml_content(toml);
    EXPECT_EQ(md.number_of_time_dimensions(), 0);
    EXPECT_FALSE(md.dimensions[0].is_time_dimension());
    EXPECT_FALSE(md.dimensions[1].is_time_dimension());
}

TEST(BinaryMetadataFromTomlContent, DimensionSizesCountMismatchThrows) {
    std::string toml = R"(
version = "2"
dimensions = ["stage", "block"]
dimension_sizes = [12]
initial_datetime = "2025-01-01T00:00:00"
unit = "MW"
labels = ["val"]
)";
    EXPECT_THAT(
        [&] { BinaryMetadata::from_toml_content(toml); },
        ThrowsMessage<std::runtime_error>(
            HasSubstr("Cannot from_toml_content: dimension_sizes count (1) does not match dimensions count (2)")
        )
    );
}

TEST(BinaryMetadataFromTomlContent, FrequenciesCountMismatchThrows) {
    std::string toml = R"(
version = "2"
dimensions = ["stage", "block"]
dimension_sizes = [4, 31]
time_dimensions = ["stage", "block"]
frequencies = ["monthly"]
initial_datetime = "2025-01-01T00:00:00"
unit = "MW"
labels = ["val"]
)";
    EXPECT_THAT(
        [&] { BinaryMetadata::from_toml_content(toml); },
        ThrowsMessage<std::runtime_error>(
            HasSubstr("Cannot from_toml_content: frequencies count (1) does not match time_dimensions count (2)")
        )
    );
}

// Both counts agree, but a repeated dimension name matches the one time dimension twice. Indexing
// frequencies by a running count read frequencies[1]; now validate() reports the duplicate.
TEST(BinaryMetadataFromTomlContent, RepeatedTimeDimensionNameStaysInBounds) {
    std::string toml = R"(
version = "2"
dimensions = ["a", "a"]
dimension_sizes = [12, 12]
time_dimensions = ["a"]
frequencies = ["monthly"]
initial_datetime = "2025-01-01T00:00:00"
unit = "MW"
labels = ["val"]
)";
    EXPECT_THAT(
        [&] { BinaryMetadata::from_toml_content(toml); },
        ThrowsMessage<std::runtime_error>(HasSubstr("Dimension names must be unique, duplicate: 'a'"))
    );
}

TEST(BinaryMetadataFromTomlContent, WrongTypedArrayEntryThrows) {
    std::string strings = R"(
version = "2"
dimensions = ["row", 2]
dimension_sizes = [3, 2]
initial_datetime = "2025-01-01T00:00:00"
unit = "MW"
labels = ["val"]
)";
    EXPECT_THAT(
        [&] { BinaryMetadata::from_toml_content(strings); },
        ThrowsMessage<std::runtime_error>(
            HasSubstr("Cannot from_toml_content: array 'dimensions' must contain strings")
        )
    );

    std::string integers = R"(
version = "2"
dimensions = ["row", "col"]
dimension_sizes = [3, "2"]
initial_datetime = "2025-01-01T00:00:00"
unit = "MW"
labels = ["val"]
)";
    EXPECT_THAT(
        [&] { BinaryMetadata::from_toml_content(integers); },
        ThrowsMessage<std::runtime_error>(
            HasSubstr("Cannot from_toml_content: array 'dimension_sizes' must contain integers")
        )
    );
}

TEST(BinaryMetadataFromTomlContent, NonArrayValueThrows) {
    std::string toml = R"(
version = "2"
dimensions = ["stage"]
dimension_sizes = [12]
time_dimensions = "stage"
frequencies = ["monthly"]
initial_datetime = "2025-01-01T00:00:00"
unit = "MW"
labels = ["val"]
)";
    EXPECT_THAT(
        [&] { BinaryMetadata::from_toml_content(toml); },
        ThrowsMessage<std::runtime_error>(HasSubstr("Cannot from_toml_content: key 'time_dimensions' must be an array"))
    );
}

TEST(BinaryMetadataFromTomlContent, MissingStringKeyNamesTheKey) {
    for (const std::string key : {"version", "initial_datetime", "unit"}) {
        SCOPED_TRACE(key);
        EXPECT_THAT(
            [&] { BinaryMetadata::from_toml_content(valid_toml_without(key)); },
            ThrowsMessage<std::runtime_error>(HasSubstr("Cannot from_toml_content: missing key '" + key + "'"))
        );
    }
}

TEST(BinaryMetadataFromTomlContent, NonStringKeyNamesTheKey) {
    std::string toml = valid_toml_without("version") + "version = 1\n";
    EXPECT_THAT(
        [&] { BinaryMetadata::from_toml_content(toml); },
        ThrowsMessage<std::runtime_error>(HasSubstr("Cannot from_toml_content: key 'version' must be a string"))
    );
}

// An absent array reads as empty: the optional time keys load, and a missing required array is
// reported by the count check or validate().
TEST(BinaryMetadataFromTomlContent, AbsentArrayReadsAsEmpty) {
    std::string no_time_keys = R"(
version = "2"
dimensions = ["row", "col"]
dimension_sizes = [3, 2]
initial_datetime = "2025-01-01T00:00:00"
unit = "MW"
labels = ["val"]
)";
    auto md = BinaryMetadata::from_toml_content(no_time_keys);
    EXPECT_EQ(md.number_of_time_dimensions(), 0);

    EXPECT_THAT(
        [] { BinaryMetadata::from_toml_content(valid_toml_without("dimension_sizes")); },
        ThrowsMessage<std::runtime_error>(
            HasSubstr("Cannot from_toml_content: dimension_sizes count (0) does not match dimensions count (2)")
        )
    );
    EXPECT_THAT(
        [] { BinaryMetadata::from_toml_content(valid_toml_without("labels")); },
        ThrowsMessage<std::runtime_error>(HasSubstr("Number of labels must be positive, got 0"))
    );
}

// ============================================================================
// BinaryMetadataFromElement
// ============================================================================

TEST(BinaryMetadataFromElement, ValidWithTimeDimensions) {
    auto md = BinaryMetadata::from_element(make_valid_element());
    EXPECT_EQ(md.version, "2");
    EXPECT_EQ(md.unit, "MW");
    EXPECT_EQ(md.labels.size(), 2u);
    EXPECT_EQ(md.dimensions.size(), 2u);
    EXPECT_EQ(md.dimensions[0].name, "stage");
    EXPECT_EQ(md.dimensions[0].size, 4);
    EXPECT_EQ(md.dimensions[1].name, "block");
    EXPECT_EQ(md.dimensions[1].size, 31);
    EXPECT_TRUE(md.dimensions[0].is_time_dimension());
    EXPECT_TRUE(md.dimensions[1].is_time_dimension());
    EXPECT_EQ(md.dimensions[0].time->frequency, TimeFrequency::Monthly);
    EXPECT_EQ(md.dimensions[1].time->frequency, TimeFrequency::Daily);
    EXPECT_EQ(md.dimensions[0].time->parent_dimension_index, -1);
    EXPECT_EQ(md.dimensions[1].time->parent_dimension_index, 0);
    EXPECT_EQ(md.number_of_time_dimensions(), 2);
}

TEST(BinaryMetadataFromElement, ValidWithoutTimeDimensions) {
    auto md = BinaryMetadata::from_element(
        Element()
            .set("version", "2")
            .set("initial_datetime", "2025-01-01T00:00:00")
            .set("unit", "MW")
            .set("dimensions", {"row", "col"})
            .set("dimension_sizes", {3, 2})
            .set("labels", {"val"})
    );
    EXPECT_EQ(md.number_of_time_dimensions(), 0);
    EXPECT_FALSE(md.dimensions[0].is_time_dimension());
    EXPECT_FALSE(md.dimensions[1].is_time_dimension());
}

TEST(BinaryMetadataFromElement, MixedTimeAndNonTime) {
    auto md = BinaryMetadata::from_element(
        Element()
            .set("version", "2")
            .set("initial_datetime", "2025-01-01T00:00:00")
            .set("unit", "MW")
            .set("dimensions", {"stage", "scenario", "block"})
            .set("dimension_sizes", {4, 3, 31})
            .set("time_dimensions", {"stage", "block"})
            .set("frequencies", {"monthly", "daily"})
            .set("labels", {"val"})
    );
    EXPECT_EQ(md.dimensions.size(), 3u);
    EXPECT_TRUE(md.dimensions[0].is_time_dimension());
    EXPECT_FALSE(md.dimensions[1].is_time_dimension());
    EXPECT_TRUE(md.dimensions[2].is_time_dimension());
}

TEST(BinaryMetadataFromElement, RoundTripEquivalenceWithToml) {
    auto md_element = BinaryMetadata::from_element(make_valid_element());
    auto md_toml = BinaryMetadata::from_toml_content(make_valid_toml());

    EXPECT_EQ(md_element.version, md_toml.version);
    EXPECT_EQ(md_element.unit, md_toml.unit);
    EXPECT_EQ(md_element.labels, md_toml.labels);
    EXPECT_EQ(md_element.dimensions.size(), md_toml.dimensions.size());
    EXPECT_EQ(md_element.number_of_time_dimensions(), md_toml.number_of_time_dimensions());
    for (size_t i = 0; i < md_element.dimensions.size(); ++i) {
        EXPECT_EQ(md_element.dimensions[i].name, md_toml.dimensions[i].name);
        EXPECT_EQ(md_element.dimensions[i].size, md_toml.dimensions[i].size);
        EXPECT_EQ(md_element.dimensions[i].is_time_dimension(), md_toml.dimensions[i].is_time_dimension());
        if (md_element.dimensions[i].is_time_dimension()) {
            EXPECT_EQ(md_element.dimensions[i].time->frequency, md_toml.dimensions[i].time->frequency);
            EXPECT_EQ(md_element.dimensions[i].time->initial_value, md_toml.dimensions[i].time->initial_value);
            EXPECT_EQ(
                md_element.dimensions[i].time->parent_dimension_index,
                md_toml.dimensions[i].time->parent_dimension_index
            );
        }
    }
}

TEST(BinaryMetadataFromElement, MissingVersion) {
    EXPECT_THROW(
        BinaryMetadata::from_element(
            Element()
                .set("initial_datetime", "2025-01-01T00:00:00")
                .set("unit", "MW")
                .set("dimensions", {"row"})
                .set("dimension_sizes", {3})
                .set("labels", {"val"})
        ),
        std::runtime_error
    );
}

TEST(BinaryMetadataFromElement, MissingUnit) {
    EXPECT_THROW(
        BinaryMetadata::from_element(
            Element()
                .set("version", "2")
                .set("initial_datetime", "2025-01-01T00:00:00")
                .set("dimensions", {"row"})
                .set("dimension_sizes", {3})
                .set("labels", {"val"})
        ),
        std::runtime_error
    );
}

TEST(BinaryMetadataFromElement, MissingInitialDatetime) {
    EXPECT_THROW(
        BinaryMetadata::from_element(
            Element()
                .set("version", "2")
                .set("unit", "MW")
                .set("dimensions", {"row"})
                .set("dimension_sizes", {3})
                .set("labels", {"val"})
        ),
        std::runtime_error
    );
}

TEST(BinaryMetadataFromElement, MissingDimensions) {
    EXPECT_THROW(
        BinaryMetadata::from_element(
            Element()
                .set("version", "2")
                .set("initial_datetime", "2025-01-01T00:00:00")
                .set("unit", "MW")
                .set("dimension_sizes", {3})
                .set("labels", {"val"})
        ),
        std::runtime_error
    );
}

TEST(BinaryMetadataFromElement, MissingDimensionSizes) {
    EXPECT_THROW(
        BinaryMetadata::from_element(
            Element()
                .set("version", "2")
                .set("initial_datetime", "2025-01-01T00:00:00")
                .set("unit", "MW")
                .set("dimensions", {"row"})
                .set("labels", {"val"})
        ),
        std::runtime_error
    );
}

TEST(BinaryMetadataFromElement, MissingLabels) {
    EXPECT_THROW(
        BinaryMetadata::from_element(
            Element()
                .set("version", "2")
                .set("initial_datetime", "2025-01-01T00:00:00")
                .set("unit", "MW")
                .set("dimensions", {"row"})
                .set("dimension_sizes", {3})
        ),
        std::runtime_error
    );
}

TEST(BinaryMetadataFromElement, VersionMustBeString) {
    EXPECT_THROW(
        BinaryMetadata::from_element(
            Element()
                .set("version", int64_t{1})
                .set("initial_datetime", "2025-01-01T00:00:00")
                .set("unit", "MW")
                .set("dimensions", {"row"})
                .set("dimension_sizes", {3})
                .set("labels", {"val"})
        ),
        std::runtime_error
    );
}

TEST(BinaryMetadataFromElement, DimensionsMustBeStrings) {
    EXPECT_THROW(
        BinaryMetadata::from_element(
            Element()
                .set("version", "2")
                .set("initial_datetime", "2025-01-01T00:00:00")
                .set("unit", "MW")
                .set("dimensions", std::vector<int64_t>{1, 2})
                .set("dimension_sizes", {3, 2})
                .set("labels", {"val"})
        ),
        std::runtime_error
    );
}

TEST(BinaryMetadataFromElement, DimensionSizesMustBeIntegers) {
    EXPECT_THROW(
        BinaryMetadata::from_element(
            Element()
                .set("version", "2")
                .set("initial_datetime", "2025-01-01T00:00:00")
                .set("unit", "MW")
                .set("dimensions", {"row"})
                .set("dimension_sizes", std::vector<std::string>{"3"})
                .set("labels", {"val"})
        ),
        std::runtime_error
    );
}

TEST(BinaryMetadataFromElement, DimensionSizesCountMismatchThrows) {
    EXPECT_THAT(
        [] {
            BinaryMetadata::from_element(
                Element()
                    .set("version", "2")
                    .set("initial_datetime", "2025-01-01T00:00:00")
                    .set("unit", "MW")
                    .set("dimensions", {"stage", "block"})
                    .set("dimension_sizes", {12})
                    .set("labels", {"val"})
            );
        },
        ThrowsMessage<std::runtime_error>(
            HasSubstr("Cannot from_element: dimension_sizes count (1) does not match dimensions count (2)")
        )
    );
}

TEST(BinaryMetadataFromElement, FrequenciesCountMismatchThrows) {
    EXPECT_THAT(
        [] {
            BinaryMetadata::from_element(
                Element()
                    .set("version", "2")
                    .set("initial_datetime", "2025-01-01T00:00:00")
                    .set("unit", "MW")
                    .set("dimensions", {"stage"})
                    .set("dimension_sizes", {12})
                    .set("time_dimensions", {"stage"})
                    .set("labels", {"val"})
            );
        },
        ThrowsMessage<std::runtime_error>(
            HasSubstr("Cannot from_element: frequencies count (0) does not match time_dimensions count (1)")
        )
    );
}

// from_element used to round-trip through TOML, so its errors said "Error building metadata from toml".
TEST(BinaryMetadataFromElement, ErrorsNameFromElement) {
    EXPECT_THAT(
        [] {
            BinaryMetadata::from_element(
                Element()
                    .set("version", "2")
                    .set("initial_datetime", "2025-01-01T00:00:00")
                    .set("unit", "MW")
                    .set("dimensions", {"stage"})
                    .set("dimension_sizes", {12})
                    .set("time_dimensions", {"month"})
                    .set("frequencies", {"monthly"})
                    .set("labels", {"val"})
            );
        },
        ThrowsMessage<std::runtime_error>(HasSubstr("Cannot from_element: time dimension 'month' is not in dimensions"))
    );
}

TEST(BinaryMetadataFromElement, InvalidVersionPropagatesValidation) {
    // "1" was the version of the .qvr/.toml pair this format replaced
    EXPECT_THROW(
        BinaryMetadata::from_element(
            Element()
                .set("version", "1")
                .set("initial_datetime", "2025-01-01T00:00:00")
                .set("unit", "MW")
                .set("dimensions", {"row"})
                .set("dimension_sizes", {3})
                .set("labels", {"val"})
        ),
        std::runtime_error
    );
}

// ============================================================================
// BinaryMetadataToToml
// ============================================================================

TEST(BinaryMetadataToToml, RoundTrip) {
    auto md1 = BinaryMetadata::from_toml_content(make_valid_toml());
    auto toml_str = md1.to_toml();
    auto md2 = BinaryMetadata::from_toml_content(toml_str);

    EXPECT_EQ(md1.version, md2.version);
    EXPECT_EQ(md1.unit, md2.unit);
    EXPECT_EQ(md1.labels, md2.labels);
    EXPECT_EQ(md1.dimensions.size(), md2.dimensions.size());
    for (size_t i = 0; i < md1.dimensions.size(); ++i) {
        EXPECT_EQ(md1.dimensions[i].name, md2.dimensions[i].name);
        EXPECT_EQ(md1.dimensions[i].size, md2.dimensions[i].size);
    }
}

TEST(BinaryMetadataToToml, OutputContainsAllKeys) {
    auto md = BinaryMetadata::from_toml_content(make_valid_toml());
    auto toml_str = md.to_toml();

    EXPECT_NE(toml_str.find("version"), std::string::npos);
    EXPECT_NE(toml_str.find("dimensions"), std::string::npos);
    EXPECT_NE(toml_str.find("dimension_sizes"), std::string::npos);
    EXPECT_NE(toml_str.find("time_dimensions"), std::string::npos);
    EXPECT_NE(toml_str.find("frequencies"), std::string::npos);
    EXPECT_NE(toml_str.find("initial_datetime"), std::string::npos);
    EXPECT_NE(toml_str.find("unit"), std::string::npos);
    EXPECT_NE(toml_str.find("labels"), std::string::npos);
}

TEST(BinaryMetadataToToml, ValidationCalledOnSerialize) {
    BinaryMetadata md;
    md.version = "";  // invalid
    md.unit = "MW";
    md.labels = {"val"};
    md.dimensions = {{"row", 3, std::nullopt}};
    EXPECT_THROW(md.to_toml(), std::runtime_error);
}

TEST(BinaryMetadataToToml, ISO8601DatetimeFormat) {
    auto md = BinaryMetadata::from_toml_content(make_valid_toml());
    auto toml_str = md.to_toml();
    EXPECT_NE(toml_str.find("2025-01-01T00:00:00"), std::string::npos);
}

// ============================================================================
// BinaryMetadataValidate
// ============================================================================

TEST(BinaryMetadataValidate, ValidMetadataPasses) {
    auto md = BinaryMetadata::from_toml_content(make_valid_toml());
    EXPECT_NO_THROW(md.validate());
}

TEST(BinaryMetadataValidate, WrongVersion) {
    BinaryMetadata md;
    md.version = "1";
    md.unit = "MW";
    md.labels = {"val"};
    md.dimensions = {{"row", 3, std::nullopt}};
    EXPECT_THROW(md.validate(), std::runtime_error);
}

TEST(BinaryMetadataValidate, EmptyVersion) {
    BinaryMetadata md;
    md.version = "";
    md.unit = "MW";
    md.labels = {"val"};
    md.dimensions = {{"row", 3, std::nullopt}};
    EXPECT_THROW(md.validate(), std::runtime_error);
}

TEST(BinaryMetadataValidate, EmptyDimensions) {
    BinaryMetadata md;
    md.version = "2";
    md.unit = "MW";
    md.labels = {"val"};
    md.dimensions = {};
    EXPECT_THROW(md.validate(), std::runtime_error);
}

TEST(BinaryMetadataValidate, EmptyLabels) {
    BinaryMetadata md;
    md.version = "2";
    md.unit = "MW";
    md.labels = {};
    md.dimensions = {{"row", 3, std::nullopt}};
    EXPECT_THROW(md.validate(), std::runtime_error);
}

TEST(BinaryMetadataValidate, ZeroDimensionSize) {
    BinaryMetadata md;
    md.version = "2";
    md.unit = "MW";
    md.labels = {"val"};
    md.dimensions = {{"row", 0, std::nullopt}};
    EXPECT_THROW(md.validate(), std::runtime_error);
}

TEST(BinaryMetadataValidate, NegativeDimensionSize) {
    BinaryMetadata md;
    md.version = "2";
    md.unit = "MW";
    md.labels = {"val"};
    md.dimensions = {{"row", -1, std::nullopt}};
    EXPECT_THROW(md.validate(), std::runtime_error);
}

TEST(BinaryMetadataValidate, DuplicateDimensionNames) {
    BinaryMetadata md;
    md.version = "2";
    md.unit = "MW";
    md.labels = {"val"};
    md.dimensions = {{"row", 3, std::nullopt}, {"row", 2, std::nullopt}};
    EXPECT_THROW(md.validate(), std::runtime_error);
}

// A dimension is a column of the Parquet file, which already has a `label` and a `value` column.
TEST(BinaryMetadataValidate, ReservedDimensionNames) {
    // In any case: a reader that ignores case (DuckDB) would rename the real column and answer
    // `select value` with the dimension.
    for (const std::string name : {"label", "value", "Label", "VALUE"}) {
        BinaryMetadata md;
        md.version = "2";
        md.unit = "MW";
        md.labels = {"val"};
        md.dimensions = {{"row", 3, std::nullopt}, {name, 2, std::nullopt}};
        EXPECT_THAT(
            [&] { md.validate(); },
            ThrowsMessage<std::runtime_error>(
                "Cannot validate: dimension name '" + name + "' is reserved for the file's column of that name"
            )
        );
    }

    // Only the whole names are taken, and only for dimensions: a label may be called either
    BinaryMetadata md;
    md.version = "2";
    md.unit = "MW";
    md.labels = {"label", "value"};
    md.dimensions = {{"labels", 3, std::nullopt}, {"values", 2, std::nullopt}};
    EXPECT_NO_THROW(md.validate());
}

// Two columns whose names differ only in case are one column to a reader that ignores case.
TEST(BinaryMetadataValidate, DimensionNamesDifferingOnlyInCase) {
    BinaryMetadata md;
    md.version = "2";
    md.unit = "MW";
    md.labels = {"val"};
    md.dimensions = {{"Stage", 3, std::nullopt}, {"stage", 2, std::nullopt}};
    EXPECT_THAT(
        [&] { md.validate(); },
        ThrowsMessage<std::runtime_error>(
            "Dimension names must be unique, duplicate: 'Stage' ('stage' differs only in case)"
        )
    );
}

TEST(BinaryMetadataValidate, EmptyDimensionName) {
    BinaryMetadata md;
    md.version = "2";
    md.unit = "MW";
    md.labels = {"val"};
    md.dimensions = {{"row", 3, std::nullopt}, {"", 2, std::nullopt}};
    EXPECT_THAT(
        [&] { md.validate(); },
        ThrowsMessage<std::runtime_error>("Cannot validate: dimension at index 1 has an empty name")
    );
}

// Each size fits an INT32, their product does not fit the int64 every record offset is computed in: it
// wrapped to 0, which divided by zero on write and passed an empty file on read.
TEST(BinaryMetadataValidate, GridLargerThanInt64) {
    BinaryMetadata md;
    md.version = "2";
    md.unit = "MW";
    md.labels = {"val"};
    md.dimensions = {
        {"a", 65536, std::nullopt},
        {"b", 65536, std::nullopt},
        {"c", 65536, std::nullopt},
        {"d", 65536, std::nullopt},
    };
    EXPECT_THAT(
        [&] { md.validate(); },
        ThrowsMessage<std::runtime_error>(
            "Cannot validate: the grid of the dimension sizes and 1 labels exceeds the largest file size, "
            "9223372036854775807 bytes"
        )
    );

    // 2^60 values of 8 bytes are one byte past the limit, 2^59 fit
    md.dimensions = {{"a", 1 << 30, std::nullopt}, {"b", 1 << 30, std::nullopt}};
    EXPECT_THROW(md.validate(), std::runtime_error);
    md.dimensions = {{"a", 1 << 30, std::nullopt}, {"b", 1 << 29, std::nullopt}};
    EXPECT_NO_THROW(md.validate());
}

TEST(BinaryMetadataValidate, ReservedDimensionNameRejectedByFactories) {
    EXPECT_THAT(
        [] {
            BinaryMetadata::from_element(
                Element()
                    .set("version", "2")
                    .set("initial_datetime", "2025-01-01T00:00:00")
                    .set("unit", "MW")
                    .set("dimensions", {"row", "value"})
                    .set("dimension_sizes", {3, 2})
                    .set("labels", {"val"})
            );
        },
        ThrowsMessage<std::runtime_error>(HasSubstr("dimension name 'value' is reserved"))
    );
}

// A dimension is stored as an INT32 column.
TEST(BinaryMetadataValidate, DimensionSizeAboveInt32) {
    BinaryMetadata md;
    md.version = "2";
    md.unit = "MW";
    md.labels = {"val"};
    md.dimensions = {{"row", int64_t{2147483647}, std::nullopt}};
    EXPECT_NO_THROW(md.validate());

    md.dimensions = {{"row", int64_t{2147483648}, std::nullopt}};
    EXPECT_THAT(
        [&] { md.validate(); },
        ThrowsMessage<std::runtime_error>(
            "Cannot validate: dimension 'row' has size 2147483648, the maximum is 2147483647"
        )
    );
}

TEST(BinaryMetadataValidate, DuplicateLabels) {
    BinaryMetadata md;
    md.version = "2";
    md.unit = "MW";
    md.labels = {"val", "other", "val"};
    md.dimensions = {{"row", 3, std::nullopt}};
    EXPECT_THAT(
        [&] { md.validate(); },
        ThrowsMessage<std::runtime_error>("Label names must be unique, duplicate: 'val'")
    );
}

// ============================================================================
// BinaryMetadataValidateTimeDimensions
// ============================================================================

TEST(BinaryMetadataValidateTimeDimensions, ZeroTimeDimsSkipsValidation) {
    BinaryMetadata md;
    md.version = "2";
    md.unit = "MW";
    md.labels = {"val"};
    md.dimensions = {{"row", 3, std::nullopt}};
    EXPECT_NO_THROW(md.validate_time_dimension_metadata());
}

TEST(BinaryMetadataValidateTimeDimensions, DuplicateFrequencies) {
    BinaryMetadata md;
    md.version = "2";
    md.unit = "MW";
    md.labels = {"val"};
    TimeProperties t1{TimeFrequency::Monthly, 1, -1};
    TimeProperties t2{TimeFrequency::Monthly, 1, 0};
    md.dimensions = {{"stage", 12, t1}, {"block", 31, t2}};
    EXPECT_THROW(md.validate_time_dimension_metadata(), std::runtime_error);
}

TEST(BinaryMetadataValidateTimeDimensions, WrongFrequencyOrder) {
    BinaryMetadata md;
    md.version = "2";
    md.unit = "MW";
    md.labels = {"val"};
    TimeProperties t1{TimeFrequency::Daily, 1, -1};
    TimeProperties t2{TimeFrequency::Monthly, 1, 0};
    md.dimensions = {{"block", 31, t1}, {"stage", 12, t2}};
    EXPECT_THROW(md.validate_time_dimension_metadata(), std::runtime_error);
}

TEST(BinaryMetadataValidateTimeDimensions, WeeklyNotFirst) {
    BinaryMetadata md;
    md.version = "2";
    md.unit = "MW";
    md.labels = {"val"};
    TimeProperties t1{TimeFrequency::Monthly, 1, -1};
    TimeProperties t2{TimeFrequency::Weekly, 1, 0};
    md.dimensions = {{"month", 12, t1}, {"week", 52, t2}};
    EXPECT_THROW(md.validate_time_dimension_metadata(), std::runtime_error);
}

TEST(BinaryMetadataValidateTimeDimensions, ValidMonthlyDaily) {
    auto md = BinaryMetadata::from_toml_content(make_valid_toml());
    EXPECT_NO_THROW(md.validate_time_dimension_metadata());
}

TEST(BinaryMetadataValidateTimeDimensions, ValidYearlyMonthlyDailyHourly) {
    std::string toml = R"(
version = "2"
dimensions = ["year", "month", "day", "hour"]
dimension_sizes = [3, 12, 31, 24]
time_dimensions = ["year", "month", "day", "hour"]
frequencies = ["yearly", "monthly", "daily", "hourly"]
initial_datetime = "2025-01-01T00:00:00"
unit = "MW"
labels = ["val"]
)";
    auto md = BinaryMetadata::from_toml_content(toml);
    EXPECT_NO_THROW(md.validate_time_dimension_metadata());
}

TEST(BinaryMetadataValidateTimeDimensions, ValidWeeklyAlone) {
    std::string toml = R"(
version = "2"
dimensions = ["week"]
dimension_sizes = [52]
time_dimensions = ["week"]
frequencies = ["weekly"]
initial_datetime = "2025-01-01T00:00:00"
unit = "MW"
labels = ["val"]
)";
    auto md = BinaryMetadata::from_toml_content(toml);
    EXPECT_NO_THROW(md.validate_time_dimension_metadata());
}

// ============================================================================
// BinaryMetadataValidateTimeDimensionSizes -- all 9 valid combinations
// ============================================================================

// Helper: build metadata with a single parent/child time-dim pair
static BinaryMetadata make_time_pair(
    TimeFrequency parent_freq,
    int64_t parent_size,
    TimeFrequency child_freq,
    int64_t child_size
) {
    BinaryMetadata md;
    md.version = "2";
    md.unit = "MW";
    md.labels = {"val"};
    TimeProperties tp{parent_freq, 1, -1};
    TimeProperties tc{child_freq, 1, 0};
    md.dimensions = {
        {frequency_to_string(parent_freq), parent_size, tp},
        {frequency_to_string(child_freq), child_size, tc}
    };
    return md;
}

// --- Hourly under Daily ---
TEST(BinaryMetadataValidateTimeDimensionSizes, HourlyUnderDailyValid) {
    auto md = make_time_pair(TimeFrequency::Daily, 31, TimeFrequency::Hourly, 24);
    EXPECT_NO_THROW(md.validate_time_dimension_sizes());
}

TEST(BinaryMetadataValidateTimeDimensionSizes, HourlyUnderDailyBelowMin) {
    auto md = make_time_pair(TimeFrequency::Daily, 31, TimeFrequency::Hourly, 23);
    EXPECT_THROW(md.validate_time_dimension_sizes(), std::runtime_error);
}

TEST(BinaryMetadataValidateTimeDimensionSizes, HourlyUnderDailyAboveMax) {
    auto md = make_time_pair(TimeFrequency::Daily, 31, TimeFrequency::Hourly, 25);
    EXPECT_THROW(md.validate_time_dimension_sizes(), std::runtime_error);
}

// --- Hourly under Weekly ---
TEST(BinaryMetadataValidateTimeDimensionSizes, HourlyUnderWeeklyValid) {
    auto md = make_time_pair(TimeFrequency::Weekly, 52, TimeFrequency::Hourly, 168);
    EXPECT_NO_THROW(md.validate_time_dimension_sizes());
}

TEST(BinaryMetadataValidateTimeDimensionSizes, HourlyUnderWeeklyBelowMin) {
    auto md = make_time_pair(TimeFrequency::Weekly, 52, TimeFrequency::Hourly, 167);
    EXPECT_THROW(md.validate_time_dimension_sizes(), std::runtime_error);
}

TEST(BinaryMetadataValidateTimeDimensionSizes, HourlyUnderWeeklyAboveMax) {
    auto md = make_time_pair(TimeFrequency::Weekly, 52, TimeFrequency::Hourly, 169);
    EXPECT_THROW(md.validate_time_dimension_sizes(), std::runtime_error);
}

// --- Hourly under Monthly ---
TEST(BinaryMetadataValidateTimeDimensionSizes, HourlyUnderMonthlyValidMin) {
    auto md = make_time_pair(TimeFrequency::Monthly, 12, TimeFrequency::Hourly, 672);
    EXPECT_NO_THROW(md.validate_time_dimension_sizes());
}

TEST(BinaryMetadataValidateTimeDimensionSizes, HourlyUnderMonthlyValidMax) {
    auto md = make_time_pair(TimeFrequency::Monthly, 12, TimeFrequency::Hourly, 744);
    EXPECT_NO_THROW(md.validate_time_dimension_sizes());
}

TEST(BinaryMetadataValidateTimeDimensionSizes, HourlyUnderMonthlyBelowMin) {
    auto md = make_time_pair(TimeFrequency::Monthly, 12, TimeFrequency::Hourly, 671);
    EXPECT_THROW(md.validate_time_dimension_sizes(), std::runtime_error);
}

TEST(BinaryMetadataValidateTimeDimensionSizes, HourlyUnderMonthlyAboveMax) {
    auto md = make_time_pair(TimeFrequency::Monthly, 12, TimeFrequency::Hourly, 745);
    EXPECT_THROW(md.validate_time_dimension_sizes(), std::runtime_error);
}

// --- Hourly under Yearly ---
TEST(BinaryMetadataValidateTimeDimensionSizes, HourlyUnderYearlyValidMin) {
    auto md = make_time_pair(TimeFrequency::Yearly, 3, TimeFrequency::Hourly, 8760);
    EXPECT_NO_THROW(md.validate_time_dimension_sizes());
}

TEST(BinaryMetadataValidateTimeDimensionSizes, HourlyUnderYearlyValidMax) {
    auto md = make_time_pair(TimeFrequency::Yearly, 3, TimeFrequency::Hourly, 8784);
    EXPECT_NO_THROW(md.validate_time_dimension_sizes());
}

TEST(BinaryMetadataValidateTimeDimensionSizes, HourlyUnderYearlyBelowMin) {
    auto md = make_time_pair(TimeFrequency::Yearly, 3, TimeFrequency::Hourly, 8759);
    EXPECT_THROW(md.validate_time_dimension_sizes(), std::runtime_error);
}

TEST(BinaryMetadataValidateTimeDimensionSizes, HourlyUnderYearlyAboveMax) {
    auto md = make_time_pair(TimeFrequency::Yearly, 3, TimeFrequency::Hourly, 8785);
    EXPECT_THROW(md.validate_time_dimension_sizes(), std::runtime_error);
}

// --- Daily under Weekly ---
TEST(BinaryMetadataValidateTimeDimensionSizes, DailyUnderWeeklyValid) {
    auto md = make_time_pair(TimeFrequency::Weekly, 52, TimeFrequency::Daily, 7);
    EXPECT_NO_THROW(md.validate_time_dimension_sizes());
}

TEST(BinaryMetadataValidateTimeDimensionSizes, DailyUnderWeeklyBelowMin) {
    auto md = make_time_pair(TimeFrequency::Weekly, 52, TimeFrequency::Daily, 6);
    EXPECT_THROW(md.validate_time_dimension_sizes(), std::runtime_error);
}

TEST(BinaryMetadataValidateTimeDimensionSizes, DailyUnderWeeklyAboveMax) {
    auto md = make_time_pair(TimeFrequency::Weekly, 52, TimeFrequency::Daily, 8);
    EXPECT_THROW(md.validate_time_dimension_sizes(), std::runtime_error);
}

// --- Daily under Monthly ---
TEST(BinaryMetadataValidateTimeDimensionSizes, DailyUnderMonthlyValidMin) {
    auto md = make_time_pair(TimeFrequency::Monthly, 12, TimeFrequency::Daily, 28);
    EXPECT_NO_THROW(md.validate_time_dimension_sizes());
}

TEST(BinaryMetadataValidateTimeDimensionSizes, DailyUnderMonthlyValidMax) {
    auto md = make_time_pair(TimeFrequency::Monthly, 12, TimeFrequency::Daily, 31);
    EXPECT_NO_THROW(md.validate_time_dimension_sizes());
}

TEST(BinaryMetadataValidateTimeDimensionSizes, DailyUnderMonthlyBelowMin) {
    auto md = make_time_pair(TimeFrequency::Monthly, 12, TimeFrequency::Daily, 27);
    EXPECT_THROW(md.validate_time_dimension_sizes(), std::runtime_error);
}

TEST(BinaryMetadataValidateTimeDimensionSizes, DailyUnderMonthlyAboveMax) {
    auto md = make_time_pair(TimeFrequency::Monthly, 12, TimeFrequency::Daily, 32);
    EXPECT_THROW(md.validate_time_dimension_sizes(), std::runtime_error);
}

// --- Daily under Yearly ---
TEST(BinaryMetadataValidateTimeDimensionSizes, DailyUnderYearlyValidMin) {
    auto md = make_time_pair(TimeFrequency::Yearly, 3, TimeFrequency::Daily, 365);
    EXPECT_NO_THROW(md.validate_time_dimension_sizes());
}

TEST(BinaryMetadataValidateTimeDimensionSizes, DailyUnderYearlyValidMax) {
    auto md = make_time_pair(TimeFrequency::Yearly, 3, TimeFrequency::Daily, 366);
    EXPECT_NO_THROW(md.validate_time_dimension_sizes());
}

TEST(BinaryMetadataValidateTimeDimensionSizes, DailyUnderYearlyBelowMin) {
    auto md = make_time_pair(TimeFrequency::Yearly, 3, TimeFrequency::Daily, 364);
    EXPECT_THROW(md.validate_time_dimension_sizes(), std::runtime_error);
}

TEST(BinaryMetadataValidateTimeDimensionSizes, DailyUnderYearlyAboveMax) {
    auto md = make_time_pair(TimeFrequency::Yearly, 3, TimeFrequency::Daily, 367);
    EXPECT_THROW(md.validate_time_dimension_sizes(), std::runtime_error);
}

// --- Monthly under Yearly ---
TEST(BinaryMetadataValidateTimeDimensionSizes, MonthlyUnderYearlyValid) {
    auto md = make_time_pair(TimeFrequency::Yearly, 3, TimeFrequency::Monthly, 12);
    EXPECT_NO_THROW(md.validate_time_dimension_sizes());
}

TEST(BinaryMetadataValidateTimeDimensionSizes, MonthlyUnderYearlyBelowMin) {
    auto md = make_time_pair(TimeFrequency::Yearly, 3, TimeFrequency::Monthly, 11);
    EXPECT_THROW(md.validate_time_dimension_sizes(), std::runtime_error);
}

TEST(BinaryMetadataValidateTimeDimensionSizes, MonthlyUnderYearlyAboveMax) {
    auto md = make_time_pair(TimeFrequency::Yearly, 3, TimeFrequency::Monthly, 13);
    EXPECT_THROW(md.validate_time_dimension_sizes(), std::runtime_error);
}

// --- Outermost has no size constraint ---
TEST(BinaryMetadataValidateTimeDimensionSizes, OutermostHasNoSizeConstraint) {
    BinaryMetadata md;
    md.version = "2";
    md.unit = "MW";
    md.labels = {"val"};
    TimeProperties tp{TimeFrequency::Yearly, 1, -1};
    md.dimensions = {{"year", 999, tp}};
    EXPECT_NO_THROW(md.validate_time_dimension_sizes());
}

// --- Invalid combination ---
TEST(BinaryMetadataValidateTimeDimensionSizes, InvalidCombination) {
    auto md = make_time_pair(TimeFrequency::Hourly, 24, TimeFrequency::Hourly, 24);
    EXPECT_THROW(md.validate_time_dimension_sizes(), std::runtime_error);
}
