#include <gtest/gtest.h>
#include <quiver/c/binary/binary_metadata.h>
#include <quiver/c/common.h>
#include <quiver/c/element.h>

#include <cstring>
#include <filesystem>
#include <string>

// The C API builds metadata only through its two factories (from_toml / from_element); tests that
// just need a valid handle take it from this TOML.
static const char* const VALID_TOML = R"(
version = "2"
dimensions = ["stage", "block"]
dimension_sizes = [4, 31]
time_dimensions = ["stage", "block"]
frequencies = ["monthly", "daily"]
initial_datetime = "2025-01-01T00:00:00"
unit = "MW"
labels = ["plant_1", "plant_2"]
)";

// ============================================================================
// Lifecycle
// ============================================================================

TEST(BinaryCApiMetadata, DestroyNull) {
    EXPECT_EQ(quiver_binary_metadata_free(nullptr), QUIVER_OK);
}

// ============================================================================
// Getters
// ============================================================================

TEST(BinaryCApiMetadata, GetInitialDatetime) {
    quiver_binary_metadata_t* md = nullptr;
    ASSERT_EQ(quiver_binary_metadata_from_toml(VALID_TOML, &md), QUIVER_OK);

    char* datetime = nullptr;
    EXPECT_EQ(quiver_binary_metadata_get_initial_datetime(md, &datetime), QUIVER_OK);
    ASSERT_NE(datetime, nullptr);
    // Chrono-based, timezone-independent formatting (src/utils/datetime.h format_utc).
    EXPECT_STREQ(datetime, "2025-01-01T00:00:00");
    quiver_database_free_string(datetime);

    quiver_binary_metadata_free(md);
}

// ============================================================================
// Dimensions
// ============================================================================

TEST(BinaryCApiMetadata, GetDimensionOutOfRange) {
    quiver_binary_metadata_t* md = nullptr;
    ASSERT_EQ(quiver_binary_metadata_from_toml(VALID_TOML, &md), QUIVER_OK);

    quiver_dimension_t dim = {};
    EXPECT_EQ(quiver_binary_metadata_get_dimension(md, 2, &dim), QUIVER_ERROR);  // VALID_TOML has 2 dimensions
    EXPECT_STREQ(quiver_get_last_error(), "Cannot get_dimension: index out of range");

    quiver_binary_metadata_free(md);
}

TEST(BinaryCApiMetadata, GetNumberOfTimeDimensions) {
    const char* toml = R"(
version = "2"
dimensions = ["stage", "block"]
dimension_sizes = [4, 31]
time_dimensions = ["stage", "block"]
frequencies = ["monthly", "daily"]
initial_datetime = "2025-01-01T00:00:00"
unit = "MW"
labels = ["plant_1", "plant_2"]
)";

    quiver_binary_metadata_t* md = nullptr;
    ASSERT_EQ(quiver_binary_metadata_from_toml(toml, &md), QUIVER_OK);

    int64_t num_time = 0;
    EXPECT_EQ(quiver_binary_metadata_get_number_of_time_dimensions(md, &num_time), QUIVER_OK);
    EXPECT_EQ(num_time, 2);

    quiver_binary_metadata_free(md);
}

// ============================================================================
// TOML round-trip
// ============================================================================

TEST(BinaryCApiMetadata, TomlRoundTrip) {
    const char* toml_input = R"(
version = "2"
dimensions = ["stage", "block"]
dimension_sizes = [4, 31]
time_dimensions = ["stage", "block"]
frequencies = ["monthly", "daily"]
initial_datetime = "2025-01-01T00:00:00"
unit = "MW"
labels = ["plant_1", "plant_2"]
)";

    quiver_binary_metadata_t* md = nullptr;
    ASSERT_EQ(quiver_binary_metadata_from_toml(toml_input, &md), QUIVER_OK);
    ASSERT_NE(md, nullptr);

    // Verify fields
    char* unit = nullptr;
    EXPECT_EQ(quiver_binary_metadata_get_unit(md, &unit), QUIVER_OK);
    EXPECT_STREQ(unit, "MW");
    quiver_database_free_string(unit);

    char* version = nullptr;
    EXPECT_EQ(quiver_binary_metadata_get_version(md, &version), QUIVER_OK);
    EXPECT_STREQ(version, "2");
    quiver_database_free_string(version);

    size_t dim_count = 0;
    EXPECT_EQ(quiver_binary_metadata_get_dimension_count(md, &dim_count), QUIVER_OK);
    EXPECT_EQ(dim_count, 2u);

    // Serialize back to TOML
    char* toml_output = nullptr;
    EXPECT_EQ(quiver_binary_metadata_to_toml(md, &toml_output), QUIVER_OK);
    ASSERT_NE(toml_output, nullptr);

    // Parse again and verify
    quiver_binary_metadata_t* md2 = nullptr;
    ASSERT_EQ(quiver_binary_metadata_from_toml(toml_output, &md2), QUIVER_OK);

    char* unit2 = nullptr;
    EXPECT_EQ(quiver_binary_metadata_get_unit(md2, &unit2), QUIVER_OK);
    EXPECT_STREQ(unit2, "MW");
    quiver_database_free_string(unit2);

    quiver_database_free_string(toml_output);
    quiver_binary_metadata_free(md2);
    quiver_binary_metadata_free(md);
}

// ============================================================================
// From Element
// ============================================================================

TEST(BinaryCApiMetadata, FromElement) {
    quiver_element_t* el = nullptr;
    ASSERT_EQ(quiver_element_create(&el), QUIVER_OK);

    quiver_element_set_string(el, "version", "2");
    quiver_element_set_string(el, "initial_datetime", "2025-01-01T00:00:00");
    quiver_element_set_string(el, "unit", "MW");

    const char* dims[] = {"row", "col"};
    quiver_element_set_array_string(el, "dimensions", dims, 2, nullptr);
    int64_t sizes[] = {3, 2};
    quiver_element_set_array_integer(el, "dimension_sizes", sizes, 2, nullptr);
    const char* labels[] = {"val1", "val2"};
    quiver_element_set_array_string(el, "labels", labels, 2, nullptr);

    quiver_binary_metadata_t* md = nullptr;
    ASSERT_EQ(quiver_binary_metadata_from_element(el, &md), QUIVER_OK);
    ASSERT_NE(md, nullptr);

    char* unit = nullptr;
    EXPECT_EQ(quiver_binary_metadata_get_unit(md, &unit), QUIVER_OK);
    EXPECT_STREQ(unit, "MW");
    quiver_database_free_string(unit);

    size_t dim_count = 0;
    EXPECT_EQ(quiver_binary_metadata_get_dimension_count(md, &dim_count), QUIVER_OK);
    EXPECT_EQ(dim_count, 2u);

    quiver_binary_metadata_free(md);
    quiver_element_destroy(el);
}

// A dimension is a column of the file: the names of its own columns are taken, and names are unique
// ignoring ASCII case.
TEST(BinaryCApiMetadata, DimensionNameErrorMessages) {
    const auto from_dimensions = [](const std::string& dimensions) {
        const std::string toml = "version = \"2\"\ndimensions = " + dimensions +
                                 "\ndimension_sizes = [3, 2]\ntime_dimensions = []\nfrequencies = []\n"
                                 "initial_datetime = \"2025-01-01T00:00:00\"\nunit = \"MW\"\nlabels = [\"val\"]\n";
        quiver_binary_metadata_t* md = nullptr;
        EXPECT_EQ(quiver_binary_metadata_from_toml(toml.c_str(), &md), QUIVER_ERROR);
        return std::string(quiver_get_last_error());
    };
    EXPECT_EQ(
        from_dimensions(R"(["row", "Label"])"),
        "Cannot validate: dimension name 'Label' is reserved for the file's column of that name"
    );
    EXPECT_EQ(
        from_dimensions(R"(["Stage", "stage"])"),
        "Dimension names must be unique, duplicate: 'Stage' ('stage' differs only in case)"
    );
    EXPECT_EQ(from_dimensions(R"(["row", ""])"), "Cannot validate: dimension at index 1 has an empty name");
}

// ============================================================================
// Error cases -- NULL arguments
// ============================================================================

TEST(BinaryCApiMetadata, NullArgsErrorMessages) {
    EXPECT_EQ(quiver_binary_metadata_from_toml(nullptr, nullptr), QUIVER_ERROR);
    EXPECT_STREQ(quiver_get_last_error(), "Null argument: toml");

    EXPECT_EQ(quiver_binary_metadata_to_toml(nullptr, nullptr), QUIVER_ERROR);
    EXPECT_STREQ(quiver_get_last_error(), "Null argument: md");

    EXPECT_EQ(quiver_binary_metadata_get_unit(nullptr, nullptr), QUIVER_ERROR);
    EXPECT_STREQ(quiver_get_last_error(), "Null argument: md");

    EXPECT_EQ(quiver_binary_metadata_get_version(nullptr, nullptr), QUIVER_ERROR);
    EXPECT_STREQ(quiver_get_last_error(), "Null argument: md");

    EXPECT_EQ(quiver_binary_metadata_get_initial_datetime(nullptr, nullptr), QUIVER_ERROR);
    EXPECT_STREQ(quiver_get_last_error(), "Null argument: md");

    EXPECT_EQ(quiver_binary_metadata_get_number_of_time_dimensions(nullptr, nullptr), QUIVER_ERROR);
    EXPECT_STREQ(quiver_get_last_error(), "Null argument: md");

    EXPECT_EQ(quiver_binary_metadata_get_labels(nullptr, nullptr, nullptr), QUIVER_ERROR);
    EXPECT_STREQ(quiver_get_last_error(), "Null argument: md");

    EXPECT_EQ(quiver_binary_metadata_get_dimension_count(nullptr, nullptr), QUIVER_ERROR);
    EXPECT_STREQ(quiver_get_last_error(), "Null argument: md");

    EXPECT_EQ(quiver_binary_metadata_get_dimension(nullptr, 0, nullptr), QUIVER_ERROR);
    EXPECT_STREQ(quiver_get_last_error(), "Null argument: md");
}

TEST(BinaryCApiMetadata, NullArgsOnGetterOutParams) {
    quiver_binary_metadata_t* md = nullptr;
    ASSERT_EQ(quiver_binary_metadata_from_toml(VALID_TOML, &md), QUIVER_OK);

    EXPECT_EQ(quiver_binary_metadata_get_unit(md, nullptr), QUIVER_ERROR);
    EXPECT_STREQ(quiver_get_last_error(), "Null argument: out");

    EXPECT_EQ(quiver_binary_metadata_get_version(md, nullptr), QUIVER_ERROR);
    EXPECT_STREQ(quiver_get_last_error(), "Null argument: out");

    EXPECT_EQ(quiver_binary_metadata_get_initial_datetime(md, nullptr), QUIVER_ERROR);
    EXPECT_STREQ(quiver_get_last_error(), "Null argument: out");

    EXPECT_EQ(quiver_binary_metadata_get_number_of_time_dimensions(md, nullptr), QUIVER_ERROR);
    EXPECT_STREQ(quiver_get_last_error(), "Null argument: out");

    EXPECT_EQ(quiver_binary_metadata_get_labels(md, nullptr, nullptr), QUIVER_ERROR);
    EXPECT_STREQ(quiver_get_last_error(), "Null argument: out");

    EXPECT_EQ(quiver_binary_metadata_get_dimension_count(md, nullptr), QUIVER_ERROR);
    EXPECT_STREQ(quiver_get_last_error(), "Null argument: out");

    EXPECT_EQ(quiver_binary_metadata_get_dimension(md, 0, nullptr), QUIVER_ERROR);
    EXPECT_STREQ(quiver_get_last_error(), "Null argument: out");

    EXPECT_EQ(quiver_binary_metadata_to_toml(md, nullptr), QUIVER_ERROR);
    EXPECT_STREQ(quiver_get_last_error(), "Null argument: out_toml");

    quiver_binary_metadata_free(md);
}

// ============================================================================
// Error cases -- Invalid inputs
// ============================================================================

TEST(BinaryCApiMetadata, InvalidToml) {
    quiver_binary_metadata_t* md = nullptr;
    EXPECT_EQ(quiver_binary_metadata_from_toml("not valid toml {{{", &md), QUIVER_ERROR);
    EXPECT_EQ(md, nullptr);
    std::string err = quiver_get_last_error();
    EXPECT_FALSE(err.empty());
}

TEST(BinaryCApiMetadata, InvalidFrequency) {
    const char* toml = R"(
version = "2"
dimensions = ["stage"]
dimension_sizes = [4]
time_dimensions = ["stage"]
frequencies = ["invalid_freq"]
initial_datetime = "2025-01-01T00:00:00"
unit = "MW"
labels = ["val"]
)";

    quiver_binary_metadata_t* md = nullptr;
    EXPECT_EQ(quiver_binary_metadata_from_toml(toml, &md), QUIVER_ERROR);
    EXPECT_EQ(md, nullptr);
    std::string err = quiver_get_last_error();
    EXPECT_NE(err.find("invalid_freq"), std::string::npos);
}

TEST(BinaryCApiMetadata, InvalidInitialDatetime) {
    const char* toml = R"(
version = "2"
dimensions = ["row"]
dimension_sizes = [3]
time_dimensions = []
frequencies = []
initial_datetime = "not-a-date"
unit = "MW"
labels = ["val"]
)";

    quiver_binary_metadata_t* md = nullptr;
    EXPECT_EQ(quiver_binary_metadata_from_toml(toml, &md), QUIVER_ERROR);
    EXPECT_EQ(md, nullptr);
    std::string err = quiver_get_last_error();
    EXPECT_NE(err.find("not-a-date"), std::string::npos);
}

// ============================================================================
// Free function validation
// ============================================================================

TEST(BinaryCApiMetadata, FreeStringArrayNull) {
    EXPECT_EQ(quiver_database_free_string_array(nullptr, 0), QUIVER_OK);
}

TEST(BinaryCApiMetadata, FreeStringArrayExplicit) {
    const char* toml = R"(
version = "2"
dimensions = ["row"]
dimension_sizes = [3]
time_dimensions = []
frequencies = []
initial_datetime = "2025-01-01T00:00:00"
unit = "MW"
labels = ["a", "b", "c"]
)";

    quiver_binary_metadata_t* md = nullptr;
    ASSERT_EQ(quiver_binary_metadata_from_toml(toml, &md), QUIVER_OK);

    char** out_labels = nullptr;
    size_t count = 0;
    EXPECT_EQ(quiver_binary_metadata_get_labels(md, &out_labels, &count), QUIVER_OK);
    ASSERT_EQ(count, 3u);
    EXPECT_STREQ(out_labels[0], "a");
    EXPECT_STREQ(out_labels[1], "b");
    EXPECT_STREQ(out_labels[2], "c");
    EXPECT_EQ(quiver_database_free_string_array(out_labels, count), QUIVER_OK);

    quiver_binary_metadata_free(md);
}

TEST(BinaryCApiMetadata, FreeDimensionNull) {
    EXPECT_EQ(quiver_binary_metadata_free_dimension(nullptr), QUIVER_ERROR);
    EXPECT_STREQ(quiver_get_last_error(), "Null argument: dim");
}

// ============================================================================
// Time dimension -- all frequencies
// ============================================================================

TEST(BinaryCApiMetadata, AllTimeFrequencies) {
    struct FreqTest {
        const char* name;
        quiver_time_frequency_t expected;
    };
    FreqTest cases[] = {
        {"yearly", QUIVER_TIME_FREQUENCY_YEARLY},
        {"monthly", QUIVER_TIME_FREQUENCY_MONTHLY},
        {"weekly", QUIVER_TIME_FREQUENCY_WEEKLY},
        {"daily", QUIVER_TIME_FREQUENCY_DAILY},
        {"hourly", QUIVER_TIME_FREQUENCY_HOURLY},
    };

    for (const auto& tc : cases) {
        SCOPED_TRACE(tc.name);
        // A lone time dimension is the outermost one, so its size is unconstrained for every frequency.
        const std::string toml = std::string(R"(
version = "2"
dimensions = ["t"]
dimension_sizes = [10]
time_dimensions = ["t"]
frequencies = [")") + tc.name + R"("]
initial_datetime = "2025-01-01T00:00:00"
unit = "MW"
labels = ["val"]
)";

        quiver_binary_metadata_t* md = nullptr;
        ASSERT_EQ(quiver_binary_metadata_from_toml(toml.c_str(), &md), QUIVER_OK);

        quiver_dimension_t dim = {};
        EXPECT_EQ(quiver_binary_metadata_get_dimension(md, 0, &dim), QUIVER_OK);
        EXPECT_EQ(dim.is_time_dimension, 1);
        EXPECT_EQ(dim.time_properties.frequency, tc.expected);
        quiver_binary_metadata_free_dimension(&dim);
        quiver_binary_metadata_free(md);
    }
}

// ============================================================================
// Multiple dimensions
// ============================================================================

TEST(BinaryCApiMetadata, MultipleDimensions) {
    const char* toml = R"(
version = "2"
dimensions = ["x", "y", "z"]
dimension_sizes = [10, 20, 30]
time_dimensions = []
frequencies = []
initial_datetime = "2025-01-01T00:00:00"
unit = "MW"
labels = ["val"]
)";

    quiver_binary_metadata_t* md = nullptr;
    ASSERT_EQ(quiver_binary_metadata_from_toml(toml, &md), QUIVER_OK);

    size_t count = 0;
    EXPECT_EQ(quiver_binary_metadata_get_dimension_count(md, &count), QUIVER_OK);
    EXPECT_EQ(count, 3u);

    int64_t num_time = -1;
    EXPECT_EQ(quiver_binary_metadata_get_number_of_time_dimensions(md, &num_time), QUIVER_OK);
    EXPECT_EQ(num_time, 0);

    const char* expected_names[] = {"x", "y", "z"};
    int64_t expected_sizes[] = {10, 20, 30};

    for (size_t i = 0; i < 3; ++i) {
        quiver_dimension_t dim = {};
        EXPECT_EQ(quiver_binary_metadata_get_dimension(md, i, &dim), QUIVER_OK);
        EXPECT_STREQ(dim.name, expected_names[i]);
        EXPECT_EQ(dim.size, expected_sizes[i]);
        EXPECT_EQ(dim.is_time_dimension, 0);
        quiver_binary_metadata_free_dimension(&dim);
    }

    quiver_binary_metadata_free(md);
}

TEST(BinaryCApiMetadata, MixedDimensionsAndTimeDimensions) {
    const char* toml = R"(
version = "2"
dimensions = ["stage", "scenario"]
dimension_sizes = [4, 5]
time_dimensions = ["stage"]
frequencies = ["monthly"]
initial_datetime = "2025-01-01T00:00:00"
unit = "MW"
labels = ["val"]
)";

    quiver_binary_metadata_t* md = nullptr;
    ASSERT_EQ(quiver_binary_metadata_from_toml(toml, &md), QUIVER_OK);

    size_t count = 0;
    EXPECT_EQ(quiver_binary_metadata_get_dimension_count(md, &count), QUIVER_OK);
    EXPECT_EQ(count, 2u);

    quiver_dimension_t dim0 = {};
    EXPECT_EQ(quiver_binary_metadata_get_dimension(md, 0, &dim0), QUIVER_OK);
    EXPECT_STREQ(dim0.name, "stage");
    EXPECT_EQ(dim0.is_time_dimension, 1);
    EXPECT_EQ(dim0.time_properties.frequency, QUIVER_TIME_FREQUENCY_MONTHLY);
    quiver_binary_metadata_free_dimension(&dim0);

    quiver_dimension_t dim1 = {};
    EXPECT_EQ(quiver_binary_metadata_get_dimension(md, 1, &dim1), QUIVER_OK);
    EXPECT_STREQ(dim1.name, "scenario");
    EXPECT_EQ(dim1.is_time_dimension, 0);
    quiver_binary_metadata_free_dimension(&dim1);

    quiver_binary_metadata_free(md);
}

// ============================================================================
// From Element -- error cases
// ============================================================================

TEST(BinaryCApiMetadata, FromElementNullArgs) {
    EXPECT_EQ(quiver_binary_metadata_from_element(nullptr, nullptr), QUIVER_ERROR);
    EXPECT_STREQ(quiver_get_last_error(), "Null argument: el");
}

TEST(BinaryCApiMetadata, FromElementMissingRequiredField) {
    quiver_element_t* el = nullptr;
    ASSERT_EQ(quiver_element_create(&el), QUIVER_OK);

    // Only set version, missing dimensions, dimension_sizes, etc.
    quiver_element_set_string(el, "version", "2");

    quiver_binary_metadata_t* md = nullptr;
    EXPECT_EQ(quiver_binary_metadata_from_element(el, &md), QUIVER_ERROR);
    std::string err = quiver_get_last_error();
    EXPECT_NE(err.find("Cannot from_element"), std::string::npos);

    quiver_element_destroy(el);
}

TEST(BinaryCApiMetadata, FromElementDimensionSizesCountMismatch) {
    quiver_element_t* el = nullptr;
    ASSERT_EQ(quiver_element_create(&el), QUIVER_OK);
    quiver_element_set_string(el, "version", "2");
    quiver_element_set_string(el, "initial_datetime", "2025-01-01T00:00:00");
    quiver_element_set_string(el, "unit", "MW");
    const char* dims[] = {"row", "col"};
    quiver_element_set_array_string(el, "dimensions", dims, 2, nullptr);
    int64_t sizes[] = {3};
    quiver_element_set_array_integer(el, "dimension_sizes", sizes, 1, nullptr);
    const char* labels[] = {"val"};
    quiver_element_set_array_string(el, "labels", labels, 1, nullptr);

    quiver_binary_metadata_t* md = nullptr;
    EXPECT_EQ(quiver_binary_metadata_from_element(el, &md), QUIVER_ERROR);
    EXPECT_EQ(md, nullptr);
    EXPECT_STREQ(
        quiver_get_last_error(),
        "Cannot from_element: dimension_sizes count (1) does not match dimensions count (2)"
    );

    quiver_element_destroy(el);
}

TEST(BinaryCApiMetadata, FromTomlFrequenciesCountMismatch) {
    const char* toml = R"(
version = "2"
dimensions = ["stage", "block"]
dimension_sizes = [4, 31]
time_dimensions = ["stage", "block"]
initial_datetime = "2025-01-01T00:00:00"
unit = "MW"
labels = ["val"]
)";
    quiver_binary_metadata_t* md = nullptr;
    EXPECT_EQ(quiver_binary_metadata_from_toml(toml, &md), QUIVER_ERROR);
    EXPECT_EQ(md, nullptr);
    EXPECT_STREQ(
        quiver_get_last_error(),
        "Cannot from_toml_content: frequencies count (0) does not match time_dimensions count (2)"
    );
}

TEST(BinaryCApiMetadata, FromTomlMissingKeyNamesTheKey) {
    const char* toml = R"(
version = "2"
dimensions = ["row"]
dimension_sizes = [3]
initial_datetime = "2025-01-01T00:00:00"
labels = ["val"]
)";
    quiver_binary_metadata_t* md = nullptr;
    EXPECT_EQ(quiver_binary_metadata_from_toml(toml, &md), QUIVER_ERROR);
    EXPECT_EQ(md, nullptr);
    EXPECT_STREQ(quiver_get_last_error(), "Cannot from_toml_content: missing key 'unit'");
}

TEST(BinaryCApiMetadata, FromTomlWrongTypedEntry) {
    const char* toml = R"(
version = "2"
dimensions = ["row", "col"]
dimension_sizes = [3, "2"]
initial_datetime = "2025-01-01T00:00:00"
unit = "MW"
labels = ["val"]
)";
    quiver_binary_metadata_t* md = nullptr;
    EXPECT_EQ(quiver_binary_metadata_from_toml(toml, &md), QUIVER_ERROR);
    EXPECT_EQ(md, nullptr);
    EXPECT_STREQ(quiver_get_last_error(), "Cannot from_toml_content: array 'dimension_sizes' must contain integers");
}

// ============================================================================
// Time dimension chaining
// ============================================================================

TEST(BinaryCApiMetadata, TimeDimensionsChainToPreviousTimeDimension) {
    const char* toml = R"(
version = "2"
dimensions = ["month", "scenario", "day"]
dimension_sizes = [12, 3, 31]
time_dimensions = ["month", "day"]
frequencies = ["monthly", "daily"]
initial_datetime = "2025-03-15T00:00:00"
unit = "MW"
labels = ["val"]
)";

    quiver_binary_metadata_t* md = nullptr;
    ASSERT_EQ(quiver_binary_metadata_from_toml(toml, &md), QUIVER_OK);

    int64_t num_time = 0;
    EXPECT_EQ(quiver_binary_metadata_get_number_of_time_dimensions(md, &num_time), QUIVER_OK);
    EXPECT_EQ(num_time, 2);

    quiver_dimension_t month = {};
    EXPECT_EQ(quiver_binary_metadata_get_dimension(md, 0, &month), QUIVER_OK);
    EXPECT_EQ(month.time_properties.parent_dimension_index, -1);
    EXPECT_EQ(month.time_properties.initial_value, 1);  // the outermost time dimension starts at 1
    quiver_binary_metadata_free_dimension(&month);

    quiver_dimension_t day = {};
    EXPECT_EQ(quiver_binary_metadata_get_dimension(md, 2, &day), QUIVER_OK);
    EXPECT_EQ(day.time_properties.parent_dimension_index, 0);  // skips the non-time "scenario"
    EXPECT_EQ(day.time_properties.initial_value, 15);          // derived from initial_datetime
    quiver_binary_metadata_free_dimension(&day);

    quiver_binary_metadata_free(md);
}
