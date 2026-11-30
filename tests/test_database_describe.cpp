#include "test_utils.h"

#include <gtest/gtest.h>
#include <quiver/database.h>
#include <quiver/element.h>

#include <string>

namespace {

quiver::Database open(const std::string& schema) {
    return quiver::Database::from_schema(
        ":memory:",
        schema,
        {.read_only = false, .console_level = quiver::LogLevel::Off}
    );
}

bool contains(const std::string& haystack, const std::string& needle) {
    return haystack.find(needle) != std::string::npos;
}

}  // namespace

TEST(DatabaseDescribe, WholeDatabaseReport) {
    auto db = open(VALID_SCHEMA("describe_multi_group.sql"));
    db.create_element("Items", quiver::Element().set("label", std::string("a")));
    db.create_element("Items", quiver::Element().set("label", std::string("b")));

    auto report = db.describe();
    EXPECT_TRUE(contains(report, "Database: :memory:"));
    EXPECT_TRUE(contains(report, "Version: 0"));
    // Every collection appears, with element counts.
    EXPECT_TRUE(contains(report, "Collection: Configuration"));
    EXPECT_TRUE(contains(report, "Collection: Items (2 elements)"));
    // Structure of Items.
    EXPECT_TRUE(contains(report, "- priority (INTEGER)"));
    EXPECT_TRUE(contains(report, "Vectors:"));
    EXPECT_TRUE(contains(report, "Time Series:"));
    EXPECT_EQ(
        report,
        "Database: :memory:\nVersion: 0\n\n" + db.describe_collection("Configuration") + "\n" +
            db.describe_collection("Items")
    );
}

TEST(DatabaseDescribe, ThrowsWithoutSchema) {
    quiver::Database db(":memory:", {.read_only = false, .console_level = quiver::LogLevel::Off});
    EXPECT_THROW(db.describe(), std::runtime_error);
}

TEST(DatabaseDescribe, VectorsHeaderAppearsOnce) {
    auto output = open(VALID_SCHEMA("describe_multi_group.sql")).describe();

    // "Vectors:" header should appear exactly once
    size_t count = 0;
    size_t pos = 0;
    while ((pos = output.find("Vectors:", pos)) != std::string::npos) {
        ++count;
        pos += 8;
    }
    EXPECT_EQ(count, 1) << "Vectors: header should appear exactly once. Output:\n" << output;

    // Both vector groups should be listed
    EXPECT_NE(output.find("values"), std::string::npos) << "Missing vector group 'values'";
    EXPECT_NE(output.find("scores"), std::string::npos) << "Missing vector group 'scores'";
}

TEST(DatabaseDescribe, SetsHeaderAppearsOnce) {
    auto output = open(VALID_SCHEMA("describe_multi_group.sql")).describe();

    // "Sets:" header should appear exactly once
    size_t count = 0;
    size_t pos = 0;
    while ((pos = output.find("Sets:", pos)) != std::string::npos) {
        ++count;
        pos += 5;
    }
    EXPECT_EQ(count, 1) << "Sets: header should appear exactly once. Output:\n" << output;

    // Both set groups should be listed
    EXPECT_NE(output.find("tags"), std::string::npos) << "Missing set group 'tags'";
    EXPECT_NE(output.find("categories"), std::string::npos) << "Missing set group 'categories'";
}

TEST(DatabaseDescribe, TimeSeriesHeaderAppearsOnceWithBracketedDimension) {
    auto output = open(VALID_SCHEMA("describe_multi_group.sql")).describe();

    // "Time Series:" header should appear exactly once
    size_t count = 0;
    size_t pos = 0;
    while ((pos = output.find("Time Series:", pos)) != std::string::npos) {
        ++count;
        pos += 12;
    }
    EXPECT_EQ(count, 1) << "Time Series: header should appear exactly once. Output:\n" << output;

    // Dimension column should be in brackets
    EXPECT_NE(output.find("[date_time]"), std::string::npos)
        << "Expected dimension column [date_time] in brackets. Output:\n"
        << output;
    EXPECT_NE(output.find("[date_recorded]"), std::string::npos)
        << "Expected dimension column [date_recorded] in brackets. Output:\n"
        << output;
}

TEST(DatabaseDescribe, ScalarOrderMatchesSchema) {
    auto output = open(VALID_SCHEMA("describe_multi_group.sql")).describe();

    // In the Items collection scalars, the schema defines: id, label, priority, weight
    // The 'id' should appear before 'label', 'label' before 'priority', 'priority' before 'weight'
    auto id_pos = output.find("    - id ");
    auto label_pos = output.find("    - label ");
    auto priority_pos = output.find("    - priority ");
    auto weight_pos = output.find("    - weight ");

    ASSERT_NE(id_pos, std::string::npos) << "Missing 'id' scalar";
    ASSERT_NE(label_pos, std::string::npos) << "Missing 'label' scalar";
    ASSERT_NE(priority_pos, std::string::npos) << "Missing 'priority' scalar";
    ASSERT_NE(weight_pos, std::string::npos) << "Missing 'weight' scalar";

    EXPECT_LT(id_pos, label_pos) << "id should appear before label";
    EXPECT_LT(label_pos, priority_pos) << "label should appear before priority";
    EXPECT_LT(priority_pos, weight_pos) << "priority should appear before weight";
}

TEST(DatabaseDescribe, NoCategoryHeaderWhenEmpty) {
    // basic.sql has no vectors, sets, or time series
    auto output = open(VALID_SCHEMA("basic.sql")).describe();

    EXPECT_EQ(output.find("Vectors:"), std::string::npos)
        << "Vectors: header should not appear when no vectors exist. Output:\n"
        << output;
    EXPECT_EQ(output.find("Sets:"), std::string::npos) << "Sets: header should not appear when no sets exist. Output:\n"
                                                       << output;
    EXPECT_EQ(output.find("Time Series:"), std::string::npos)
        << "Time Series: header should not appear when no time series exist. Output:\n"
        << output;
}

TEST(DatabaseDescribe, DescribeCollection) {
    auto db = open(VALID_SCHEMA("describe_multi_group.sql"));
    auto report = db.describe_collection("Items");

    EXPECT_TRUE(contains(report, "Collection: Items (0 elements)"));
    EXPECT_TRUE(contains(report, "- label (TEXT)"));
    EXPECT_TRUE(contains(report, "values"));
    EXPECT_TRUE(contains(report, "[date_time]"));  // time-series dimension column, bracketed
    // describe_collection reports only that collection.
    EXPECT_FALSE(contains(report, "Collection: Configuration"));
}

TEST(DatabaseDescribe, DescribeCollectionNotFound) {
    auto db = open(VALID_SCHEMA("describe_multi_group.sql"));
    EXPECT_THROW(db.describe_collection("Nope"), std::runtime_error);
}

TEST(DatabaseDescribe, CollectionIncludesStructureAndStatistics) {
    auto db = open(VALID_SCHEMA("all_types.sql"));
    db.create_element(
        "AllTypes",
        quiver::Element()
            .set("label", std::string("a"))
            .set("some_integer", static_cast<int64_t>(1))
            .set("some_float", 1.5)
            .set("some_text", std::string("x"))
            .set("code", std::vector<int64_t>{10, 20})
    );
    db.create_element(
        "AllTypes",
        quiver::Element()
            .set("label", std::string("b"))
            .set("some_integer", static_cast<int64_t>(1))
            .set("some_float", 2.5)
    );
    db.create_element(
        "AllTypes",
        quiver::Element().set("label", std::string("c")).set("some_integer", static_cast<int64_t>(5))
    );

    auto report = db.describe_collection("AllTypes");
    EXPECT_TRUE(contains(report, "Collection: AllTypes (3 elements)"));
    // Integer scalar gets a value distribution; nulls are counted.
    EXPECT_TRUE(contains(report, "some_integer (INTEGER); 3 non-null, 0 null; values {1: 2, 5: 1}\n"));
    // Primary keys, floats and text scalars never get a distribution.
    EXPECT_TRUE(contains(report, "id (INTEGER) PRIMARY KEY; 3 non-null, 0 null\n"));
    EXPECT_TRUE(contains(report, "label (TEXT) NOT NULL; 3 non-null, 0 null\n"));
    EXPECT_TRUE(contains(report, "some_float (REAL); 2 non-null, 1 null\n"));
    EXPECT_TRUE(contains(report, "some_text (TEXT); 1 non-null, 2 null\n"));
    // Group fill counts: only the first element has a 'codes' set.
    EXPECT_TRUE(contains(report, "codes: code(INTEGER); 1/3 non-empty\n"));
}

TEST(DatabaseDescribe, DistributionCardinalityBoundary) {
    {
        auto db = open(VALID_SCHEMA("all_types.sql"));
        for (int64_t i = 1; i <= 64; ++i) {
            db.create_element(
                "AllTypes",
                quiver::Element().set("label", "L" + std::to_string(i)).set("some_integer", i)
            );
        }
        EXPECT_TRUE(contains(db.describe_collection("AllTypes"), "63: 1, 64: 1}"));  // 64 distinct -> shown
    }
    {
        auto db = open(VALID_SCHEMA("all_types.sql"));
        for (int64_t i = 1; i <= 65; ++i) {
            db.create_element(
                "AllTypes",
                quiver::Element().set("label", "L" + std::to_string(i)).set("some_integer", i)
            );
        }
        EXPECT_FALSE(contains(db.describe_collection("AllTypes"), "values {"));  // 65 distinct -> omitted
    }
}

// A non-STRICT INTEGER column can hold TEXT and REAL cells; the value distribution counts only
// integers (they used to read back as codes 0 and 1).
TEST(DatabaseDescribe, DistributionSkipsNonIntegerCells) {
    const auto path = (std::filesystem::temp_directory_path() / "quiver_test_DescribeNonInteger.db").string();
    std::filesystem::remove(path);
    auto db = quiver::Database::from_schema(
        path,
        VALID_SCHEMA("non_strict_vector.sql"),
        {.read_only = false, .console_level = quiver::LogLevel::Off}
    );
    quiver::test::exec_sql(path, "INSERT INTO Items (label, code) VALUES ('a', 'not-a-number'), ('b', 1.5), ('c', 1)");
    EXPECT_TRUE(contains(db.describe_collection("Items"), "code (INTEGER); 3 non-null, 0 null; values {1: 1}\n"));
}

TEST(DatabaseDescribe, GroupCoverageCountsElementsInsteadOfRows) {
    const auto path = (std::filesystem::temp_directory_path() / "quiver_test_DescribeGroupCoverage.db").string();
    std::filesystem::remove(path);
    auto db = quiver::Database::from_schema(
        path,
        VALID_SCHEMA("collections.sql"),
        {.read_only = false, .console_level = quiver::LogLevel::Off}
    );
    auto id = db.create_element(
        "Collection",
        quiver::Element()
            .set("label", std::string("a"))
            .set("value_int", std::vector<int64_t>{10, 20})
            .set("tag", std::vector<std::string>{"x", "y"})
    );
    db.create_element("Collection", quiver::Element().set("label", std::string("b")));
    db.create_element("Collection", quiver::Element().set("label", std::string("c")));
    const auto id_text = std::to_string(id);
    quiver::test::exec_sql(
        path,
        "INSERT INTO Collection_time_series_data (id, date_time, value) VALUES (" + id_text + ", '2024-01-01', 1), (" +
            id_text + ", '2024-01-02', 2)"
    );

    auto report = db.describe_collection("Collection");
    EXPECT_TRUE(contains(report, "values: value_int(INTEGER), value_float(REAL); 1/3 non-empty\n"));
    EXPECT_TRUE(contains(report, "tags: tag(TEXT); 1/3 non-empty\n"));
    EXPECT_TRUE(contains(report, "data: [date_time], value(REAL); 1/3 non-empty\n"));
}

// Bracketed columns are exactly the time series' primary-key dimensions: a date_ value column is
// not bracketed, and a non-date key column (block) is.
TEST(DatabaseDescribe, TimeSeriesBracketsPrimaryKeyDimensionsOnly) {
    auto plant = open(VALID_SCHEMA("time_series_date_columns.sql")).describe_collection("Plant");
    EXPECT_TRUE(contains(plant, "- events: [date_time], date_approved(DATE_TIME), value(REAL); 0/0 non-empty\n"))
        << plant;

    auto resource = open(VALID_SCHEMA("multi_dim_time_series.sql")).describe_collection("Resource");
    EXPECT_TRUE(contains(resource, "- load: [date_time], [block], load(REAL), flag(INTEGER); 0/0 non-empty\n"))
        << resource;
}

// A foreign key shows on the referencing column (target and delete rule) and, the half a caller
// about to delete needs, on the referenced collection right under its header.
TEST(DatabaseDescribe, ReportsReferencesInBothDirections) {
    auto db = open(VALID_SCHEMA("describe_references.sql"));
    db.create_element("Plant", quiver::Element().set("label", std::string("p1")));
    db.create_element("Market", quiver::Element().set("label", std::string("m1")).set("plant_id", std::string("p1")));
    db.create_element(
        "ProcessInPlant",
        quiver::Element().set("label", std::string("x1")).set("plant_id", std::string("p1"))
    );

    auto market = db.describe_collection("Market");
    EXPECT_TRUE(contains(market, "- plant_id (INTEGER) references Plant, on delete set null; 1 non-null, 0 null"))
        << market;
    EXPECT_FALSE(contains(market, "Referenced by")) << market;

    auto process = db.describe_collection("ProcessInPlant");
    EXPECT_TRUE(
        contains(process, "- plant_id (INTEGER) NOT NULL references Plant, on delete cascade; 1 non-null, 0 null")
    ) << process;

    auto plant = db.describe_collection("Plant");
    EXPECT_TRUE(plant.starts_with(
        "Collection: Plant (1 element)\n"
        "  Referenced by: Market.plant_id (on delete set null), ProcessInPlant.plant_id (on delete cascade)\n"
        "  Scalars:\n"
    )) << plant;
}

// Group-table references are listed under their table name; a group's `id` link to its own
// element is not a reference, and group lines themselves stay unchanged.
TEST(DatabaseDescribe, ReferencedByListsGroupTablesNotParentLinks) {
    auto db = open(VALID_SCHEMA("relations.sql"));

    auto parent = db.describe_collection("Parent");
    EXPECT_TRUE(contains(
        parent,
        "  Referenced by: Child.parent_id (on delete set null), Child_set_mentors.mentor_id (on delete cascade), "
        "Child_set_parents.parent_ref (on delete cascade), Child_time_series_events.sponsor_id (on delete set null), "
        "Child_vector_refs.parent_ref (on delete set null)\n"
    )) << parent;

    auto child = db.describe_collection("Child");
    EXPECT_TRUE(contains(child, "  Referenced by: Child.sibling_id (on delete set null)\n")) << child;
    EXPECT_TRUE(contains(child, "- sibling_id (INTEGER) references Child, on delete set null; 0 non-null, 0 null\n"))
        << child;
    EXPECT_TRUE(contains(child, "- refs: parent_ref(INTEGER); 0/0 non-empty\n")) << child;
}

TEST(DatabaseDescribe, ReportsEveryScalarConstraintUsingDeclaredTargetNames) {
    auto db = open(VALID_SCHEMA("describe_reference_constraints.sql"));
    const auto meter = db.describe_collection("Meter");
    const auto start = meter.find("- shared_id (INTEGER)");
    ASSERT_NE(start, std::string::npos) << meter;
    const auto scalar = meter.substr(start, meter.find('\n', start) - start);
    EXPECT_TRUE(contains(scalar, "references Plant, on delete set null")) << scalar;
    EXPECT_TRUE(contains(scalar, "references Site, on delete cascade")) << scalar;

    const auto plant = db.describe_collection("Plant");
    EXPECT_TRUE(contains(plant, "  Referenced by: Meter.shared_id (on delete set null)\n")) << plant;
    const auto site = db.describe_collection("Site");
    EXPECT_TRUE(contains(site, "Meter.shared_id (on delete cascade)")) << site;
}

TEST(DatabaseDescribe, ReferencedByIncludesGeneratedColumns) {
    auto db = open(VALID_SCHEMA("describe_reference_constraints.sql"));
    const auto site_id = db.create_element("Site", quiver::Element().set("label", "s"));
    db.create_element("Meter", quiver::Element().set("label", "m").set("external_id", site_id));

    const auto site = db.describe_collection("Site");
    EXPECT_TRUE(contains(
        site,
        "  Referenced by: Meter.site_id (on delete cascade), Meter.shared_id (on delete cascade), "
        "Meter_vector_samples.id (on delete cascade)\n"
    )) << site;
    db.delete_element("Site", site_id);
    EXPECT_EQ(db.number_of_elements("Meter"), 0);
}

TEST(DatabaseDescribe, ReferencedByOmitsOnlyTheGroupOwnerPrimaryKeyLink) {
    auto db = open(VALID_SCHEMA("describe_reference_constraints.sql"));
    const auto site = db.describe_collection("Site");
    EXPECT_TRUE(contains(site, "Meter_vector_samples.id (on delete cascade)")) << site;

    // The group's id also references Meter.external_id and participates in (id, category_id).
    const auto meter = db.describe_collection("Meter");
    EXPECT_TRUE(contains(
        meter,
        "  Referenced by: Meter_vector_samples.id (on delete cascade), Meter_vector_samples.id (on delete cascade), "
        "Meter_vector_samples.category_id (on delete cascade)\n"
    )) << meter;
}
