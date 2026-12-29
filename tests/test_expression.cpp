#include <gtest/gtest.h>
#include <quiver/binary/binary_file.h>
#include <quiver/binary/binary_metadata.h>
#include <quiver/binary/iteration.h>
#include <quiver/element.h>
#include <quiver/expression/expression.h>

#include <chrono>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <functional>
#include <memory>
#include <stdexcept>
#include <string>
#include <type_traits>
#include <unordered_map>
#include <vector>

using namespace quiver;
namespace fs = std::filesystem;

class ExpressionFixture : public ::testing::Test {
protected:
    void SetUp() override {
        path_a = (fs::temp_directory_path() / "quiver_expr_a").string();
        path_b = (fs::temp_directory_path() / "quiver_expr_b").string();
        path_c = (fs::temp_directory_path() / "quiver_expr_c").string();
        path_out = (fs::temp_directory_path() / "quiver_expr_out").string();
        path_out2 = (fs::temp_directory_path() / "quiver_expr_out2").string();
        // Clean up any leftover artifacts from a previous run before each test.
        cleanup();
    }

    void TearDown() override {
        cleanup();
    }

    void cleanup() {
        for (const auto& p : {path_a, path_b, path_c, path_out, path_out2}) {
            for (auto ext : {".parquet", ".toml"}) {
                auto full = p + ext;
                if (fs::exists(full)) {
                    fs::remove(full);
                }
            }
        }
    }

    std::string path_a, path_b, path_c, path_out, path_out2;

    static BinaryMetadata make_simple_metadata() {
        return BinaryMetadata::from_element(
            Element()
                .set("version", "2")
                .set("initial_datetime", "2025-01-01T00:00:00")
                .set("unit", "MW")
                .set("dimensions", {"row", "col"})
                .set("dimension_sizes", {3, 2})
                .set("labels", {"val1", "val2"})
        );
    }

    // 3 x 2 (row, col) metadata with a single label.
    static BinaryMetadata make_single_label_metadata(const char* label, const char* unit = "MW") {
        return BinaryMetadata::from_element(
            Element()
                .set("version", "2")
                .set("initial_datetime", "2025-01-01T00:00:00")
                .set("unit", unit)
                .set("dimensions", {"row", "col"})
                .set("dimension_sizes", {3, 2})
                .set("labels", {label})
        );
    }

    static void write_binary(
        const std::string& path,
        const BinaryMetadata& meta,
        std::function<double(const std::vector<int64_t>& dims, size_t label_idx)> fill
    ) {
        auto writer = BinaryFile::open_file(path, 'w', meta);
        std::vector<int64_t> dims = first_dimensions(meta);
        std::vector<double> row(meta.labels.size());
        for (;;) {
            for (size_t k = 0; k < row.size(); ++k) {
                row[k] = fill(dims, k);
            }
            std::unordered_map<std::string, int64_t> dim_map;
            for (size_t i = 0; i < meta.dimensions.size(); ++i) {
                dim_map[meta.dimensions[i].name] = dims[i];
            }
            writer.write(row, dim_map);
            auto nxt = next_dimensions(meta, dims);
            if (!nxt) {
                break;
            }
            dims = std::move(*nxt);
        }
    }

    static std::vector<double> read_all_cells(const std::string& path) {
        auto reader = BinaryFile::open_file(path, 'r');
        const auto& meta = reader.get_metadata();
        std::vector<double> out;
        std::vector<int64_t> dims = first_dimensions(meta);
        for (;;) {
            std::unordered_map<std::string, int64_t> dim_map;
            for (size_t i = 0; i < meta.dimensions.size(); ++i) {
                dim_map[meta.dimensions[i].name] = dims[i];
            }
            auto cell = reader.read(dim_map, true);
            out.insert(out.end(), cell.begin(), cell.end());
            auto nxt = next_dimensions(meta, dims);
            if (!nxt) {
                break;
            }
            dims = std::move(*nxt);
        }
        return out;
    }
};

namespace {

// Wraps an Expression and records every node() call, to pin how often and in which order the
// operators and methods evaluate their operands.
class CountingExpression final : public AbstractExpression {
public:
    CountingExpression(Expression inner, std::string name, std::vector<std::string>& calls)
        : inner_(std::move(inner)), name_(std::move(name)), calls_(calls) {}

    std::shared_ptr<ExpressionNode> node() const override {
        calls_.push_back(name_);
        return inner_.node();
    }

private:
    Expression inner_;
    std::string name_;
    std::vector<std::string>& calls_;
};

void expect_cells(const std::vector<double>& got, const std::vector<double>& want) {
    ASSERT_EQ(got.size(), want.size());
    for (size_t i = 0; i < got.size(); ++i) {
        EXPECT_DOUBLE_EQ(got[i], want[i]) << " at index " << i;
    }
}

void expect_save_collision(const std::function<void()>& save) {
    try {
        save();
        FAIL() << "expected a collision error";
    } catch (const std::runtime_error& e) {
        EXPECT_NE(std::string(e.what()).find("Cannot save: output path collides with input file"), std::string::npos)
            << e.what();
    }
}

}  // namespace

TEST_F(ExpressionFixture, IdentityFile) {
    auto md = make_simple_metadata();
    write_binary(path_a, md, [](const std::vector<int64_t>& dims, size_t k) {
        return static_cast<double>(dims[0] * 100 + dims[1] * 10 + static_cast<int64_t>(k));
    });

    auto a = BinaryFile::open_file(path_a, 'r');
    Expression e(a);
    e.save(path_out);

    auto orig = read_all_cells(path_a);
    auto copy = read_all_cells(path_out);
    ASSERT_EQ(orig.size(), copy.size());
    for (size_t i = 0; i < orig.size(); ++i) {
        EXPECT_DOUBLE_EQ(orig[i], copy[i]);
    }
}

TEST_F(ExpressionFixture, SaveProducesReadableFile) {
    auto md = make_simple_metadata();
    write_binary(path_a, md, [](const std::vector<int64_t>&, size_t) { return 1.0; });
    auto a = BinaryFile::open_file(path_a, 'r');
    Expression e(a);
    e.save(path_out);

    auto reopened = BinaryFile::open_file(path_out, 'r');
    const auto& m = reopened.get_metadata();
    EXPECT_EQ(m.unit, "MW");
    EXPECT_EQ(m.dimensions.size(), 2u);
    EXPECT_EQ(m.dimensions[0].name, "row");
    EXPECT_EQ(m.dimensions[0].size, 3);
    EXPECT_EQ(m.dimensions[1].name, "col");
    EXPECT_EQ(m.dimensions[1].size, 2);
    EXPECT_EQ(m.labels.size(), 2u);
}

TEST_F(ExpressionFixture, SaveOpenedTwiceProducesSameOutput) {
    auto md = make_simple_metadata();
    write_binary(path_a, md, [](const std::vector<int64_t>& dims, size_t k) {
        return static_cast<double>(dims[0] + dims[1] + static_cast<int64_t>(k));
    });
    auto a = BinaryFile::open_file(path_a, 'r');
    Expression e(a);
    e.save(path_out);
    e.save(path_out2);

    auto v1 = read_all_cells(path_out);
    auto v2 = read_all_cells(path_out2);
    ASSERT_EQ(v1.size(), v2.size());
    for (size_t i = 0; i < v1.size(); ++i) {
        EXPECT_DOUBLE_EQ(v1[i], v2[i]);
    }
}

TEST_F(ExpressionFixture, SelfSaveCollisionThrows) {
    auto md = make_simple_metadata();
    write_binary(path_a, md, [](const std::vector<int64_t>& dims, size_t k) {
        return static_cast<double>(dims[0] * 1000 + dims[1] * 10 + static_cast<int64_t>(k));
    });

    // Snapshot the input file's bytes BEFORE the throw. All of them: a re-created file has the same
    // size and the same leading bytes (the dimension columns), only its values turn to NaN.
    auto read_bytes = [&] {
        std::ifstream in(path_a + ".parquet", std::ios::binary);
        return std::string(std::istreambuf_iterator<char>(in), {});
    };
    const auto bytes_before = read_bytes();
    ASSERT_FALSE(bytes_before.empty());

    auto a = BinaryFile::open_file(path_a, 'r');
    Expression e(a);
    EXPECT_THROW(e.save(path_a), std::runtime_error);

    // After the throw the bytes must be unchanged. The collision check must reject BEFORE
    // BinaryFile::open_file('w', ...) re-creates the file.
    EXPECT_EQ(bytes_before, read_bytes());
}

TEST_F(ExpressionFixture, SelfSaveCollisionThrowsWithCanonicalizedPath) {
    auto md = make_simple_metadata();
    write_binary(path_a, md, [](const std::vector<int64_t>&, size_t) { return 42.0; });

    auto a = BinaryFile::open_file(path_a, 'r');
    Expression e(a);

    // Build a non-canonical reference to the same file (path with redundant "./").
    // weakly_canonical normalizes both this and path_a to the same canonical form.
    auto alt = (fs::temp_directory_path() / "." / "quiver_expr_a").string();
    EXPECT_THROW(e.save(alt), std::runtime_error);
    EXPECT_TRUE(fs::exists(path_a + ".parquet"));  // input still exists, not wiped
}

TEST_F(ExpressionFixture, AddTwoFiles) {
    auto md = make_simple_metadata();
    write_binary(path_a, md, [](const std::vector<int64_t>& dims, size_t k) {
        return static_cast<double>(dims[0] * 10 + dims[1] + static_cast<int64_t>(k));
    });
    write_binary(path_b, md, [](const std::vector<int64_t>& dims, size_t k) {
        return static_cast<double>(dims[0] * 100 + dims[1] * 5 + static_cast<int64_t>(k) * 2);
    });
    auto a = BinaryFile::open_file(path_a, 'r');
    auto b = BinaryFile::open_file(path_b, 'r');
    Expression e = Expression(a) + Expression(b);
    e.save(path_out);

    auto va = read_all_cells(path_a);
    auto vb = read_all_cells(path_b);
    auto vo = read_all_cells(path_out);
    ASSERT_EQ(va.size(), vo.size());
    for (size_t i = 0; i < va.size(); ++i) {
        EXPECT_DOUBLE_EQ(vo[i], va[i] + vb[i]);
    }
}

TEST_F(ExpressionFixture, Chained) {
    auto md = make_simple_metadata();
    write_binary(path_a, md, [](const std::vector<int64_t>& dims, size_t k) {
        return static_cast<double>(dims[0] + dims[1] + static_cast<int64_t>(k));
    });
    write_binary(path_b, md, [](const std::vector<int64_t>& dims, size_t k) {
        return static_cast<double>(dims[0] * 2 + dims[1] + static_cast<int64_t>(k));
    });
    write_binary(path_c, md, [](const std::vector<int64_t>& dims, size_t k) {
        return static_cast<double>(dims[0] + dims[1] * 2 + static_cast<int64_t>(k));
    });
    auto a = BinaryFile::open_file(path_a, 'r');
    auto b = BinaryFile::open_file(path_b, 'r');
    auto c = BinaryFile::open_file(path_c, 'r');
    Expression e = (Expression(a) + Expression(b) - Expression(c)) / 2.0;
    e.save(path_out);

    auto va = read_all_cells(path_a);
    auto vb = read_all_cells(path_b);
    auto vc = read_all_cells(path_c);
    auto vo = read_all_cells(path_out);
    ASSERT_EQ(va.size(), vo.size());
    for (size_t i = 0; i < va.size(); ++i) {
        EXPECT_DOUBLE_EQ(vo[i], (va[i] + vb[i] - vc[i]) / 2.0);
    }
}

TEST_F(ExpressionFixture, ScalarBroadcastAddRight) {
    auto md = make_simple_metadata();
    write_binary(path_a, md, [](const std::vector<int64_t>& dims, size_t k) {
        return static_cast<double>(dims[0] * 100 + dims[1] * 10 + static_cast<int64_t>(k));
    });
    auto a = BinaryFile::open_file(path_a, 'r');
    Expression e = Expression(a) + 2.0;
    e.save(path_out);

    auto va = read_all_cells(path_a);
    auto vo = read_all_cells(path_out);
    ASSERT_EQ(va.size(), vo.size());
    for (size_t i = 0; i < va.size(); ++i) {
        EXPECT_DOUBLE_EQ(vo[i], va[i] + 2.0);
    }
}

TEST_F(ExpressionFixture, SamePathTwice) {
    auto md = make_simple_metadata();
    write_binary(path_a, md, [](const std::vector<int64_t>& dims, size_t k) {
        return static_cast<double>(dims[0] * 10 + static_cast<int64_t>(k));
    });
    auto a1 = BinaryFile::open_file(path_a, 'r');
    auto a2 = BinaryFile::open_file(path_a, 'r');
    Expression e = Expression(a1) + Expression(a2);  // each ExpressionFile opens independently
    e.save(path_out);

    auto va = read_all_cells(path_a);
    auto vo = read_all_cells(path_out);
    ASSERT_EQ(va.size(), vo.size());
    for (size_t i = 0; i < va.size(); ++i) {
        EXPECT_DOUBLE_EQ(vo[i], 2.0 * va[i]);
    }
}

TEST_F(ExpressionFixture, MismatchedShapesThrows) {
    auto md_a = BinaryMetadata::from_element(
        Element()
            .set("version", "2")
            .set("initial_datetime", "2025-01-01T00:00:00")
            .set("unit", "MW")
            .set("dimensions", {"row", "col"})
            .set("dimension_sizes", {3, 2})
            .set("labels", {"val1", "val2"})
    );
    auto md_b = BinaryMetadata::from_element(
        Element()
            .set("version", "2")
            .set("initial_datetime", "2025-01-01T00:00:00")
            .set("unit", "MW")
            .set("dimensions", {"row", "col"})
            .set("dimension_sizes", {4, 2})
            .set("labels", {"val1", "val2"})
    );
    write_binary(path_a, md_a, [](const std::vector<int64_t>&, size_t) { return 1.0; });
    write_binary(path_b, md_b, [](const std::vector<int64_t>&, size_t) { return 1.0; });
    auto a = BinaryFile::open_file(path_a, 'r');
    auto b = BinaryFile::open_file(path_b, 'r');
    EXPECT_THROW({ auto e = Expression(a) + Expression(b); }, std::runtime_error);
}

TEST_F(ExpressionFixture, UnitMismatchThrows) {
    auto md_a = BinaryMetadata::from_element(
        Element()
            .set("version", "2")
            .set("initial_datetime", "2025-01-01T00:00:00")
            .set("unit", "MW")
            .set("dimensions", {"row", "col"})
            .set("dimension_sizes", {3, 2})
            .set("labels", {"val1", "val2"})
    );
    auto md_b = BinaryMetadata::from_element(
        Element()
            .set("version", "2")
            .set("initial_datetime", "2025-01-01T00:00:00")
            .set("unit", "GWh")
            .set("dimensions", {"row", "col"})
            .set("dimension_sizes", {3, 2})
            .set("labels", {"val1", "val2"})
    );
    write_binary(path_a, md_a, [](const std::vector<int64_t>&, size_t) { return 1.0; });
    write_binary(path_b, md_b, [](const std::vector<int64_t>&, size_t) { return 1.0; });
    auto a = BinaryFile::open_file(path_a, 'r');
    auto b = BinaryFile::open_file(path_b, 'r');
    EXPECT_THROW({ auto e = Expression(a) + Expression(b); }, std::runtime_error);
}

TEST_F(ExpressionFixture, TimePropertiesMismatchThrows) {
    // Same dim "block" with same size on both sides, but lhs treats it as a (monthly)
    // time dim while rhs treats it as a regular non-time dim. The validator fires the
    // "is a time dimension on lhs but not on rhs" branch — a controlled mismatch
    // we can express via from_element without running into engine constraints on
    // mixed inner-time-dim frequencies (e.g., weekly inside monthly is unsupported).
    auto md_a = BinaryMetadata::from_element(
        Element()
            .set("version", "2")
            .set("initial_datetime", "2025-01-01T00:00:00")
            .set("unit", "MW")
            .set("dimensions", {"scenario", "block"})
            .set("dimension_sizes", {3, 12})
            .set("time_dimensions", {"block"})
            .set("frequencies", {"monthly"})
            .set("labels", {"v1", "v2"})
    );
    auto md_b = BinaryMetadata::from_element(
        Element()
            .set("version", "2")
            .set("initial_datetime", "2025-01-01T00:00:00")
            .set("unit", "MW")
            .set("dimensions", {"scenario", "block"})  // no time_dimensions
            .set("dimension_sizes", {3, 12})
            .set("labels", {"v1", "v2"})
    );
    write_binary(path_a, md_a, [](const std::vector<int64_t>&, size_t) { return 1.0; });
    write_binary(path_b, md_b, [](const std::vector<int64_t>&, size_t) { return 1.0; });
    auto a = BinaryFile::open_file(path_a, 'r');
    auto b = BinaryFile::open_file(path_b, 'r');
    EXPECT_THROW({ auto e = Expression(a) + Expression(b); }, std::runtime_error);
}

TEST_F(ExpressionFixture, InitialDatetimeMismatchThrows) {
    auto md_a = BinaryMetadata::from_element(
        Element()
            .set("version", "2")
            .set("initial_datetime", "2025-01-01T00:00:00")
            .set("unit", "MW")
            .set("dimensions", {"month", "block"})
            .set("dimension_sizes", {4, 31})
            .set("time_dimensions", {"month", "block"})
            .set("frequencies", {"monthly", "daily"})
            .set("labels", {"v1", "v2"})
    );
    auto md_b = BinaryMetadata::from_element(
        Element()
            .set("version", "2")
            .set("initial_datetime", "2025-02-01T00:00:00")  // ← differs
            .set("unit", "MW")
            .set("dimensions", {"month", "block"})
            .set("dimension_sizes", {4, 31})
            .set("time_dimensions", {"month", "block"})
            .set("frequencies", {"monthly", "daily"})
            .set("labels", {"v1", "v2"})
    );
    write_binary(path_a, md_a, [](const std::vector<int64_t>&, size_t) { return 1.0; });
    write_binary(path_b, md_b, [](const std::vector<int64_t>&, size_t) { return 1.0; });
    auto a = BinaryFile::open_file(path_a, 'r');
    auto b = BinaryFile::open_file(path_b, 'r');
    EXPECT_THROW({ auto e = Expression(a) + Expression(b); }, std::runtime_error);
}

TEST_F(ExpressionFixture, LabelMismatchThrows) {
    auto md_a = BinaryMetadata::from_element(
        Element()
            .set("version", "2")
            .set("initial_datetime", "2025-01-01T00:00:00")
            .set("unit", "MW")
            .set("dimensions", {"row", "col"})
            .set("dimension_sizes", {3, 2})
            .set("labels", {"v1", "v2"})
    );
    auto md_b = BinaryMetadata::from_element(
        Element()
            .set("version", "2")
            .set("initial_datetime", "2025-01-01T00:00:00")
            .set("unit", "MW")
            .set("dimensions", {"row", "col"})
            .set("dimension_sizes", {3, 2})
            .set("labels", {"v1", "v3"})
    );  // ← differs
    write_binary(path_a, md_a, [](const std::vector<int64_t>&, size_t) { return 1.0; });
    write_binary(path_b, md_b, [](const std::vector<int64_t>&, size_t) { return 1.0; });
    auto a = BinaryFile::open_file(path_a, 'r');
    auto b = BinaryFile::open_file(path_b, 'r');
    EXPECT_THROW({ auto e = Expression(a) + Expression(b); }, std::runtime_error);
}

TEST_F(ExpressionFixture, LabelSetsOfDifferentSizesThrow) {
    // Only a single label broadcasts: two multi-label operands must carry the same label set.
    auto md_a = make_simple_metadata();  // {val1, val2}
    auto md_b = BinaryMetadata::from_element(
        Element()
            .set("version", "2")
            .set("initial_datetime", "2025-01-01T00:00:00")
            .set("unit", "MW")
            .set("dimensions", {"row", "col"})
            .set("dimension_sizes", {3, 2})
            .set("labels", {"val1", "val2", "val3"})
    );
    write_binary(path_a, md_a, [](const std::vector<int64_t>&, size_t) { return 1.0; });
    write_binary(path_b, md_b, [](const std::vector<int64_t>&, size_t) { return 1.0; });
    auto a = BinaryFile::open_file(path_a, 'r');
    auto b = BinaryFile::open_file(path_b, 'r');
    EXPECT_THROW(
        {
            try {
                auto e = Expression(a) + Expression(b);
            } catch (const std::runtime_error& err) {
                EXPECT_NE(std::string(err.what()).find("non-singleton label sets must match"), std::string::npos)
                    << err.what();
                throw;
            }
        },
        std::runtime_error
    );
}

TEST_F(ExpressionFixture, SingleLabelOperandsWithDifferentNamesBroadcast) {
    // A single label broadcasts whatever it is called, also against another single label, and the
    // output takes the lhs label. aggregate_agents names its label after the operation, so max - min
    // over one file is this case (LuaExpressionTest.AggregateAgentsMaxMinusMin).
    write_binary(path_a, make_single_label_metadata("alpha"), [](const std::vector<int64_t>& dims, size_t /*k*/) {
        return static_cast<double>(dims[0] * 10 + dims[1]);
    });
    write_binary(path_b, make_single_label_metadata("beta"), [](const std::vector<int64_t>&, size_t) { return 1.0; });

    auto a = BinaryFile::open_file(path_a, 'r');
    auto b = BinaryFile::open_file(path_b, 'r');
    Expression e = Expression(a) - Expression(b);
    EXPECT_EQ(e.get_metadata().labels, std::vector<std::string>{"alpha"});
    e.save(path_out);

    auto va = read_all_cells(path_a);
    auto vo = read_all_cells(path_out);
    ASSERT_EQ(vo.size(), va.size());
    for (size_t i = 0; i < vo.size(); ++i) {
        EXPECT_DOUBLE_EQ(vo[i], va[i] - 1.0) << " at index " << i;
    }
}

TEST_F(ExpressionFixture, LogicalOnSingleLabelOperandsWithDifferentNames) {
    // Conditions on two different variables usually come from single-label files with different
    // names (and units); && ignores the units and must combine the labels too.
    write_binary(
        path_a,
        make_single_label_metadata("demand", "MW"),
        [](const std::vector<int64_t>& dims, size_t /*k*/) { return static_cast<double>(dims[0]); }
    );
    write_binary(
        path_b,
        make_single_label_metadata("price", "USD"),
        [](const std::vector<int64_t>& dims, size_t /*k*/) { return static_cast<double>(dims[1]); }
    );

    auto a = BinaryFile::open_file(path_a, 'r');
    auto b = BinaryFile::open_file(path_b, 'r');
    Expression e = (Expression(a) > 1.0) && (Expression(b) < 2.0);
    EXPECT_EQ(e.get_metadata().labels, std::vector<std::string>{"demand"});
    EXPECT_EQ(e.get_metadata().unit, "");
    e.save(path_out);

    auto va = read_all_cells(path_a);
    auto vb = read_all_cells(path_b);
    auto vo = read_all_cells(path_out);
    ASSERT_EQ(vo.size(), va.size());
    for (size_t i = 0; i < vo.size(); ++i) {
        EXPECT_DOUBLE_EQ(vo[i], (va[i] > 1.0 && vb[i] < 2.0) ? 1.0 : 0.0) << " at index " << i;
    }
}

TEST_F(ExpressionFixture, MirrorTimeNonTimeMismatchAThrows) {
    // md_a: block as NON-time. md_b: block as monthly time. Symmetric reject.
    auto md_a = BinaryMetadata::from_element(
        Element()
            .set("version", "2")
            .set("initial_datetime", "2025-01-01T00:00:00")
            .set("unit", "MW")
            .set("dimensions", {"scenario", "block"})
            .set("dimension_sizes", {3, 12})
            .set("labels", {"v1", "v2"})
    );
    auto md_b = BinaryMetadata::from_element(
        Element()
            .set("version", "2")
            .set("initial_datetime", "2025-01-01T00:00:00")
            .set("unit", "MW")
            .set("dimensions", {"scenario", "block"})
            .set("dimension_sizes", {3, 12})
            .set("time_dimensions", {"block"})
            .set("frequencies", {"monthly"})
            .set("labels", {"v1", "v2"})
    );
    write_binary(path_a, md_a, [](const std::vector<int64_t>&, size_t) { return 1.0; });
    write_binary(path_b, md_b, [](const std::vector<int64_t>&, size_t) { return 1.0; });
    auto a = BinaryFile::open_file(path_a, 'r');
    auto b = BinaryFile::open_file(path_b, 'r');
    EXPECT_THROW({ auto e = Expression(a) + Expression(b); }, std::runtime_error);
}

TEST_F(ExpressionFixture, MirrorTimeNonTimeMismatchBThrows) {
    // md_a: block as monthly time. md_b: block as NON-time. Pre-existing direction.
    auto md_a = BinaryMetadata::from_element(
        Element()
            .set("version", "2")
            .set("initial_datetime", "2025-01-01T00:00:00")
            .set("unit", "MW")
            .set("dimensions", {"scenario", "block"})
            .set("dimension_sizes", {3, 12})
            .set("time_dimensions", {"block"})
            .set("frequencies", {"monthly"})
            .set("labels", {"v1", "v2"})
    );
    auto md_b = BinaryMetadata::from_element(
        Element()
            .set("version", "2")
            .set("initial_datetime", "2025-01-01T00:00:00")
            .set("unit", "MW")
            .set("dimensions", {"scenario", "block"})
            .set("dimension_sizes", {3, 12})
            .set("labels", {"v1", "v2"})
    );
    write_binary(path_a, md_a, [](const std::vector<int64_t>&, size_t) { return 1.0; });
    write_binary(path_b, md_b, [](const std::vector<int64_t>&, size_t) { return 1.0; });
    auto a = BinaryFile::open_file(path_a, 'r');
    auto b = BinaryFile::open_file(path_b, 'r');
    EXPECT_THROW({ auto e = Expression(a) + Expression(b); }, std::runtime_error);
}

TEST_F(ExpressionFixture, ParentDimMatchByNameAcceptsCrossPosition) {
    // md_a: parent of `day` is `month` at index 0. md_b: parent of `day` is `month` at index 1.
    // Same parent NAME, different operand indices. Must accept.
    auto md_a = BinaryMetadata::from_element(
        Element()
            .set("version", "2")
            .set("initial_datetime", "2025-01-01T00:00:00")
            .set("unit", "MW")
            .set("dimensions", {"month", "extra", "day"})
            .set("dimension_sizes", {2, 3, 31})
            .set("time_dimensions", {"month", "day"})
            .set("frequencies", {"monthly", "daily"})
            .set("labels", {"v1", "v2"})
    );
    auto md_b = BinaryMetadata::from_element(
        Element()
            .set("version", "2")
            .set("initial_datetime", "2025-01-01T00:00:00")
            .set("unit", "MW")
            .set("dimensions", {"extra", "month", "day"})
            .set("dimension_sizes", {3, 2, 31})
            .set("time_dimensions", {"month", "day"})
            .set("frequencies", {"monthly", "daily"})
            .set("labels", {"v1", "v2"})
    );
    write_binary(path_a, md_a, [](const std::vector<int64_t>&, size_t) { return 1.0; });
    write_binary(path_b, md_b, [](const std::vector<int64_t>&, size_t) { return 1.0; });
    auto a = BinaryFile::open_file(path_a, 'r');
    auto b = BinaryFile::open_file(path_b, 'r');
    EXPECT_NO_THROW({
        Expression e = Expression(a) + Expression(b);
        e.save(path_out);
    });
    EXPECT_NO_THROW(BinaryFile::open_file(path_out, 'r'));
}

TEST_F(ExpressionFixture, ParentDimNameMismatchThrows) {
    // md_a: parent of `block` is `month` (idx 0). md_b: parent of `block` is `stage` (idx 0).
    // Different parent NAMES. Must throw because parent names differ even though
    // `block` exists on both. Both metadata use monthly+daily so the per-row write-time
    // validation succeeds — only the cross-operand parent-name check distinguishes them.
    auto md_a = BinaryMetadata::from_element(
        Element()
            .set("version", "2")
            .set("initial_datetime", "2025-01-01T00:00:00")
            .set("unit", "MW")
            .set("dimensions", {"month", "block"})
            .set("dimension_sizes", {2, 31})
            .set("time_dimensions", {"month", "block"})
            .set("frequencies", {"monthly", "daily"})
            .set("labels", {"v1", "v2"})
    );
    auto md_b = BinaryMetadata::from_element(
        Element()
            .set("version", "2")
            .set("initial_datetime", "2025-01-01T00:00:00")
            .set("unit", "MW")
            .set("dimensions", {"stage", "block"})
            .set("dimension_sizes", {2, 31})
            .set("time_dimensions", {"stage", "block"})
            .set("frequencies", {"monthly", "daily"})
            .set("labels", {"v1", "v2"})
    );
    write_binary(path_a, md_a, [](const std::vector<int64_t>&, size_t) { return 1.0; });
    write_binary(path_b, md_b, [](const std::vector<int64_t>&, size_t) { return 1.0; });
    auto a = BinaryFile::open_file(path_a, 'r');
    auto b = BinaryFile::open_file(path_b, 'r');
    EXPECT_THROW({ auto e = Expression(a) + Expression(b); }, std::runtime_error);
}

TEST_F(ExpressionFixture, SubtractTwoFiles) {
    auto md = make_simple_metadata();
    write_binary(path_a, md, [](const std::vector<int64_t>& dims, size_t k) {
        return static_cast<double>(dims[0] * 100 + dims[1] * 10 + static_cast<int64_t>(k) + 50);
    });
    write_binary(path_b, md, [](const std::vector<int64_t>& dims, size_t k) {
        return static_cast<double>(dims[0] * 10 + dims[1] + static_cast<int64_t>(k));
    });
    auto a = BinaryFile::open_file(path_a, 'r');
    auto b = BinaryFile::open_file(path_b, 'r');
    Expression e = Expression(a) - Expression(b);
    e.save(path_out);

    auto va = read_all_cells(path_a);
    auto vb = read_all_cells(path_b);
    auto vo = read_all_cells(path_out);
    ASSERT_EQ(va.size(), vo.size());
    for (size_t i = 0; i < va.size(); ++i) {
        EXPECT_DOUBLE_EQ(vo[i], va[i] - vb[i]);
    }
}

TEST_F(ExpressionFixture, MultiplyTwoFiles) {
    auto md = make_simple_metadata();
    write_binary(path_a, md, [](const std::vector<int64_t>& dims, size_t k) {
        return static_cast<double>(dims[0] + dims[1] + static_cast<int64_t>(k) + 1);  // [1..]
    });
    write_binary(path_b, md, [](const std::vector<int64_t>& dims, size_t k) {
        return static_cast<double>(dims[0] * 2 + static_cast<int64_t>(k) + 1);
    });
    auto a = BinaryFile::open_file(path_a, 'r');
    auto b = BinaryFile::open_file(path_b, 'r');
    Expression e = Expression(a) * Expression(b);
    e.save(path_out);

    auto va = read_all_cells(path_a);
    auto vb = read_all_cells(path_b);
    auto vo = read_all_cells(path_out);
    ASSERT_EQ(va.size(), vo.size());
    for (size_t i = 0; i < va.size(); ++i) {
        EXPECT_DOUBLE_EQ(vo[i], va[i] * vb[i]);
    }
}

TEST_F(ExpressionFixture, DivideTwoFiles) {
    auto md = make_simple_metadata();
    write_binary(path_a, md, [](const std::vector<int64_t>& dims, size_t k) {
        return static_cast<double>(dims[0] * 100 + dims[1] * 10 + static_cast<int64_t>(k) + 100);
    });
    write_binary(path_b, md, [](const std::vector<int64_t>& dims, size_t k) {
        return static_cast<double>(dims[0] + dims[1] + static_cast<int64_t>(k) + 1);  // never zero
    });
    auto a = BinaryFile::open_file(path_a, 'r');
    auto b = BinaryFile::open_file(path_b, 'r');
    Expression e = Expression(a) / Expression(b);
    e.save(path_out);

    auto va = read_all_cells(path_a);
    auto vb = read_all_cells(path_b);
    auto vo = read_all_cells(path_out);
    ASSERT_EQ(va.size(), vo.size());
    for (size_t i = 0; i < va.size(); ++i) {
        EXPECT_DOUBLE_EQ(vo[i], va[i] / vb[i]);
    }
}

TEST_F(ExpressionFixture, ScalarBroadcastAddLeft) {
    auto md = make_simple_metadata();
    write_binary(path_a, md, [](const std::vector<int64_t>& dims, size_t k) {
        return static_cast<double>(dims[0] * 100 + dims[1] * 10 + static_cast<int64_t>(k));
    });
    auto a = BinaryFile::open_file(path_a, 'r');
    Expression e = 2.0 + Expression(a);
    e.save(path_out);

    auto va = read_all_cells(path_a);
    auto vo = read_all_cells(path_out);
    ASSERT_EQ(va.size(), vo.size());
    for (size_t i = 0; i < va.size(); ++i) {
        EXPECT_DOUBLE_EQ(vo[i], 2.0 + va[i]);
    }
}

TEST_F(ExpressionFixture, ScalarBroadcastSubtractRight) {
    auto md = make_simple_metadata();
    write_binary(path_a, md, [](const std::vector<int64_t>& dims, size_t k) {
        return static_cast<double>(dims[0] * 100 + dims[1] * 10 + static_cast<int64_t>(k) + 50);
    });
    auto a = BinaryFile::open_file(path_a, 'r');
    Expression e = Expression(a) - 5.0;
    e.save(path_out);

    auto va = read_all_cells(path_a);
    auto vo = read_all_cells(path_out);
    ASSERT_EQ(va.size(), vo.size());
    for (size_t i = 0; i < va.size(); ++i) {
        EXPECT_DOUBLE_EQ(vo[i], va[i] - 5.0);
    }
}

TEST_F(ExpressionFixture, ScalarBroadcastSubtractLeft) {
    auto md = make_simple_metadata();
    write_binary(path_a, md, [](const std::vector<int64_t>& dims, size_t k) {
        return static_cast<double>(dims[0] + dims[1] + static_cast<int64_t>(k));
    });
    auto a = BinaryFile::open_file(path_a, 'r');
    Expression e = 100.0 - Expression(a);  // not commutative
    e.save(path_out);

    auto va = read_all_cells(path_a);
    auto vo = read_all_cells(path_out);
    ASSERT_EQ(va.size(), vo.size());
    for (size_t i = 0; i < va.size(); ++i) {
        EXPECT_DOUBLE_EQ(vo[i], 100.0 - va[i]);
    }
}

TEST_F(ExpressionFixture, ScalarBroadcastMultiplyRight) {
    auto md = make_simple_metadata();
    write_binary(path_a, md, [](const std::vector<int64_t>& dims, size_t k) {
        return static_cast<double>(dims[0] + dims[1] + static_cast<int64_t>(k));
    });
    auto a = BinaryFile::open_file(path_a, 'r');
    Expression e = Expression(a) * 3.0;
    e.save(path_out);

    auto va = read_all_cells(path_a);
    auto vo = read_all_cells(path_out);
    ASSERT_EQ(va.size(), vo.size());
    for (size_t i = 0; i < va.size(); ++i) {
        EXPECT_DOUBLE_EQ(vo[i], va[i] * 3.0);
    }
}

TEST_F(ExpressionFixture, ScalarBroadcastMultiplyLeft) {
    auto md = make_simple_metadata();
    write_binary(path_a, md, [](const std::vector<int64_t>& dims, size_t k) {
        return static_cast<double>(dims[0] * 5 + dims[1] + static_cast<int64_t>(k));
    });
    auto a = BinaryFile::open_file(path_a, 'r');
    Expression e = 4.0 * Expression(a);
    e.save(path_out);

    auto va = read_all_cells(path_a);
    auto vo = read_all_cells(path_out);
    ASSERT_EQ(va.size(), vo.size());
    for (size_t i = 0; i < va.size(); ++i) {
        EXPECT_DOUBLE_EQ(vo[i], 4.0 * va[i]);
    }
}

TEST_F(ExpressionFixture, ScalarBroadcastDivideRight) {
    auto md = make_simple_metadata();
    write_binary(path_a, md, [](const std::vector<int64_t>& dims, size_t k) {
        return static_cast<double>(dims[0] * 100 + dims[1] * 10 + static_cast<int64_t>(k) + 100);
    });
    auto a = BinaryFile::open_file(path_a, 'r');
    Expression e = Expression(a) / 4.0;
    e.save(path_out);

    auto va = read_all_cells(path_a);
    auto vo = read_all_cells(path_out);
    ASSERT_EQ(va.size(), vo.size());
    for (size_t i = 0; i < va.size(); ++i) {
        EXPECT_DOUBLE_EQ(vo[i], va[i] / 4.0);
    }
}

TEST_F(ExpressionFixture, ScalarBroadcastDivideLeft) {
    auto md = make_simple_metadata();
    write_binary(path_a, md, [](const std::vector<int64_t>& dims, size_t k) {
        return static_cast<double>(dims[0] + dims[1] + static_cast<int64_t>(k) + 1);  // never zero
    });
    auto a = BinaryFile::open_file(path_a, 'r');
    Expression e = 100.0 / Expression(a);
    e.save(path_out);

    auto va = read_all_cells(path_a);
    auto vo = read_all_cells(path_out);
    ASSERT_EQ(va.size(), vo.size());
    for (size_t i = 0; i < va.size(); ++i) {
        EXPECT_DOUBLE_EQ(vo[i], 100.0 / va[i]);
    }
}

TEST_F(ExpressionFixture, BroadcastSizeOneDim) {
    auto md_a = BinaryMetadata::from_element(
        Element()
            .set("version", "2")
            .set("initial_datetime", "2025-01-01T00:00:00")
            .set("unit", "MW")
            .set("dimensions", {"row", "col"})
            .set("dimension_sizes", {3, 2})
            .set("labels", {"v1", "v2"})
    );
    auto md_b = BinaryMetadata::from_element(
        Element()
            .set("version", "2")
            .set("initial_datetime", "2025-01-01T00:00:00")
            .set("unit", "MW")
            .set("dimensions", {"row", "col"})
            .set("dimension_sizes", {1, 2})  // size-1 broadcast on row
            .set("labels", {"v1", "v2"})
    );
    // a: a[r,c,k] = r*100 + c*10 + k
    write_binary(path_a, md_a, [](const std::vector<int64_t>& dims, size_t k) {
        return static_cast<double>(dims[0] * 100 + dims[1] * 10 + static_cast<int64_t>(k));
    });
    // b: single row r=1; b[1,c,k] = c*1000 + k
    write_binary(path_b, md_b, [](const std::vector<int64_t>& dims, size_t k) {
        return static_cast<double>(dims[1] * 1000 + static_cast<int64_t>(k));
    });

    auto a = BinaryFile::open_file(path_a, 'r');
    auto b = BinaryFile::open_file(path_b, 'r');
    Expression e = Expression(a) + Expression(b);
    e.save(path_out);

    // Output shape: row=3 (max of 3 and 1), col=2. Each row of output =
    // a[row, col, k] + b[1, col, k].
    auto reopened = BinaryFile::open_file(path_out, 'r');
    EXPECT_EQ(reopened.get_metadata().dimensions[0].size, 3);
    EXPECT_EQ(reopened.get_metadata().dimensions[1].size, 2);

    // Spot-check 3 cells: (1,1,0), (2,1,0), (3,2,1)
    auto cell_111 = reopened.read({{"row", 1}, {"col", 1}}, true);
    auto cell_211 = reopened.read({{"row", 2}, {"col", 1}}, true);
    auto cell_322 = reopened.read({{"row", 3}, {"col", 2}}, true);
    // a[r,c,k] + b[1,c,k]
    EXPECT_DOUBLE_EQ(cell_111[0], (1.0 * 100 + 1.0 * 10 + 0) + (1.0 * 1000 + 0));
    EXPECT_DOUBLE_EQ(cell_211[0], (2.0 * 100 + 1.0 * 10 + 0) + (1.0 * 1000 + 0));
    EXPECT_DOUBLE_EQ(cell_322[1], (3.0 * 100 + 2.0 * 10 + 1) + (2.0 * 1000 + 1));
}

TEST_F(ExpressionFixture, BroadcastLabelsAxis) {
    auto md_a = BinaryMetadata::from_element(
        Element()
            .set("version", "2")
            .set("initial_datetime", "2025-01-01T00:00:00")
            .set("unit", "MW")
            .set("dimensions", {"row", "col"})
            .set("dimension_sizes", {2, 2})
            .set("labels", {"single"})
    );  // 1 label
    auto md_b = BinaryMetadata::from_element(
        Element()
            .set("version", "2")
            .set("initial_datetime", "2025-01-01T00:00:00")
            .set("unit", "MW")
            .set("dimensions", {"row", "col"})
            .set("dimension_sizes", {2, 2})
            .set("labels", {"l1", "l2", "l3"})
    );  // 3 labels
    // a: a[r,c,0] = r*10 + c (only one label)
    write_binary(path_a, md_a, [](const std::vector<int64_t>& dims, size_t /*k*/) {
        return static_cast<double>(dims[0] * 10 + dims[1]);
    });
    // b: b[r,c,k] = r*100 + c*10 + k (3 labels: k=0,1,2)
    write_binary(path_b, md_b, [](const std::vector<int64_t>& dims, size_t k) {
        return static_cast<double>(dims[0] * 100 + dims[1] * 10 + static_cast<int64_t>(k));
    });

    auto a = BinaryFile::open_file(path_a, 'r');
    auto b = BinaryFile::open_file(path_b, 'r');
    Expression e = Expression(a) + Expression(b);
    e.save(path_out);

    auto reopened = BinaryFile::open_file(path_out, 'r');
    const auto& m = reopened.get_metadata();
    ASSERT_EQ(m.labels.size(), 3u);
    EXPECT_EQ(m.labels[0], "l1");
    EXPECT_EQ(m.labels[1], "l2");
    EXPECT_EQ(m.labels[2], "l3");

    // Spot-check (1,1) and (2,2)
    auto cell_11 = reopened.read({{"row", 1}, {"col", 1}}, true);
    auto cell_22 = reopened.read({{"row", 2}, {"col", 2}}, true);
    // out[r,c,k] = a[r,c,0] + b[r,c,k]
    EXPECT_DOUBLE_EQ(cell_11[0], (1.0 * 10 + 1.0) + (1.0 * 100 + 1.0 * 10 + 0));
    EXPECT_DOUBLE_EQ(cell_11[1], (1.0 * 10 + 1.0) + (1.0 * 100 + 1.0 * 10 + 1));
    EXPECT_DOUBLE_EQ(cell_11[2], (1.0 * 10 + 1.0) + (1.0 * 100 + 1.0 * 10 + 2));
    EXPECT_DOUBLE_EQ(cell_22[2], (2.0 * 10 + 2.0) + (2.0 * 100 + 2.0 * 10 + 2));
}

TEST_F(ExpressionFixture, UnionDimsAcrossOperands) {
    // lhs: [scenario=2, time=4 monthly]
    auto md_a = BinaryMetadata::from_element(
        Element()
            .set("version", "2")
            .set("initial_datetime", "2025-01-01T00:00:00")
            .set("unit", "MW")
            .set("dimensions", {"scenario", "time"})
            .set("dimension_sizes", {2, 4})
            .set("time_dimensions", {"time"})
            .set("frequencies", {"monthly"})
            .set("labels", {"v1"})
    );
    // rhs: [time=4 monthly, stage=3]
    auto md_b = BinaryMetadata::from_element(
        Element()
            .set("version", "2")
            .set("initial_datetime", "2025-01-01T00:00:00")
            .set("unit", "MW")
            .set("dimensions", {"time", "stage"})
            .set("dimension_sizes", {4, 3})
            .set("time_dimensions", {"time"})
            .set("frequencies", {"monthly"})
            .set("labels", {"v1"})
    );
    write_binary(path_a, md_a, [](const std::vector<int64_t>& dims, size_t /*k*/) {
        // a[scenario, time] = scenario*10 + time
        return static_cast<double>(dims[0] * 10 + dims[1]);
    });
    write_binary(path_b, md_b, [](const std::vector<int64_t>& dims, size_t /*k*/) {
        // b[time, stage] = time*100 + stage
        return static_cast<double>(dims[0] * 100 + dims[1]);
    });

    auto a = BinaryFile::open_file(path_a, 'r');
    auto b = BinaryFile::open_file(path_b, 'r');
    Expression e = Expression(a) + Expression(b);
    e.save(path_out);

    // Output shape: lhs.dims (in lhs order) ++ rhs-only dims:
    //   [scenario=2, time=4, stage=3]
    auto reopened = BinaryFile::open_file(path_out, 'r');
    const auto& m = reopened.get_metadata();
    ASSERT_EQ(m.dimensions.size(), 3u);
    EXPECT_EQ(m.dimensions[0].name, "scenario");
    EXPECT_EQ(m.dimensions[0].size, 2);
    EXPECT_EQ(m.dimensions[1].name, "time");
    EXPECT_EQ(m.dimensions[1].size, 4);
    EXPECT_EQ(m.dimensions[2].name, "stage");
    EXPECT_EQ(m.dimensions[2].size, 3);

    // Verify two sample cells. Output dims are [scenario, time, stage].
    // out[s, t, st] = a[s, t] + b[t, st] = (s*10 + t) + (t*100 + st).
    auto cell_111 = reopened.read({{"scenario", 1}, {"time", 1}, {"stage", 1}}, true);
    auto cell_242 = reopened.read({{"scenario", 2}, {"time", 4}, {"stage", 2}}, true);
    EXPECT_DOUBLE_EQ(cell_111[0], (1.0 * 10 + 1.0) + (1.0 * 100 + 1.0));
    EXPECT_DOUBLE_EQ(cell_242[0], (2.0 * 10 + 4.0) + (4.0 * 100 + 2.0));
}

TEST_F(ExpressionFixture, OperandDimsInDifferentOrder) {
    // Operand dim ordering may differ from output ordering. Each output
    // dim index must map back to the corresponding operand dim by NAME.
    // Same dim set, swapped order: lhs has [scenario, time], rhs has
    // [time, scenario]. A regression in the search-by-name logic would
    // scramble values without any other test catching it
    // (UnionDimsAcrossOperands has partially-overlapping sets, not
    // same-set-swapped order).
    auto md_a = BinaryMetadata::from_element(
        Element()
            .set("version", "2")
            .set("initial_datetime", "2025-01-01T00:00:00")
            .set("unit", "MW")
            .set("dimensions", {"scenario", "time"})
            .set("dimension_sizes", {2, 4})
            .set("labels", {"v1"})
    );
    auto md_b = BinaryMetadata::from_element(
        Element()
            .set("version", "2")
            .set("initial_datetime", "2025-01-01T00:00:00")
            .set("unit", "MW")
            .set("dimensions", {"time", "scenario"})  // swapped order
            .set("dimension_sizes", {4, 2})
            .set("labels", {"v1"})
    );
    // a[scenario, time] = scenario*10 + time
    write_binary(path_a, md_a, [](const std::vector<int64_t>& dims, size_t /*k*/) {
        return static_cast<double>(dims[0] * 10 + dims[1]);
    });
    // b[time, scenario] = time*100 + scenario
    write_binary(path_b, md_b, [](const std::vector<int64_t>& dims, size_t /*k*/) {
        return static_cast<double>(dims[0] * 100 + dims[1]);
    });

    auto a = BinaryFile::open_file(path_a, 'r');
    auto b = BinaryFile::open_file(path_b, 'r');
    Expression e = Expression(a) + Expression(b);
    e.save(path_out);

    // Output dims follow lhs order (same set ⇒ no rhs-only
    // dims): [scenario=2, time=4].
    auto reopened = BinaryFile::open_file(path_out, 'r');
    const auto& m = reopened.get_metadata();
    ASSERT_EQ(m.dimensions.size(), 2u);
    EXPECT_EQ(m.dimensions[0].name, "scenario");
    EXPECT_EQ(m.dimensions[0].size, 2);
    EXPECT_EQ(m.dimensions[1].name, "time");
    EXPECT_EQ(m.dimensions[1].size, 4);

    // Verify 4 sample positions, covering corners and an interior cell:
    // (s=1, t=1), (s=2, t=4), (s=1, t=4), (s=2, t=2).
    // out[s, t] = a[s, t] + b[t, s] = (s*10 + t) + (t*100 + s).
    struct Sample {
        int64_t s;
        int64_t t;
    };
    for (auto sample : {Sample{1, 1}, Sample{2, 4}, Sample{1, 4}, Sample{2, 2}}) {
        auto cell = reopened.read({{"scenario", sample.s}, {"time", sample.t}}, true);
        double expected =
            static_cast<double>(sample.s * 10 + sample.t) + static_cast<double>(sample.t * 100 + sample.s);
        EXPECT_DOUBLE_EQ(cell[0], expected) << "Mismatch at (s=" << sample.s << ", t=" << sample.t << ")";
    }
}

TEST_F(ExpressionFixture, LargeGridCompletes) {
    // 50x20 grid with 4 labels = 16,000 doubles per file. Smaller than the
    // research-suggested 100x100x5 to keep CI runtimes friendly; still large
    // enough that any per-row allocation regression would manifest.
    auto md = BinaryMetadata::from_element(
        Element()
            .set("version", "2")
            .set("initial_datetime", "2025-01-01T00:00:00")
            .set("unit", "MW")
            .set("dimensions", {"row", "col"})
            .set("dimension_sizes", {50, 20})
            .set("labels", {"l1", "l2", "l3", "l4"})
    );
    write_binary(path_a, md, [](const std::vector<int64_t>& dims, size_t k) {
        return static_cast<double>(dims[0] * 1000 + dims[1] * 10 + static_cast<int64_t>(k));
    });
    write_binary(path_b, md, [](const std::vector<int64_t>& dims, size_t k) {
        return static_cast<double>(dims[0] + dims[1] * 100 + static_cast<int64_t>(k) * 7);
    });

    auto a = BinaryFile::open_file(path_a, 'r');
    auto b = BinaryFile::open_file(path_b, 'r');

    const auto t0 = std::chrono::steady_clock::now();
    Expression e = (Expression(a) + Expression(b)) * 2.0;
    e.save(path_out);
    const auto t1 = std::chrono::steady_clock::now();
    const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(t1 - t0).count();

    // Generous 5-second budget; the test is a backstop for severe regressions
    // (e.g. accidental per-row heap allocations).
    EXPECT_LT(elapsed, 5000) << "Save took " << elapsed << " ms (budget 5000 ms)";

    // Spot-check a handful of cells for value correctness.
    auto reopened = BinaryFile::open_file(path_out, 'r');
    for (auto rc : {std::pair<int64_t, int64_t>{1, 1}, {25, 10}, {50, 20}}) {
        auto cell = reopened.read({{"row", rc.first}, {"col", rc.second}}, true);
        for (size_t k = 0; k < cell.size(); ++k) {
            double a_val = static_cast<double>(rc.first * 1000 + rc.second * 10 + static_cast<int64_t>(k));
            double b_val = static_cast<double>(rc.first + rc.second * 100 + static_cast<int64_t>(k) * 7);
            EXPECT_DOUBLE_EQ(cell[k], (a_val + b_val) * 2.0);
        }
    }
}

TEST_F(ExpressionFixture, SaveFailsWhenInputIsOpenForWriting) {
    auto md = make_simple_metadata();
    auto writer = BinaryFile::open_file(path_a, 'w', md);

    // Expression construction is fine — it only reads the metadata from the file's footer.
    // save() is where input files get opened for reading, which collides with the
    // active writer through BinaryFile's write_registry.
    Expression e(writer);
    EXPECT_THROW(
        {
            try {
                e.save(path_out);
            } catch (const std::runtime_error& err) {
                EXPECT_NE(
                    std::string(err.what()).find("Cannot open_file: file is already open for writing"),
                    std::string::npos
                );
                throw;
            }
        },
        std::runtime_error
    );
}

TEST_F(ExpressionFixture, ImplicitConversionFromBinaryFile) {
    auto md = make_simple_metadata();
    write_binary(path_a, md, [](const std::vector<int64_t>& dims, size_t k) {
        return static_cast<double>(dims[0] * 10 + dims[1] + static_cast<int64_t>(k));
    });
    write_binary(path_b, md, [](const std::vector<int64_t>& dims, size_t k) {
        return static_cast<double>(dims[0] * 100 + dims[1] * 5 + static_cast<int64_t>(k) * 2);
    });
    auto a = BinaryFile::open_file(path_a, 'r');
    auto b = BinaryFile::open_file(path_b, 'r');

    Expression e = a + b;
    e.save(path_out);

    auto va = read_all_cells(path_a);
    auto vb = read_all_cells(path_b);
    auto vo = read_all_cells(path_out);
    ASSERT_EQ(va.size(), vo.size());
    for (size_t i = 0; i < va.size(); ++i) {
        EXPECT_DOUBLE_EQ(vo[i], va[i] + vb[i]);
    }
}

// =============================================================================
// ExpressionAggregate — dimension aggregation
// =============================================================================

TEST_F(ExpressionFixture, AggregateSumOverNonTimeDim) {
    auto md = make_simple_metadata();
    write_binary(path_a, md, [](const std::vector<int64_t>& dims, size_t k) {
        return static_cast<double>(dims[0] * 10 + dims[1] + static_cast<int64_t>(k));
    });
    auto a = BinaryFile::open_file(path_a, 'r');
    Expression e = Expression(a).aggregate("row", ExpressionAggregate::Operation::Sum);
    e.save(path_out);

    // Output has only "col" dim (size 2) and labels [val1, val2] = 4 cells.
    auto vo = read_all_cells(path_out);
    ASSERT_EQ(vo.size(), 4u);

    // For each (col, k): sum over row=1..3 of (row*10 + col + k).
    auto expected = [](int64_t col, size_t k) {
        double s = 0.0;
        for (int64_t r = 1; r <= 3; ++r) {
            s += static_cast<double>(r * 10 + col + static_cast<int64_t>(k));
        }
        return s;
    };
    EXPECT_DOUBLE_EQ(vo[0], expected(1, 0));
    EXPECT_DOUBLE_EQ(vo[1], expected(1, 1));
    EXPECT_DOUBLE_EQ(vo[2], expected(2, 0));
    EXPECT_DOUBLE_EQ(vo[3], expected(2, 1));
}

TEST_F(ExpressionFixture, AggregateMeanOverNonTimeDim) {
    auto md = make_simple_metadata();
    write_binary(path_a, md, [](const std::vector<int64_t>& dims, size_t k) {
        return static_cast<double>(dims[0] * 10 + dims[1] + static_cast<int64_t>(k));
    });
    auto a = BinaryFile::open_file(path_a, 'r');
    Expression(a).aggregate("row", ExpressionAggregate::Operation::Mean).save(path_out);

    auto vo = read_all_cells(path_out);
    ASSERT_EQ(vo.size(), 4u);

    // Mean over row=1..3 of (10r + col + k) = (60 + 3*col + 3*k) / 3 = 20 + col + k.
    EXPECT_DOUBLE_EQ(vo[0], 21.0);  // col=1, k=0
    EXPECT_DOUBLE_EQ(vo[1], 22.0);  // col=1, k=1
    EXPECT_DOUBLE_EQ(vo[2], 22.0);  // col=2, k=0
    EXPECT_DOUBLE_EQ(vo[3], 23.0);  // col=2, k=1
}

TEST_F(ExpressionFixture, AggregateMinOverNonTimeDim) {
    auto md = make_simple_metadata();
    write_binary(path_a, md, [](const std::vector<int64_t>& dims, size_t k) {
        return static_cast<double>(dims[0] * 10 + dims[1] + static_cast<int64_t>(k));
    });
    auto a = BinaryFile::open_file(path_a, 'r');
    Expression(a).aggregate("row", ExpressionAggregate::Operation::Min).save(path_out);

    auto vo = read_all_cells(path_out);
    ASSERT_EQ(vo.size(), 4u);
    // Min over row=1..3: row=1 wins. Value = 10 + col + k.
    EXPECT_DOUBLE_EQ(vo[0], 11.0);  // col=1, k=0
    EXPECT_DOUBLE_EQ(vo[1], 12.0);
    EXPECT_DOUBLE_EQ(vo[2], 12.0);
    EXPECT_DOUBLE_EQ(vo[3], 13.0);
}

TEST_F(ExpressionFixture, AggregateMaxOverNonTimeDim) {
    auto md = make_simple_metadata();
    write_binary(path_a, md, [](const std::vector<int64_t>& dims, size_t k) {
        return static_cast<double>(dims[0] * 10 + dims[1] + static_cast<int64_t>(k));
    });
    auto a = BinaryFile::open_file(path_a, 'r');
    Expression(a).aggregate("row", ExpressionAggregate::Operation::Max).save(path_out);

    auto vo = read_all_cells(path_out);
    ASSERT_EQ(vo.size(), 4u);
    // Max over row=1..3: row=3 wins. Value = 30 + col + k.
    EXPECT_DOUBLE_EQ(vo[0], 31.0);
    EXPECT_DOUBLE_EQ(vo[1], 32.0);
    EXPECT_DOUBLE_EQ(vo[2], 32.0);
    EXPECT_DOUBLE_EQ(vo[3], 33.0);
}

TEST_F(ExpressionFixture, AggregatePercentileOverNonTimeDim) {
    auto md = make_simple_metadata();
    write_binary(path_a, md, [](const std::vector<int64_t>& dims, size_t k) {
        return static_cast<double>(dims[0] * 10 + dims[1] + static_cast<int64_t>(k));
    });
    auto a = BinaryFile::open_file(path_a, 'r');
    Expression(a).aggregate("row", ExpressionAggregate::Operation::Percentile, 0.5).save(path_out);

    auto vo = read_all_cells(path_out);
    ASSERT_EQ(vo.size(), 4u);
    // Median over row=1..3 of (10r + col + k). Sorted = {col+k+10, col+k+20, col+k+30}.
    // (n-1)*0.5 = 1.0 → middle element = col + k + 20.
    EXPECT_DOUBLE_EQ(vo[0], 21.0);
    EXPECT_DOUBLE_EQ(vo[1], 22.0);
    EXPECT_DOUBLE_EQ(vo[2], 22.0);
    EXPECT_DOUBLE_EQ(vo[3], 23.0);
}

TEST_F(ExpressionFixture, AggregateSumOverTimeDimSimple) {
    auto md = BinaryMetadata::from_element(
        Element()
            .set("version", "2")
            .set("initial_datetime", "2025-01-01T00:00:00")
            .set("unit", "MW")
            .set("dimensions", {"year", "scenario"})
            .set("dimension_sizes", {3, 2})
            .set("time_dimensions", {"year"})
            .set("frequencies", {"yearly"})
            .set("labels", {"v1"})
    );
    write_binary(path_a, md, [](const std::vector<int64_t>& dims, size_t) { return static_cast<double>(dims[0]); });
    auto a = BinaryFile::open_file(path_a, 'r');
    Expression(a).aggregate("year", ExpressionAggregate::Operation::Sum).save(path_out);

    auto vo = read_all_cells(path_out);
    // Output: [scenario(2)] × [v1] = 2 cells. Sum over year=1..3 = 6.
    ASSERT_EQ(vo.size(), 2u);
    EXPECT_DOUBLE_EQ(vo[0], 6.0);
    EXPECT_DOUBLE_EQ(vo[1], 6.0);
}

TEST_F(ExpressionFixture, AggregateSumOverTimeDimVariable) {
    // Reduce "block" (day, parent=month) so the iteration must respect 28-day Feb,
    // 31-day Jan/Mar, 30-day Apr.
    auto md = BinaryMetadata::from_element(
        Element()
            .set("version", "2")
            .set("initial_datetime", "2025-01-01T00:00:00")
            .set("unit", "MW")
            .set("dimensions", {"month", "block"})
            .set("dimension_sizes", {4, 31})
            .set("time_dimensions", {"month", "block"})
            .set("frequencies", {"monthly", "daily"})
            .set("labels", {"v1"})
    );
    // Fill every cell with 1.0 → sum over block at each month equals the number of days.
    write_binary(path_a, md, [](const std::vector<int64_t>&, size_t) { return 1.0; });
    auto a = BinaryFile::open_file(path_a, 'r');
    Expression(a).aggregate("block", ExpressionAggregate::Operation::Sum).save(path_out);

    auto vo = read_all_cells(path_out);
    ASSERT_EQ(vo.size(), 4u);       // 4 months × 1 label
    EXPECT_DOUBLE_EQ(vo[0], 31.0);  // Jan
    EXPECT_DOUBLE_EQ(vo[1], 28.0);  // Feb 2025 (non-leap)
    EXPECT_DOUBLE_EQ(vo[2], 31.0);  // Mar
    EXPECT_DOUBLE_EQ(vo[3], 30.0);  // Apr
}

TEST_F(ExpressionFixture, AggregateSumOverInnermostTimeDimFromMidPeriodStart) {
    // year(2) x month(12) x day(31) from 2025-03-15. Only March 2025 starts on the 15th, so the
    // March 2026 sum must cover all 31 days. Both the walk that writes the input (write_binary) and
    // the aggregate window used to start every March at day 15.
    auto md = BinaryMetadata::from_element(
        Element()
            .set("version", "2")
            .set("initial_datetime", "2025-03-15T00:00:00")
            .set("unit", "MW")
            .set("dimensions", {"year", "month", "day"})
            .set("dimension_sizes", {2, 12, 31})
            .set("time_dimensions", {"year", "month", "day"})
            .set("frequencies", {"yearly", "monthly", "daily"})
            .set("labels", {"v1"})
    );
    // Every visited cell is 1.0, so each output cell counts the days summed.
    write_binary(path_a, md, [](const std::vector<int64_t>&, size_t) { return 1.0; });
    auto a = BinaryFile::open_file(path_a, 'r');
    Expression(a).aggregate("day", ExpressionAggregate::Operation::Sum).save(path_out);

    // Output [year, month] walks Mar..Dec 2025, then Jan..Dec 2026.
    auto vo = read_all_cells(path_out);
    EXPECT_EQ(vo, (std::vector<double>{17, 30, 31, 30, 31, 31, 30, 31, 30, 31, 31,
                                       28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31}));
}

TEST_F(ExpressionFixture, AggregateSumSkipsNaNs) {
    auto md = make_simple_metadata();
    const double kNan = std::numeric_limits<double>::quiet_NaN();
    write_binary(path_a, md, [kNan](const std::vector<int64_t>& dims, size_t k) {
        // Mark row=2 as NaN. Sum across row should skip it.
        if (dims[0] == 2) {
            return kNan;
        }
        return static_cast<double>(dims[0] * 10 + dims[1] + static_cast<int64_t>(k));
    });
    auto a = BinaryFile::open_file(path_a, 'r');
    Expression(a).aggregate("row", ExpressionAggregate::Operation::Sum).save(path_out);

    auto vo = read_all_cells(path_out);
    ASSERT_EQ(vo.size(), 4u);
    // sum = row1 + row3 (row2 skipped) = (10+col+k) + (30+col+k) = 40 + 2*col + 2*k
    EXPECT_DOUBLE_EQ(vo[0], 42.0);
    EXPECT_DOUBLE_EQ(vo[1], 44.0);
    EXPECT_DOUBLE_EQ(vo[2], 44.0);
    EXPECT_DOUBLE_EQ(vo[3], 46.0);
}

TEST_F(ExpressionFixture, AggregateAllNaNRangeProducesNaN) {
    auto md = make_simple_metadata();
    const double kNan = std::numeric_limits<double>::quiet_NaN();
    write_binary(path_a, md, [kNan](const std::vector<int64_t>&, size_t) { return kNan; });
    auto a = BinaryFile::open_file(path_a, 'r');
    Expression(a).aggregate("row", ExpressionAggregate::Operation::Sum).save(path_out);

    auto vo = read_all_cells(path_out);
    ASSERT_EQ(vo.size(), 4u);
    for (double v : vo) {
        EXPECT_TRUE(std::isnan(v));
    }
}

TEST_F(ExpressionFixture, AggregateTimeDimRewireParents) {
    // dims=[scenario(3), month(12), block(28)] — reducing scenario (non-time, index 0)
    // shifts month → output index 0, block → output index 1. block's parent in input
    // is 1 (month), should remap to 0 in output.
    auto md = BinaryMetadata::from_element(
        Element()
            .set("version", "2")
            .set("initial_datetime", "2025-02-01T00:00:00")
            .set("unit", "MW")
            .set("dimensions", {"scenario", "month", "block"})
            .set("dimension_sizes", {3, 1, 28})
            .set("time_dimensions", {"month", "block"})
            .set("frequencies", {"monthly", "daily"})
            .set("labels", {"v1"})
    );
    write_binary(path_a, md, [](const std::vector<int64_t>&, size_t) { return 1.0; });
    auto a = BinaryFile::open_file(path_a, 'r');
    auto out = Expression(a).aggregate("scenario", ExpressionAggregate::Operation::Sum);
    const auto& m = out.get_metadata();

    ASSERT_EQ(m.dimensions.size(), 2u);
    EXPECT_EQ(m.dimensions[0].name, "month");
    EXPECT_EQ(m.dimensions[1].name, "block");
    ASSERT_TRUE(m.dimensions[1].is_time_dimension());
    EXPECT_EQ(m.dimensions[1].time->parent_dimension_index, 0);  // block points at month
}

TEST_F(ExpressionFixture, AggregateReduceOutermostTimeDimWithChildren) {
    // dims=[year(2), month(12)] both time. Reduce year (outermost). Month's parent
    // was 0 (year). After reduction, month becomes orphan (parent=-1).
    auto md = BinaryMetadata::from_element(
        Element()
            .set("version", "2")
            .set("initial_datetime", "2025-01-01T00:00:00")
            .set("unit", "MW")
            .set("dimensions", {"year", "month"})
            .set("dimension_sizes", {2, 12})
            .set("time_dimensions", {"year", "month"})
            .set("frequencies", {"yearly", "monthly"})
            .set("labels", {"v1"})
    );
    write_binary(path_a, md, [](const std::vector<int64_t>&, size_t) { return 1.0; });
    auto a = BinaryFile::open_file(path_a, 'r');
    auto out = Expression(a).aggregate("year", ExpressionAggregate::Operation::Sum);
    const auto& m = out.get_metadata();

    ASSERT_EQ(m.dimensions.size(), 1u);
    EXPECT_EQ(m.dimensions[0].name, "month");
    ASSERT_TRUE(m.dimensions[0].is_time_dimension());
    EXPECT_EQ(m.dimensions[0].time->parent_dimension_index, -1);
    EXPECT_EQ(m.number_of_time_dimensions(), 1);
}

TEST_F(ExpressionFixture, AggregateOutermostTimeDimFromMidYearStart) {
    // year(2) x month(12) from 2025-03-01 holds 2025-03..2026-12. Reducing "year" makes month outermost;
    // output month m must be calendar month m in memory, on disk, and after a reopen.
    auto md = BinaryMetadata::from_element(
        Element()
            .set("version", "2")
            .set("initial_datetime", "2025-03-01T00:00:00")
            .set("unit", "MW")
            .set("dimensions", {"year", "month"})
            .set("dimension_sizes", {2, 12})
            .set("time_dimensions", {"year", "month"})
            .set("frequencies", {"yearly", "monthly"})
            .set("labels", {"v1"})
    );
    write_binary(path_a, md, [](const std::vector<int64_t>& dims, size_t) {
        return static_cast<double>(100 * dims[0] + dims[1]);  // 2025-01/02 are never visited: NaN
    });
    auto a = BinaryFile::open_file(path_a, 'r');
    auto out = Expression(a).aggregate("year", ExpressionAggregate::Operation::Sum);

    const auto jan_1 = std::chrono::system_clock::time_point{
        std::chrono::sys_days{std::chrono::year{2025} / std::chrono::January / 1}
    };
    EXPECT_EQ(out.get_metadata().initial_datetime, jan_1);
    EXPECT_EQ(out.get_metadata().dimensions[0].time->initial_value, 1);

    out.save(path_out);
    auto vo = read_all_cells(path_out);
    ASSERT_EQ(vo.size(), 12u);
    EXPECT_DOUBLE_EQ(vo[0], 201.0);  // Jan: 2026 only
    EXPECT_DOUBLE_EQ(vo[1], 202.0);  // Feb: 2026 only
    for (int64_t m = 3; m <= 12; ++m) {
        EXPECT_DOUBLE_EQ(vo[m - 1], static_cast<double>(300 + 2 * m)) << "month " << m;  // (100+m) + (200+m)
    }

    auto reopened = BinaryFile::open_file(path_out, 'r');
    EXPECT_EQ(reopened.get_metadata().initial_datetime, jan_1);
    EXPECT_EQ(reopened.get_metadata().dimensions[0].time->initial_value, 1);
    EXPECT_NO_THROW(out + Expression(reopened));  // in-memory and saved metadata agree
}

TEST_F(ExpressionFixture, AggregateOutermostTimeDimFromMidDayStart) {
    // day(2) x hour(24) from 2025-01-01T06:00 holds Jan 1 06:00 .. Jan 2 23:00. Reducing "day" makes hour
    // outermost; output hour h must be hour-of-day h, so the output starts at midnight.
    auto md = BinaryMetadata::from_element(
        Element()
            .set("version", "2")
            .set("initial_datetime", "2025-01-01T06:00:00")
            .set("unit", "MW")
            .set("dimensions", {"day", "hour"})
            .set("dimension_sizes", {2, 24})
            .set("time_dimensions", {"day", "hour"})
            .set("frequencies", {"daily", "hourly"})
            .set("labels", {"v1"})
    );
    write_binary(path_a, md, [](const std::vector<int64_t>& dims, size_t) {
        return static_cast<double>(100 * dims[0] + dims[1]);  // Jan 1 00:00..05:00 are never visited: NaN
    });
    auto a = BinaryFile::open_file(path_a, 'r');
    auto out = Expression(a).aggregate("day", ExpressionAggregate::Operation::Sum);

    const auto midnight = std::chrono::system_clock::time_point{
        std::chrono::sys_days{std::chrono::year{2025} / std::chrono::January / 1}
    };
    EXPECT_EQ(out.get_metadata().initial_datetime, midnight);
    EXPECT_EQ(out.get_metadata().dimensions[0].time->initial_value, 1);

    out.save(path_out);
    auto vo = read_all_cells(path_out);
    ASSERT_EQ(vo.size(), 24u);
    for (int64_t h = 1; h <= 6; ++h) {
        EXPECT_DOUBLE_EQ(vo[h - 1], static_cast<double>(200 + h)) << "hour " << h;  // Jan 2 only
    }
    for (int64_t h = 7; h <= 24; ++h) {
        EXPECT_DOUBLE_EQ(vo[h - 1], static_cast<double>(300 + 2 * h)) << "hour " << h;  // (100+h) + (200+h)
    }
}

TEST_F(ExpressionFixture, AggregateOutermostTimeDimOverMonthAndDayFromMidYearStart) {
    // year(2) x month(12) x day(31) from 2025-03-15. Reducing "year" leaves month x day, which must start on
    // 2025-01-01 at (1, 1): day keeps no stale initial value of 15, and save walks the whole 2025 calendar.
    auto md = BinaryMetadata::from_element(
        Element()
            .set("version", "2")
            .set("initial_datetime", "2025-03-15T00:00:00")
            .set("unit", "MW")
            .set("dimensions", {"year", "month", "day"})
            .set("dimension_sizes", {2, 12, 31})
            .set("time_dimensions", {"year", "month", "day"})
            .set("frequencies", {"yearly", "monthly", "daily"})
            .set("labels", {"v1"})
    );
    write_binary(path_a, md, [](const std::vector<int64_t>& dims, size_t) {
        return static_cast<double>(10000 * dims[0] + 100 * dims[1] + dims[2]);
    });
    auto a = BinaryFile::open_file(path_a, 'r');
    auto out = Expression(a).aggregate("year", ExpressionAggregate::Operation::Sum);

    const auto jan_1 = std::chrono::system_clock::time_point{
        std::chrono::sys_days{std::chrono::year{2025} / std::chrono::January / 1}
    };
    EXPECT_EQ(out.get_metadata().initial_datetime, jan_1);
    EXPECT_EQ(out.get_metadata().dimensions[0].time->initial_value, 1);
    EXPECT_EQ(out.get_metadata().dimensions[1].time->initial_value, 1);

    out.save(path_out);
    auto vo = read_all_cells(path_out);
    ASSERT_EQ(vo.size(), 365u);
    EXPECT_DOUBLE_EQ(vo[0], 20101.0);    // Jan 1: 2026 only
    EXPECT_DOUBLE_EQ(vo[73], 30630.0);   // Mar 15: 10315 + 20315
    EXPECT_DOUBLE_EQ(vo[364], 32462.0);  // Dec 31: 11231 + 21231
}

TEST_F(ExpressionFixture, AggregateDimensionNotFoundThrows) {
    auto md = make_simple_metadata();
    write_binary(path_a, md, [](const std::vector<int64_t>&, size_t) { return 1.0; });
    auto a = BinaryFile::open_file(path_a, 'r');
    EXPECT_THROW(Expression(a).aggregate("nonexistent", ExpressionAggregate::Operation::Sum), std::runtime_error);
}

TEST_F(ExpressionFixture, AggregatePercentileMissingParamThrows) {
    auto md = make_simple_metadata();
    write_binary(path_a, md, [](const std::vector<int64_t>&, size_t) { return 1.0; });
    auto a = BinaryFile::open_file(path_a, 'r');
    EXPECT_THROW(Expression(a).aggregate("row", ExpressionAggregate::Operation::Percentile), std::runtime_error);
}

TEST_F(ExpressionFixture, AggregateSumExtraParamThrows) {
    auto md = make_simple_metadata();
    write_binary(path_a, md, [](const std::vector<int64_t>&, size_t) { return 1.0; });
    auto a = BinaryFile::open_file(path_a, 'r');
    EXPECT_THROW(Expression(a).aggregate("row", ExpressionAggregate::Operation::Sum, 0.5), std::runtime_error);
}

TEST_F(ExpressionFixture, AggregatePercentileOutOfRangeThrows) {
    auto md = make_simple_metadata();
    write_binary(path_a, md, [](const std::vector<int64_t>&, size_t) { return 1.0; });
    auto a = BinaryFile::open_file(path_a, 'r');
    EXPECT_THROW(Expression(a).aggregate("row", ExpressionAggregate::Operation::Percentile, 1.5), std::runtime_error);
    EXPECT_THROW(Expression(a).aggregate("row", ExpressionAggregate::Operation::Percentile, -0.1), std::runtime_error);
}

TEST_F(ExpressionFixture, AggregateChained) {
    // Start with 3 dims so chaining two reductions still leaves at least one dim
    // (BinaryMetadata::validate() requires dimensions.size() >= 1).
    auto md = BinaryMetadata::from_element(
        Element()
            .set("version", "2")
            .set("initial_datetime", "2025-01-01T00:00:00")
            .set("unit", "MW")
            .set("dimensions", {"row", "col", "depth"})
            .set("dimension_sizes", {3, 2, 2})
            .set("labels", {"v1"})
    );
    write_binary(path_a, md, [](const std::vector<int64_t>&, size_t) { return 2.0; });
    auto a = BinaryFile::open_file(path_a, 'r');
    Expression(a)
        .aggregate("row", ExpressionAggregate::Operation::Sum)
        .aggregate("col", ExpressionAggregate::Operation::Sum)
        .save(path_out);

    // Output dims = [depth(2)] × 1 label = 2 cells. Each cell sums 3 rows × 2 cols of 2.0 = 12.0.
    auto vo = read_all_cells(path_out);
    ASSERT_EQ(vo.size(), 2u);
    EXPECT_DOUBLE_EQ(vo[0], 12.0);
    EXPECT_DOUBLE_EQ(vo[1], 12.0);
}

TEST_F(ExpressionFixture, AggregateComposedWithBinary) {
    auto md = make_simple_metadata();
    write_binary(path_a, md, [](const std::vector<int64_t>& dims, size_t k) {
        return static_cast<double>(dims[0] * 10 + dims[1] + static_cast<int64_t>(k));
    });
    write_binary(path_b, md, [](const std::vector<int64_t>& dims, size_t k) {
        return static_cast<double>(dims[0] + dims[1] + static_cast<int64_t>(k));
    });
    auto a = BinaryFile::open_file(path_a, 'r');
    auto b = BinaryFile::open_file(path_b, 'r');
    (Expression(a) + Expression(b)).aggregate("row", ExpressionAggregate::Operation::Sum).save(path_out);

    auto vo = read_all_cells(path_out);
    ASSERT_EQ(vo.size(), 4u);
    // (a+b) at (r, c, k) = (r*10 + c + k) + (r + c + k) = 11r + 2c + 2k.
    // Sum over r=1..3 = 11*(1+2+3) + 3*(2c + 2k) = 66 + 6c + 6k.
    EXPECT_DOUBLE_EQ(vo[0], 66.0 + 6.0 * 1 + 0.0);  // c=1, k=0
    EXPECT_DOUBLE_EQ(vo[1], 66.0 + 6.0 * 1 + 6.0);  // c=1, k=1
    EXPECT_DOUBLE_EQ(vo[2], 66.0 + 6.0 * 2 + 0.0);  // c=2, k=0
    EXPECT_DOUBLE_EQ(vo[3], 66.0 + 6.0 * 2 + 6.0);  // c=2, k=1
}

// =============================================================================
// ExpressionAggregateAgents — label-axis (column) aggregation
// =============================================================================

TEST_F(ExpressionFixture, AgentSumReducesLabels) {
    auto md = make_simple_metadata();
    write_binary(path_a, md, [](const std::vector<int64_t>& dims, size_t k) {
        return static_cast<double>(dims[0] * 10 + dims[1] + static_cast<int64_t>(k));
    });
    auto a = BinaryFile::open_file(path_a, 'r');
    auto out = Expression(a).aggregate_agents(ExpressionAggregateAgents::Operation::Sum);
    out.save(path_out);

    const auto& m = out.get_metadata();
    ASSERT_EQ(m.labels.size(), 1u);
    EXPECT_EQ(m.labels[0], "sum");
    ASSERT_EQ(m.dimensions.size(), 2u);

    auto vo = read_all_cells(path_out);
    // 3 rows × 2 cols × 1 label = 6 cells. Each = (10r + c) + (10r + c + 1) = 20r + 2c + 1.
    ASSERT_EQ(vo.size(), 6u);
    auto expected = [](int64_t r, int64_t c) { return static_cast<double>(20 * r + 2 * c + 1); };
    EXPECT_DOUBLE_EQ(vo[0], expected(1, 1));
    EXPECT_DOUBLE_EQ(vo[1], expected(1, 2));
    EXPECT_DOUBLE_EQ(vo[2], expected(2, 1));
    EXPECT_DOUBLE_EQ(vo[3], expected(2, 2));
    EXPECT_DOUBLE_EQ(vo[4], expected(3, 1));
    EXPECT_DOUBLE_EQ(vo[5], expected(3, 2));
}

TEST_F(ExpressionFixture, AgentMeanReducesLabels) {
    auto md = make_simple_metadata();
    write_binary(path_a, md, [](const std::vector<int64_t>& dims, size_t k) {
        return static_cast<double>(dims[0] * 10 + dims[1] + static_cast<int64_t>(k));
    });
    auto a = BinaryFile::open_file(path_a, 'r');
    auto out = Expression(a).aggregate_agents(ExpressionAggregateAgents::Operation::Mean);
    out.save(path_out);

    const auto& m = out.get_metadata();
    EXPECT_EQ(m.labels[0], "mean");

    auto vo = read_all_cells(path_out);
    // mean = ((10r + c) + (10r + c + 1)) / 2 = 10r + c + 0.5
    EXPECT_DOUBLE_EQ(vo[0], 11.5);  // r=1, c=1
    EXPECT_DOUBLE_EQ(vo[1], 12.5);  // r=1, c=2
}

TEST_F(ExpressionFixture, AgentMinReducesLabels) {
    auto md = make_simple_metadata();
    write_binary(path_a, md, [](const std::vector<int64_t>& dims, size_t k) {
        return static_cast<double>(dims[0] * 10 + dims[1] + static_cast<int64_t>(k));
    });
    auto a = BinaryFile::open_file(path_a, 'r');
    auto out = Expression(a).aggregate_agents(ExpressionAggregateAgents::Operation::Min);
    out.save(path_out);

    EXPECT_EQ(out.get_metadata().labels[0], "min");
    auto vo = read_all_cells(path_out);
    // Min between (10r + c) and (10r + c + 1) = (10r + c).
    EXPECT_DOUBLE_EQ(vo[0], 11.0);
    EXPECT_DOUBLE_EQ(vo[1], 12.0);
}

TEST_F(ExpressionFixture, AgentMaxReducesLabels) {
    auto md = make_simple_metadata();
    write_binary(path_a, md, [](const std::vector<int64_t>& dims, size_t k) {
        return static_cast<double>(dims[0] * 10 + dims[1] + static_cast<int64_t>(k));
    });
    auto a = BinaryFile::open_file(path_a, 'r');
    auto out = Expression(a).aggregate_agents(ExpressionAggregateAgents::Operation::Max);
    out.save(path_out);

    EXPECT_EQ(out.get_metadata().labels[0], "max");
    auto vo = read_all_cells(path_out);
    // Max between (10r + c) and (10r + c + 1) = (10r + c + 1).
    EXPECT_DOUBLE_EQ(vo[0], 12.0);
    EXPECT_DOUBLE_EQ(vo[1], 13.0);
}

TEST_F(ExpressionFixture, AgentPercentileReducesLabels) {
    auto md = make_simple_metadata();
    write_binary(path_a, md, [](const std::vector<int64_t>& dims, size_t k) {
        return static_cast<double>(dims[0] * 10 + dims[1] + static_cast<int64_t>(k));
    });
    auto a = BinaryFile::open_file(path_a, 'r');
    auto out = Expression(a).aggregate_agents(ExpressionAggregateAgents::Operation::Percentile, 0.5);
    out.save(path_out);

    EXPECT_EQ(out.get_metadata().labels[0], "percentile");
    auto vo = read_all_cells(path_out);
    // Median of two values (a, a+1) = a + 0.5 = 10r + c + 0.5
    EXPECT_DOUBLE_EQ(vo[0], 11.5);
}

TEST_F(ExpressionFixture, AgentSkipsNaNs) {
    auto md = make_simple_metadata();
    const double kNan = std::numeric_limits<double>::quiet_NaN();
    write_binary(path_a, md, [kNan](const std::vector<int64_t>& dims, size_t k) {
        if (k == 0) {
            return kNan;
        }
        return static_cast<double>(dims[0] * 10 + dims[1] + static_cast<int64_t>(k));
    });
    auto a = BinaryFile::open_file(path_a, 'r');
    Expression(a).aggregate_agents(ExpressionAggregateAgents::Operation::Sum).save(path_out);

    auto vo = read_all_cells(path_out);
    // Only label k=1 contributes; sum = single value = 10r + c + 1.
    EXPECT_DOUBLE_EQ(vo[0], 12.0);  // r=1, c=1
    EXPECT_DOUBLE_EQ(vo[1], 13.0);  // r=1, c=2
}

TEST_F(ExpressionFixture, AgentAllNaNProducesNaN) {
    auto md = make_simple_metadata();
    const double kNan = std::numeric_limits<double>::quiet_NaN();
    write_binary(path_a, md, [kNan](const std::vector<int64_t>&, size_t) { return kNan; });
    auto a = BinaryFile::open_file(path_a, 'r');
    Expression(a).aggregate_agents(ExpressionAggregateAgents::Operation::Sum).save(path_out);

    auto vo = read_all_cells(path_out);
    for (double v : vo) {
        EXPECT_TRUE(std::isnan(v));
    }
}

TEST_F(ExpressionFixture, AgentPreservesDimensions) {
    auto md = BinaryMetadata::from_element(
        Element()
            .set("version", "2")
            .set("initial_datetime", "2025-01-01T00:00:00")
            .set("unit", "MW")
            .set("dimensions", {"year", "scenario"})
            .set("dimension_sizes", {2, 3})
            .set("time_dimensions", {"year"})
            .set("frequencies", {"yearly"})
            .set("labels", {"v1", "v2", "v3"})
    );
    write_binary(path_a, md, [](const std::vector<int64_t>&, size_t) { return 1.0; });
    auto a = BinaryFile::open_file(path_a, 'r');
    auto out = Expression(a).aggregate_agents(ExpressionAggregateAgents::Operation::Mean);
    const auto& m = out.get_metadata();

    EXPECT_EQ(m.unit, "MW");
    ASSERT_EQ(m.dimensions.size(), 2u);
    EXPECT_EQ(m.dimensions[0].name, "year");
    EXPECT_EQ(m.dimensions[0].size, 2);
    EXPECT_TRUE(m.dimensions[0].is_time_dimension());
    EXPECT_EQ(m.dimensions[1].name, "scenario");
    EXPECT_EQ(m.dimensions[1].size, 3);
    EXPECT_EQ(m.number_of_time_dimensions(), 1);
    EXPECT_EQ(m.labels.size(), 1u);
    EXPECT_EQ(m.labels[0], "mean");
}

TEST_F(ExpressionFixture, AgentPercentileMissingParamThrows) {
    auto md = make_simple_metadata();
    write_binary(path_a, md, [](const std::vector<int64_t>&, size_t) { return 1.0; });
    auto a = BinaryFile::open_file(path_a, 'r');
    EXPECT_THROW(Expression(a).aggregate_agents(ExpressionAggregateAgents::Operation::Percentile), std::runtime_error);
}

TEST_F(ExpressionFixture, AgentPercentileOutOfRangeThrows) {
    auto md = make_simple_metadata();
    write_binary(path_a, md, [](const std::vector<int64_t>&, size_t) { return 1.0; });
    auto a = BinaryFile::open_file(path_a, 'r');
    EXPECT_THROW(
        Expression(a).aggregate_agents(ExpressionAggregateAgents::Operation::Percentile, 1.5),
        std::runtime_error
    );
    EXPECT_THROW(
        Expression(a).aggregate_agents(ExpressionAggregateAgents::Operation::Percentile, -0.1),
        std::runtime_error
    );
}

TEST_F(ExpressionFixture, AgentChainedAfterAggregate) {
    auto md = make_simple_metadata();
    write_binary(path_a, md, [](const std::vector<int64_t>&, size_t) { return 3.0; });
    auto a = BinaryFile::open_file(path_a, 'r');
    // One aggregation enum: the same spelling drives both the dimension and the label-axis reduction.
    Expression(a)
        .aggregate("row", ExpressionAggregate::Operation::Sum)
        .aggregate_agents(ExpressionAggregate::Operation::Mean)
        .save(path_out);

    // After reducing row(3) and agents(2): output dims=[col(2)], labels=["mean"] = 2 cells.
    // First sum over 3 rows of 3.0 → 9.0 in each (col, k). Then mean across 2 labels → 9.0.
    auto vo = read_all_cells(path_out);
    ASSERT_EQ(vo.size(), 2u);
    EXPECT_DOUBLE_EQ(vo[0], 9.0);
    EXPECT_DOUBLE_EQ(vo[1], 9.0);
}

TEST_F(ExpressionFixture, AgentSaveProducesReadableFile) {
    auto md = make_simple_metadata();
    write_binary(path_a, md, [](const std::vector<int64_t>& dims, size_t k) {
        return static_cast<double>(dims[0] + dims[1] + static_cast<int64_t>(k));
    });
    auto a = BinaryFile::open_file(path_a, 'r');
    Expression(a).aggregate_agents(ExpressionAggregateAgents::Operation::Sum).save(path_out);

    auto reopened = BinaryFile::open_file(path_out, 'r');
    const auto& m = reopened.get_metadata();
    EXPECT_EQ(m.labels.size(), 1u);
    EXPECT_EQ(m.labels[0], "sum");
    EXPECT_EQ(m.dimensions.size(), 2u);
    EXPECT_EQ(m.unit, "MW");
}

TEST_F(ExpressionFixture, SaveAcceptsClosedInputs) {
    auto md = make_simple_metadata();
    write_binary(path_a, md, [](const std::vector<int64_t>& dims, size_t k) {
        return static_cast<double>(dims[0] * 10 + dims[1] + static_cast<int64_t>(k));
    });
    write_binary(path_b, md, [](const std::vector<int64_t>&, size_t) { return 1.0; });

    BinaryFile a(path_a);  // unopened; metadata loaded from disk at Expression construction
    BinaryFile b(path_b);
    EXPECT_FALSE(a.is_open());
    EXPECT_FALSE(b.is_open());

    Expression e = Expression(a) + Expression(b) * 2.0;
    e.save(path_out);

    // User-supplied BinaryFiles are untouched.
    EXPECT_FALSE(a.is_open());
    EXPECT_FALSE(b.is_open());

    auto va = read_all_cells(path_a);
    auto vb = read_all_cells(path_b);
    auto vo = read_all_cells(path_out);
    ASSERT_EQ(va.size(), vo.size());
    for (size_t i = 0; i < va.size(); ++i) {
        EXPECT_DOUBLE_EQ(vo[i], va[i] + vb[i] * 2.0);
    }
}

TEST_F(ExpressionFixture, SaveDoesNotMutatePreOpenedInputs) {
    auto md = make_simple_metadata();
    write_binary(path_a, md, [](const std::vector<int64_t>& dims, size_t k) {
        return static_cast<double>(dims[0] + dims[1] + static_cast<int64_t>(k));
    });
    write_binary(path_b, md, [](const std::vector<int64_t>&, size_t) { return 7.0; });

    auto a = BinaryFile::open_file(path_a, 'r');  // pre-opened by caller
    BinaryFile b(path_b);                         // closed
    EXPECT_TRUE(a.is_open());
    EXPECT_FALSE(b.is_open());

    Expression e = Expression(a) + Expression(b);
    e.save(path_out);

    // save() reads from its own internal handles; it never touches the caller's BinaryFiles.
    EXPECT_TRUE(a.is_open());
    EXPECT_FALSE(b.is_open());

    auto va = read_all_cells(path_a);
    auto vb = read_all_cells(path_b);
    auto vo = read_all_cells(path_out);
    ASSERT_EQ(va.size(), vo.size());
    for (size_t i = 0; i < va.size(); ++i) {
        EXPECT_DOUBLE_EQ(vo[i], va[i] + vb[i]);
    }
}

TEST_F(ExpressionFixture, SaveReleasesInternalHandlesOnDestruction) {
    auto md = make_simple_metadata();
    write_binary(path_a, md, [](const std::vector<int64_t>&, size_t) { return 1.0; });

    {
        BinaryFile a(path_a);
        Expression e = Expression(a) + 1.0;
        e.save(path_out);
    }  // Expression goes out of scope here -> ExpressionFile destroyed -> internal BinaryFile closed.

    // path_a is now free to be re-opened in write mode.
    auto reopened_writer = BinaryFile::open_file(path_a, 'w', md);  // must not throw
    EXPECT_TRUE(reopened_writer.is_open());
}

TEST_F(ExpressionFixture, UnaryNegate) {
    auto md = make_simple_metadata();
    write_binary(path_a, md, [](const std::vector<int64_t>& dims, size_t k) {
        return static_cast<double>(dims[0] * 100 + dims[1] * 10 + static_cast<int64_t>(k));
    });
    auto a = BinaryFile::open_file(path_a, 'r');
    Expression e = -Expression(a);
    e.save(path_out);

    auto va = read_all_cells(path_a);
    auto vo = read_all_cells(path_out);
    ASSERT_EQ(va.size(), vo.size());
    for (size_t i = 0; i < va.size(); ++i) {
        EXPECT_DOUBLE_EQ(vo[i], -va[i]);
    }
}

TEST_F(ExpressionFixture, UnaryAbs) {
    auto md = make_simple_metadata();
    write_binary(path_a, md, [](const std::vector<int64_t>& dims, size_t k) {
        // Alternate sign so abs has work to do.
        const double v = static_cast<double>(dims[0] * 10 + dims[1] + static_cast<int64_t>(k));
        return (dims[0] % 2 == 0) ? -v : v;
    });
    auto a = BinaryFile::open_file(path_a, 'r');
    Expression e = abs(Expression(a));
    e.save(path_out);

    auto va = read_all_cells(path_a);
    auto vo = read_all_cells(path_out);
    ASSERT_EQ(va.size(), vo.size());
    for (size_t i = 0; i < va.size(); ++i) {
        EXPECT_DOUBLE_EQ(vo[i], std::abs(va[i]));
    }
}

TEST_F(ExpressionFixture, UnarySqrt) {
    auto md = make_simple_metadata();
    write_binary(path_a, md, [](const std::vector<int64_t>& dims, size_t k) {
        return static_cast<double>(dims[0] * 100 + dims[1] * 10 + static_cast<int64_t>(k) + 1);  // > 0
    });
    auto a = BinaryFile::open_file(path_a, 'r');
    Expression e = sqrt(Expression(a));
    e.save(path_out);

    auto va = read_all_cells(path_a);
    auto vo = read_all_cells(path_out);
    ASSERT_EQ(va.size(), vo.size());
    for (size_t i = 0; i < va.size(); ++i) {
        EXPECT_DOUBLE_EQ(vo[i], std::sqrt(va[i]));
    }
}

TEST_F(ExpressionFixture, UnarySqrtPropagatesNaNOnNegative) {
    auto md = make_simple_metadata();
    write_binary(path_a, md, [](const std::vector<int64_t>&, size_t) { return -1.0; });
    auto a = BinaryFile::open_file(path_a, 'r');
    Expression e = sqrt(Expression(a));
    e.save(path_out);

    auto vo = read_all_cells(path_out);
    for (size_t i = 0; i < vo.size(); ++i) {
        EXPECT_TRUE(std::isnan(vo[i]));
    }
}

TEST_F(ExpressionFixture, UnaryLog) {
    auto md = make_simple_metadata();
    write_binary(path_a, md, [](const std::vector<int64_t>& dims, size_t k) {
        return static_cast<double>(dims[0] * 10 + dims[1] + static_cast<int64_t>(k) + 1);  // > 0
    });
    auto a = BinaryFile::open_file(path_a, 'r');
    Expression e = log(Expression(a));
    e.save(path_out);

    auto va = read_all_cells(path_a);
    auto vo = read_all_cells(path_out);
    ASSERT_EQ(va.size(), vo.size());
    for (size_t i = 0; i < va.size(); ++i) {
        EXPECT_DOUBLE_EQ(vo[i], std::log(va[i]));
    }
}

TEST_F(ExpressionFixture, UnaryExp) {
    auto md = make_simple_metadata();
    // Small magnitudes keep exp() in a comfortable numerical range.
    write_binary(path_a, md, [](const std::vector<int64_t>& dims, size_t k) {
        return static_cast<double>(dims[0] + dims[1] + static_cast<int64_t>(k)) * 0.1;
    });
    auto a = BinaryFile::open_file(path_a, 'r');
    Expression e = exp(Expression(a));
    e.save(path_out);

    auto va = read_all_cells(path_a);
    auto vo = read_all_cells(path_out);
    ASSERT_EQ(va.size(), vo.size());
    for (size_t i = 0; i < va.size(); ++i) {
        EXPECT_DOUBLE_EQ(vo[i], std::exp(va[i]));
    }
}

TEST_F(ExpressionFixture, UnaryMetadataPreserved) {
    auto md = make_simple_metadata();
    write_binary(path_a, md, [](const std::vector<int64_t>&, size_t) { return 1.0; });
    auto a = BinaryFile::open_file(path_a, 'r');
    Expression neg = -Expression(a);

    const auto& m = neg.get_metadata();
    EXPECT_EQ(m.unit, "MW");
    ASSERT_EQ(m.dimensions.size(), 2u);
    EXPECT_EQ(m.dimensions[0].name, "row");
    EXPECT_EQ(m.dimensions[0].size, 3);
    EXPECT_EQ(m.dimensions[1].name, "col");
    EXPECT_EQ(m.dimensions[1].size, 2);
    ASSERT_EQ(m.labels.size(), 2u);
    EXPECT_EQ(m.labels[0], "val1");
    EXPECT_EQ(m.labels[1], "val2");
}

TEST_F(ExpressionFixture, UnaryComposes) {
    auto md = make_simple_metadata();
    write_binary(path_a, md, [](const std::vector<int64_t>& dims, size_t k) {
        return static_cast<double>(dims[0] * 10 + dims[1] + static_cast<int64_t>(k));
    });
    auto a = BinaryFile::open_file(path_a, 'r');
    Expression e = abs(-Expression(a));
    e.save(path_out);

    auto va = read_all_cells(path_a);
    auto vo = read_all_cells(path_out);
    ASSERT_EQ(va.size(), vo.size());
    for (size_t i = 0; i < va.size(); ++i) {
        EXPECT_DOUBLE_EQ(vo[i], std::abs(va[i]));
    }
}

TEST_F(ExpressionFixture, UnaryComposesWithBinary) {
    // Spot-check that -(a + b) parses cleanly and produces the expected result.
    auto md = make_simple_metadata();
    write_binary(path_a, md, [](const std::vector<int64_t>& dims, size_t k) {
        return static_cast<double>(dims[0] + dims[1] + static_cast<int64_t>(k));
    });
    write_binary(path_b, md, [](const std::vector<int64_t>& dims, size_t k) {
        return static_cast<double>(dims[0] * 2 + dims[1] + static_cast<int64_t>(k));
    });
    auto a = BinaryFile::open_file(path_a, 'r');
    auto b = BinaryFile::open_file(path_b, 'r');
    Expression e = -(Expression(a) + Expression(b));
    e.save(path_out);

    auto va = read_all_cells(path_a);
    auto vb = read_all_cells(path_b);
    auto vo = read_all_cells(path_out);
    ASSERT_EQ(va.size(), vo.size());
    for (size_t i = 0; i < va.size(); ++i) {
        EXPECT_DOUBLE_EQ(vo[i], -(va[i] + vb[i]));
    }
}

TEST_F(ExpressionFixture, IfElseSelectsByCondition) {
    // cond: nonzero at row 1, zero at rows 2-3
    auto md = make_simple_metadata();
    write_binary(path_a, md, [](const std::vector<int64_t>& dims, size_t /*k*/) {
        return (dims[0] == 1) ? 1.0 : 0.0;  // condition
    });
    write_binary(path_b, md, [](const std::vector<int64_t>& dims, size_t k) {
        return static_cast<double>(dims[0] * 100 + dims[1] * 10 + static_cast<int64_t>(k));  // then
    });
    write_binary(path_c, md, [](const std::vector<int64_t>& dims, size_t k) {
        return -static_cast<double>(dims[0] * 100 + dims[1] * 10 + static_cast<int64_t>(k));  // else
    });

    auto cond = BinaryFile::open_file(path_a, 'r');
    auto then_v = BinaryFile::open_file(path_b, 'r');
    auto else_v = BinaryFile::open_file(path_c, 'r');
    Expression e = ifelse(Expression(cond), Expression(then_v), Expression(else_v));
    e.save(path_out);

    auto vc = read_all_cells(path_a);
    auto vt = read_all_cells(path_b);
    auto ve = read_all_cells(path_c);
    auto vo = read_all_cells(path_out);
    ASSERT_EQ(vc.size(), vo.size());
    for (size_t i = 0; i < vo.size(); ++i) {
        const double expected = (vc[i] != 0.0) ? vt[i] : ve[i];
        EXPECT_DOUBLE_EQ(vo[i], expected) << " at index " << i;
    }
}

TEST_F(ExpressionFixture, IfElsePropagatesNaNInCondition) {
    auto md = make_simple_metadata();
    const double nan_v = std::numeric_limits<double>::quiet_NaN();
    // cond: NaN at (1,1), 1 elsewhere
    write_binary(path_a, md, [&](const std::vector<int64_t>& dims, size_t /*k*/) {
        return (dims[0] == 1 && dims[1] == 1) ? nan_v : 1.0;
    });
    write_binary(path_b, md, [](const std::vector<int64_t>&, size_t) { return 7.0; });
    write_binary(path_c, md, [](const std::vector<int64_t>&, size_t) { return -7.0; });

    auto cond = BinaryFile::open_file(path_a, 'r');
    auto then_v = BinaryFile::open_file(path_b, 'r');
    auto else_v = BinaryFile::open_file(path_c, 'r');
    Expression e = ifelse(Expression(cond), Expression(then_v), Expression(else_v));
    e.save(path_out);

    auto reopened = BinaryFile::open_file(path_out, 'r');
    auto cell_11 = reopened.read({{"row", 1}, {"col", 1}}, true);
    auto cell_22 = reopened.read({{"row", 2}, {"col", 2}}, true);
    EXPECT_TRUE(std::isnan(cell_11[0]));
    EXPECT_TRUE(std::isnan(cell_11[1]));
    EXPECT_DOUBLE_EQ(cell_22[0], 7.0);
    EXPECT_DOUBLE_EQ(cell_22[1], 7.0);
}

TEST_F(ExpressionFixture, IfElseUnselectedBranchNaNDoesNotPropagate) {
    auto md = make_simple_metadata();
    const double nan_v = std::numeric_limits<double>::quiet_NaN();
    // cond is always 1 (true) -> only `then` matters; else NaN is irrelevant.
    write_binary(path_a, md, [](const std::vector<int64_t>&, size_t) { return 1.0; });
    write_binary(path_b, md, [](const std::vector<int64_t>&, size_t) { return 42.0; });
    write_binary(path_c, md, [&](const std::vector<int64_t>&, size_t) { return nan_v; });

    auto cond = BinaryFile::open_file(path_a, 'r');
    auto then_v = BinaryFile::open_file(path_b, 'r');
    auto else_v = BinaryFile::open_file(path_c, 'r');
    Expression e = ifelse(Expression(cond), Expression(then_v), Expression(else_v));
    e.save(path_out);

    auto vo = read_all_cells(path_out);
    for (double v : vo) {
        EXPECT_DOUBLE_EQ(v, 42.0);
    }
}

TEST_F(ExpressionFixture, IfElseBroadcastsConditionSizeOneDim) {
    auto md_cond = BinaryMetadata::from_element(
        Element()
            .set("version", "2")
            .set("initial_datetime", "2025-01-01T00:00:00")
            .set("unit", "flag")
            .set("dimensions", {"row", "col"})
            .set("dimension_sizes", {1, 2})  // broadcast row
            .set("labels", {"val1", "val2"})
    );
    auto md_full = make_simple_metadata();
    // cond at row=1 is [1, 0] for col=1, col=2 respectively (per-column mask)
    write_binary(path_a, md_cond, [](const std::vector<int64_t>& dims, size_t /*k*/) {
        return (dims[1] == 1) ? 1.0 : 0.0;
    });
    write_binary(path_b, md_full, [](const std::vector<int64_t>&, size_t) { return 100.0; });
    write_binary(path_c, md_full, [](const std::vector<int64_t>&, size_t) { return -100.0; });

    auto cond = BinaryFile::open_file(path_a, 'r');
    auto then_v = BinaryFile::open_file(path_b, 'r');
    auto else_v = BinaryFile::open_file(path_c, 'r');
    Expression e = ifelse(Expression(cond), Expression(then_v), Expression(else_v));
    e.save(path_out);

    // Output row=3 (from full), col=2 (matches). For all rows: col=1 selects then (100),
    // col=2 selects else (-100). Condition's size-1 row dim broadcasts.
    auto reopened = BinaryFile::open_file(path_out, 'r');
    EXPECT_EQ(reopened.get_metadata().dimensions[0].size, 3);
    for (int64_t r = 1; r <= 3; ++r) {
        auto cell_r1 = reopened.read({{"row", r}, {"col", 1}}, true);
        auto cell_r2 = reopened.read({{"row", r}, {"col", 2}}, true);
        EXPECT_DOUBLE_EQ(cell_r1[0], 100.0);
        EXPECT_DOUBLE_EQ(cell_r2[0], -100.0);
    }
}

TEST_F(ExpressionFixture, IfElseBroadcastsLabels) {
    auto md_single = BinaryMetadata::from_element(
        Element()
            .set("version", "2")
            .set("initial_datetime", "2025-01-01T00:00:00")
            .set("unit", "flag")
            .set("dimensions", {"row", "col"})
            .set("dimension_sizes", {3, 2})
            .set("labels", {"only"})
    );                                      // 1 label
    auto md_full = make_simple_metadata();  // 2 labels
    write_binary(path_a, md_single, [](const std::vector<int64_t>& dims, size_t /*k*/) {
        return (dims[0] == 1) ? 1.0 : 0.0;
    });
    write_binary(path_b, md_full, [](const std::vector<int64_t>& dims, size_t k) {
        return static_cast<double>(dims[0] * 10 + dims[1] + static_cast<int64_t>(k));
    });
    write_binary(path_c, md_full, [](const std::vector<int64_t>& dims, size_t k) {
        return -static_cast<double>(dims[0] * 10 + dims[1] + static_cast<int64_t>(k));
    });

    auto cond = BinaryFile::open_file(path_a, 'r');
    auto then_v = BinaryFile::open_file(path_b, 'r');
    auto else_v = BinaryFile::open_file(path_c, 'r');
    Expression e = ifelse(Expression(cond), Expression(then_v), Expression(else_v));
    e.save(path_out);

    auto reopened = BinaryFile::open_file(path_out, 'r');
    ASSERT_EQ(reopened.get_metadata().labels.size(), 2u);
    auto cell_11 = reopened.read({{"row", 1}, {"col", 1}}, true);
    auto cell_22 = reopened.read({{"row", 2}, {"col", 2}}, true);
    // row=1: cond=1 -> then (positive); row=2: cond=0 -> else (negative).
    EXPECT_DOUBLE_EQ(cell_11[0], 1.0 * 10 + 1.0 + 0);
    EXPECT_DOUBLE_EQ(cell_11[1], 1.0 * 10 + 1.0 + 1);
    EXPECT_DOUBLE_EQ(cell_22[0], -(2.0 * 10 + 2.0 + 0));
    EXPECT_DOUBLE_EQ(cell_22[1], -(2.0 * 10 + 2.0 + 1));
}

TEST_F(ExpressionFixture, IfElseSingleLabelOperandsTakeThenLabels) {
    // Every operand has a single label, each named differently: the output takes the then label.
    write_binary(path_a, make_single_label_metadata("c", "flag"), [](const std::vector<int64_t>& dims, size_t /*k*/) {
        return (dims[0] == 1) ? 1.0 : 0.0;
    });
    write_binary(path_b, make_single_label_metadata("t"), [](const std::vector<int64_t>&, size_t) { return 10.0; });
    write_binary(path_c, make_single_label_metadata("e"), [](const std::vector<int64_t>&, size_t) { return 20.0; });

    auto cond = BinaryFile::open_file(path_a, 'r');
    auto then_v = BinaryFile::open_file(path_b, 'r');
    auto else_v = BinaryFile::open_file(path_c, 'r');
    Expression e = ifelse(Expression(cond), Expression(then_v), Expression(else_v));
    EXPECT_EQ(e.get_metadata().labels, std::vector<std::string>{"t"});
    e.save(path_out);

    auto vc = read_all_cells(path_a);
    auto vo = read_all_cells(path_out);
    ASSERT_EQ(vo.size(), vc.size());
    for (size_t i = 0; i < vo.size(); ++i) {
        EXPECT_DOUBLE_EQ(vo[i], (vc[i] != 0.0) ? 10.0 : 20.0) << " at index " << i;
    }
}

TEST_F(ExpressionFixture, IfElseDimensionsFollowConditionAndDatetimeFollowsThen) {
    // Output dimensions come condition-first. With no time dimension anywhere, initial_datetime comes
    // from the then operand, not the condition.
    auto md_cond = BinaryMetadata::from_element(
        Element()
            .set("version", "2")
            .set("initial_datetime", "2030-01-01T00:00:00")
            .set("unit", "flag")
            .set("dimensions", {"scenario"})
            .set("dimension_sizes", {2})
            .set("labels", {"c"})
    );
    auto md_branch = BinaryMetadata::from_element(
        Element()
            .set("version", "2")
            .set("initial_datetime", "2025-01-01T00:00:00")
            .set("unit", "MW")
            .set("dimensions", {"row"})
            .set("dimension_sizes", {3})
            .set("labels", {"val1", "val2"})
    );
    write_binary(path_a, md_cond, [](const std::vector<int64_t>& dims, size_t /*k*/) {
        return (dims[0] == 1) ? 1.0 : 0.0;
    });
    write_binary(path_b, md_branch, [](const std::vector<int64_t>&, size_t) { return 10.0; });
    write_binary(path_c, md_branch, [](const std::vector<int64_t>&, size_t) { return 20.0; });

    auto cond = BinaryFile::open_file(path_a, 'r');
    auto then_v = BinaryFile::open_file(path_b, 'r');
    auto else_v = BinaryFile::open_file(path_c, 'r');
    Expression e = ifelse(Expression(cond), Expression(then_v), Expression(else_v));

    const auto& m = e.get_metadata();
    ASSERT_EQ(m.dimensions.size(), 2u);
    EXPECT_EQ(m.dimensions[0].name, "scenario");
    EXPECT_EQ(m.dimensions[0].size, 2);
    EXPECT_EQ(m.dimensions[1].name, "row");
    EXPECT_EQ(m.dimensions[1].size, 3);
    EXPECT_EQ(m.labels, (std::vector<std::string>{"val1", "val2"}));
    EXPECT_EQ(m.unit, "MW");
    EXPECT_TRUE(m.initial_datetime == then_v.get_metadata().initial_datetime);
    EXPECT_FALSE(m.initial_datetime == cond.get_metadata().initial_datetime);

    e.save(path_out);
    auto reopened = BinaryFile::open_file(path_out, 'r');
    auto cell_12 = reopened.read({{"scenario", 1}, {"row", 2}}, true);
    auto cell_23 = reopened.read({{"scenario", 2}, {"row", 3}}, true);
    EXPECT_DOUBLE_EQ(cell_12[0], 10.0);
    EXPECT_DOUBLE_EQ(cell_12[1], 10.0);
    EXPECT_DOUBLE_EQ(cell_23[0], 20.0);
    EXPECT_DOUBLE_EQ(cell_23[1], 20.0);
}

TEST_F(ExpressionFixture, IfElseUnitMismatchThenElseThrows) {
    auto md_t = make_simple_metadata();  // unit "MW"
    auto md_f = BinaryMetadata::from_element(
        Element()
            .set("version", "2")
            .set("initial_datetime", "2025-01-01T00:00:00")
            .set("unit", "kWh")
            .set("dimensions", {"row", "col"})
            .set("dimension_sizes", {3, 2})
            .set("labels", {"val1", "val2"})
    );
    write_binary(path_a, md_t, [](const std::vector<int64_t>&, size_t) { return 1.0; });
    write_binary(path_b, md_t, [](const std::vector<int64_t>&, size_t) { return 2.0; });
    write_binary(path_c, md_f, [](const std::vector<int64_t>&, size_t) { return 3.0; });

    auto cond = BinaryFile::open_file(path_a, 'r');
    auto then_v = BinaryFile::open_file(path_b, 'r');
    auto else_v = BinaryFile::open_file(path_c, 'r');
    EXPECT_THROW({ auto e = ifelse(Expression(cond), Expression(then_v), Expression(else_v)); }, std::runtime_error);
}

TEST_F(ExpressionFixture, IfElseConditionUnitIgnored) {
    // cond has a different unit than then/else; should succeed.
    auto md_cond = BinaryMetadata::from_element(
        Element()
            .set("version", "2")
            .set("initial_datetime", "2025-01-01T00:00:00")
            .set("unit", "flag")
            .set("dimensions", {"row", "col"})
            .set("dimension_sizes", {3, 2})
            .set("labels", {"val1", "val2"})
    );
    auto md_branch = make_simple_metadata();  // "MW"
    write_binary(path_a, md_cond, [](const std::vector<int64_t>&, size_t) { return 1.0; });
    write_binary(path_b, md_branch, [](const std::vector<int64_t>&, size_t) { return 10.0; });
    write_binary(path_c, md_branch, [](const std::vector<int64_t>&, size_t) { return 20.0; });

    auto cond = BinaryFile::open_file(path_a, 'r');
    auto then_v = BinaryFile::open_file(path_b, 'r');
    auto else_v = BinaryFile::open_file(path_c, 'r');
    Expression e = ifelse(Expression(cond), Expression(then_v), Expression(else_v));
    e.save(path_out);

    auto reopened = BinaryFile::open_file(path_out, 'r');
    EXPECT_EQ(reopened.get_metadata().unit, "MW");  // output unit = then.unit (== else.unit)
    auto vo = read_all_cells(path_out);
    for (double v : vo) {
        EXPECT_DOUBLE_EQ(v, 10.0);  // all cells select then (cond=1)
    }
}

TEST_F(ExpressionFixture, IfElseShapeMismatchThrows) {
    auto md_t = make_simple_metadata();  // 3x2
    auto md_f = BinaryMetadata::from_element(
        Element()
            .set("version", "2")
            .set("initial_datetime", "2025-01-01T00:00:00")
            .set("unit", "MW")
            .set("dimensions", {"row", "col"})
            .set("dimension_sizes", {4, 2})  // size 4 vs 3
            .set("labels", {"val1", "val2"})
    );
    write_binary(path_a, md_t, [](const std::vector<int64_t>&, size_t) { return 1.0; });
    write_binary(path_b, md_t, [](const std::vector<int64_t>&, size_t) { return 2.0; });
    write_binary(path_c, md_f, [](const std::vector<int64_t>&, size_t) { return 3.0; });

    auto cond = BinaryFile::open_file(path_a, 'r');
    auto then_v = BinaryFile::open_file(path_b, 'r');
    auto else_v = BinaryFile::open_file(path_c, 'r');
    EXPECT_THROW({ auto e = ifelse(Expression(cond), Expression(then_v), Expression(else_v)); }, std::runtime_error);
}

TEST_F(ExpressionFixture, IfElseChainsWithBinary) {
    // Verify ifelse composes with binary ops: 2 * ifelse(cond, a, b) + 1
    auto md = make_simple_metadata();
    write_binary(path_a, md, [](const std::vector<int64_t>& dims, size_t /*k*/) { return (dims[0] == 1) ? 1.0 : 0.0; });
    write_binary(path_b, md, [](const std::vector<int64_t>&, size_t) { return 10.0; });
    write_binary(path_c, md, [](const std::vector<int64_t>&, size_t) { return 20.0; });

    auto cond = BinaryFile::open_file(path_a, 'r');
    auto then_v = BinaryFile::open_file(path_b, 'r');
    auto else_v = BinaryFile::open_file(path_c, 'r');
    Expression e = 2.0 * ifelse(Expression(cond), Expression(then_v), Expression(else_v)) + 1.0;
    e.save(path_out);

    auto vc = read_all_cells(path_a);
    auto vo = read_all_cells(path_out);
    for (size_t i = 0; i < vo.size(); ++i) {
        const double base = (vc[i] != 0.0) ? 10.0 : 20.0;
        EXPECT_DOUBLE_EQ(vo[i], 2.0 * base + 1.0);
    }
}

// =============================================================================
// ExpressionSelectAgents — label-axis projection
// =============================================================================

TEST_F(ExpressionFixture, SelectAgentsSubset) {
    auto md = make_simple_metadata();
    write_binary(path_a, md, [](const std::vector<int64_t>& dims, size_t k) {
        return static_cast<double>(dims[0] * 10 + dims[1] + static_cast<int64_t>(k));
    });
    auto a = BinaryFile::open_file(path_a, 'r');
    auto out = Expression(a).select_agents({"val2"});
    out.save(path_out);

    const auto& m = out.get_metadata();
    ASSERT_EQ(m.labels.size(), 1u);
    EXPECT_EQ(m.labels[0], "val2");

    auto vo = read_all_cells(path_out);
    ASSERT_EQ(vo.size(), 6u);
    // val2 is k=1: cells = 10r + c + 1
    EXPECT_DOUBLE_EQ(vo[0], 12.0);  // r=1, c=1
    EXPECT_DOUBLE_EQ(vo[1], 13.0);  // r=1, c=2
    EXPECT_DOUBLE_EQ(vo[2], 22.0);  // r=2, c=1
    EXPECT_DOUBLE_EQ(vo[3], 23.0);
    EXPECT_DOUBLE_EQ(vo[4], 32.0);
    EXPECT_DOUBLE_EQ(vo[5], 33.0);
}

TEST_F(ExpressionFixture, SelectAgentsReorder) {
    auto md = make_simple_metadata();
    write_binary(path_a, md, [](const std::vector<int64_t>& dims, size_t k) {
        return static_cast<double>(dims[0] * 10 + dims[1] + static_cast<int64_t>(k));
    });
    auto a = BinaryFile::open_file(path_a, 'r');
    auto out = Expression(a).select_agents({"val2", "val1"});
    out.save(path_out);

    const auto& m = out.get_metadata();
    ASSERT_EQ(m.labels.size(), 2u);
    EXPECT_EQ(m.labels[0], "val2");
    EXPECT_EQ(m.labels[1], "val1");

    auto vo = read_all_cells(path_out);
    // Per cell pair: [val2 first (= 10r+c+1), val1 second (= 10r+c)]
    EXPECT_DOUBLE_EQ(vo[0], 12.0);  // r=1, c=1, val2
    EXPECT_DOUBLE_EQ(vo[1], 11.0);  // r=1, c=1, val1
}

TEST_F(ExpressionFixture, SelectAgentsDuplicateThrows) {
    auto md = make_simple_metadata();
    write_binary(path_a, md, [](const std::vector<int64_t>&, size_t k) { return static_cast<double>(k); });
    auto a = BinaryFile::open_file(path_a, 'r');

    // BinaryMetadata::validate requires unique labels, so duplicates are rejected at construction.
    EXPECT_THROW(Expression(a).select_agents({"val1", "val1"}), std::runtime_error);
}

TEST_F(ExpressionFixture, SelectAgentsMissingThrows) {
    auto md = make_simple_metadata();
    write_binary(path_a, md, [](const std::vector<int64_t>&, size_t) { return 1.0; });
    auto a = BinaryFile::open_file(path_a, 'r');
    EXPECT_THROW(Expression(a).select_agents({"nope"}), std::runtime_error);
}

TEST_F(ExpressionFixture, SelectAgentsAfterBinary) {
    auto md = make_simple_metadata();
    write_binary(path_a, md, [](const std::vector<int64_t>&, size_t k) { return 10.0 + static_cast<double>(k); });
    write_binary(path_b, md, [](const std::vector<int64_t>&, size_t k) { return 20.0 + static_cast<double>(k); });
    auto a = BinaryFile::open_file(path_a, 'r');
    auto b = BinaryFile::open_file(path_b, 'r');
    auto sum = Expression(a) + Expression(b);
    sum.select_agents({"val1"}).save(path_out);

    auto vo = read_all_cells(path_out);
    ASSERT_EQ(vo.size(), 6u);
    // val1 (k=0): 10 + 20 = 30 in every cell.
    for (double v : vo) {
        EXPECT_DOUBLE_EQ(v, 30.0);
    }
}

// =============================================================================
// ExpressionRenameAgents — label-axis rename
// =============================================================================

TEST_F(ExpressionFixture, RenameAgentsPartial) {
    auto md = make_simple_metadata();
    write_binary(path_a, md, [](const std::vector<int64_t>& dims, size_t k) {
        return static_cast<double>(dims[0] * 10 + dims[1] + static_cast<int64_t>(k));
    });
    auto a = BinaryFile::open_file(path_a, 'r');
    auto out = Expression(a).rename_agents({{"val1", "alpha"}});
    out.save(path_out);

    const auto& m = out.get_metadata();
    ASSERT_EQ(m.labels.size(), 2u);
    EXPECT_EQ(m.labels[0], "alpha");
    EXPECT_EQ(m.labels[1], "val2");

    auto orig = read_all_cells(path_a);
    auto renamed = read_all_cells(path_out);
    ASSERT_EQ(orig.size(), renamed.size());
    for (size_t i = 0; i < orig.size(); ++i) {
        EXPECT_DOUBLE_EQ(orig[i], renamed[i]);
    }
}

TEST_F(ExpressionFixture, RenameAgentsAll) {
    auto md = make_simple_metadata();
    write_binary(path_a, md, [](const std::vector<int64_t>&, size_t) { return 1.0; });
    auto a = BinaryFile::open_file(path_a, 'r');
    auto out = Expression(a).rename_agents({{"val1", "alpha"}, {"val2", "beta"}});

    const auto& m = out.get_metadata();
    ASSERT_EQ(m.labels.size(), 2u);
    EXPECT_EQ(m.labels[0], "alpha");
    EXPECT_EQ(m.labels[1], "beta");
}

TEST_F(ExpressionFixture, RenameAgentsMissingThrows) {
    auto md = make_simple_metadata();
    write_binary(path_a, md, [](const std::vector<int64_t>&, size_t) { return 1.0; });
    auto a = BinaryFile::open_file(path_a, 'r');
    EXPECT_THROW(Expression(a).rename_agents({{"nope", "x"}}), std::runtime_error);
}

TEST_F(ExpressionFixture, RenameAgentsCollisionThrows) {
    auto md = make_simple_metadata();
    write_binary(path_a, md, [](const std::vector<int64_t>&, size_t) { return 1.0; });
    auto a = BinaryFile::open_file(path_a, 'r');
    // Rename val1 -> val2 leaves output labels = {"val2", "val2"} which validate() rejects.
    EXPECT_THROW(Expression(a).rename_agents({{"val1", "val2"}}), std::runtime_error);
}

TEST_F(ExpressionFixture, RenameAgentsDuplicateKeyThrows) {
    auto md = make_simple_metadata();
    write_binary(path_a, md, [](const std::vector<int64_t>&, size_t) { return 1.0; });
    auto a = BinaryFile::open_file(path_a, 'r');
    EXPECT_THROW(Expression(a).rename_agents({{"val1", "alpha"}, {"val1", "beta"}}), std::runtime_error);
}

TEST_F(ExpressionFixture, ChainSelectThenRename) {
    auto md = make_simple_metadata();
    write_binary(path_a, md, [](const std::vector<int64_t>& dims, size_t k) {
        return static_cast<double>(dims[0] * 10 + dims[1] + static_cast<int64_t>(k));
    });
    auto a = BinaryFile::open_file(path_a, 'r');
    Expression(a).select_agents({"val2"}).rename_agents({{"val2", "renamed"}}).save(path_out);

    auto reopened = BinaryFile::open_file(path_out, 'r');
    const auto& m = reopened.get_metadata();
    ASSERT_EQ(m.labels.size(), 1u);
    EXPECT_EQ(m.labels[0], "renamed");

    auto vo = read_all_cells(path_out);
    // Same values as val2 column from the original (10r + c + 1).
    EXPECT_DOUBLE_EQ(vo[0], 12.0);
    EXPECT_DOUBLE_EQ(vo[1], 13.0);
}

TEST_F(ExpressionFixture, RenameAgentsSaveProducesReadableFile) {
    auto md = make_simple_metadata();
    write_binary(path_a, md, [](const std::vector<int64_t>&, size_t) { return 7.0; });
    auto a = BinaryFile::open_file(path_a, 'r');
    Expression(a).rename_agents({{"val1", "alpha"}}).save(path_out);

    auto reopened = BinaryFile::open_file(path_out, 'r');
    const auto& m = reopened.get_metadata();
    ASSERT_EQ(m.labels.size(), 2u);
    EXPECT_EQ(m.labels[0], "alpha");
    EXPECT_EQ(m.labels[1], "val2");
}

// ============================================================================
// Comparison operations (gt / lt / gte / lte / eq / neq) -> 1.0 / 0.0 per cell
// ============================================================================

TEST_F(ExpressionFixture, ComparisonAllOpsTwoFiles) {
    auto md = make_simple_metadata();
    write_binary(path_a, md, [](const std::vector<int64_t>& dims, size_t k) {
        return static_cast<double>(dims[0] * 10 + dims[1] + static_cast<int64_t>(k));
    });
    write_binary(path_b, md, [](const std::vector<int64_t>& dims, size_t k) {
        return static_cast<double>(dims[1] * 10 + dims[0] + static_cast<int64_t>(k));
    });
    auto va = read_all_cells(path_a);
    auto vb = read_all_cells(path_b);

    struct Case {
        std::function<Expression(const Expression&, const Expression&)> build;
        std::function<bool(double, double)> ref;
    };
    const std::vector<Case> cases = {
        {[](const Expression& x, const Expression& y) { return x > y; }, [](double x, double y) { return x > y; }},
        {[](const Expression& x, const Expression& y) { return x < y; }, [](double x, double y) { return x < y; }},
        {[](const Expression& x, const Expression& y) { return x >= y; }, [](double x, double y) { return x >= y; }},
        {[](const Expression& x, const Expression& y) { return x <= y; }, [](double x, double y) { return x <= y; }},
        {[](const Expression& x, const Expression& y) { return x == y; }, [](double x, double y) { return x == y; }},
        {[](const Expression& x, const Expression& y) { return x != y; }, [](double x, double y) { return x != y; }},
    };

    for (const auto& c : cases) {
        auto a = BinaryFile::open_file(path_a, 'r');
        auto b = BinaryFile::open_file(path_b, 'r');
        c.build(Expression(a), Expression(b)).save(path_out);
        auto vo = read_all_cells(path_out);
        ASSERT_EQ(vo.size(), va.size());
        for (size_t i = 0; i < vo.size(); ++i) {
            EXPECT_DOUBLE_EQ(vo[i], c.ref(va[i], vb[i]) ? 1.0 : 0.0) << " at index " << i;
        }
        // Clear only the output between ops; inputs stay written (readers above still hold them).
        for (auto ext : {".parquet", ".toml"}) {
            auto full = path_out + ext;
            if (fs::exists(full)) {
                fs::remove(full);
            }
        }
    }
}

TEST_F(ExpressionFixture, ComparisonScalarBothSides) {
    auto md = make_simple_metadata();
    write_binary(path_a, md, [](const std::vector<int64_t>& dims, size_t k) {
        return static_cast<double>(dims[0] * 100 + dims[1] * 10 + static_cast<int64_t>(k));
    });
    auto va = read_all_cells(path_a);

    {
        auto a = BinaryFile::open_file(path_a, 'r');
        (Expression(a) > 100.0).save(path_out);
        auto vo = read_all_cells(path_out);
        ASSERT_EQ(vo.size(), va.size());
        for (size_t i = 0; i < vo.size(); ++i) {
            EXPECT_DOUBLE_EQ(vo[i], (va[i] > 100.0) ? 1.0 : 0.0);
        }
    }
    cleanup();
    write_binary(path_a, md, [](const std::vector<int64_t>& dims, size_t k) {
        return static_cast<double>(dims[0] * 100 + dims[1] * 10 + static_cast<int64_t>(k));
    });
    {
        // scalar on the left: 100 < expr
        auto a = BinaryFile::open_file(path_a, 'r');
        (100.0 < Expression(a)).save(path_out2);
        auto vo = read_all_cells(path_out2);
        ASSERT_EQ(vo.size(), va.size());
        for (size_t i = 0; i < vo.size(); ++i) {
            EXPECT_DOUBLE_EQ(vo[i], (100.0 < va[i]) ? 1.0 : 0.0);
        }
    }
}

TEST_F(ExpressionFixture, ComparisonPropagatesNaN) {
    auto md = make_simple_metadata();
    const double nan_v = std::numeric_limits<double>::quiet_NaN();
    // NaN at (1,1), finite elsewhere
    write_binary(path_a, md, [&](const std::vector<int64_t>& dims, size_t /*k*/) {
        return (dims[0] == 1 && dims[1] == 1) ? nan_v : 5.0;
    });
    auto a = BinaryFile::open_file(path_a, 'r');
    (Expression(a) > 3.0).save(path_out);
    auto va = read_all_cells(path_a);
    auto vo = read_all_cells(path_out);
    ASSERT_EQ(vo.size(), va.size());
    for (size_t i = 0; i < vo.size(); ++i) {
        if (std::isnan(va[i])) {
            EXPECT_TRUE(std::isnan(vo[i])) << " at index " << i;
        } else {
            EXPECT_DOUBLE_EQ(vo[i], 1.0) << " at index " << i;  // 5.0 > 3.0
        }
    }
}

TEST_F(ExpressionFixture, ComparisonDrivesIfElse) {
    auto md = make_simple_metadata();
    write_binary(path_a, md, [](const std::vector<int64_t>& dims, size_t /*k*/) {
        return static_cast<double>(dims[0]);  // 1, 2, 3 across rows
    });
    write_binary(path_b, md, [](const std::vector<int64_t>&, size_t) { return 100.0; });   // then
    write_binary(path_c, md, [](const std::vector<int64_t>&, size_t) { return -100.0; });  // else

    auto a = BinaryFile::open_file(path_a, 'r');
    auto then_v = BinaryFile::open_file(path_b, 'r');
    auto else_v = BinaryFile::open_file(path_c, 'r');
    // where a > 1.5 pick then(100) else else(-100)
    ifelse(Expression(a) > 1.5, Expression(then_v), Expression(else_v)).save(path_out);

    auto va = read_all_cells(path_a);
    auto vo = read_all_cells(path_out);
    ASSERT_EQ(vo.size(), va.size());
    for (size_t i = 0; i < vo.size(); ++i) {
        EXPECT_DOUBLE_EQ(vo[i], (va[i] > 1.5) ? 100.0 : -100.0) << " at index " << i;
    }
}

TEST_F(ExpressionFixture, ComparisonUnitMismatchThrows) {
    auto md_a = BinaryMetadata::from_element(
        Element()
            .set("version", "2")
            .set("initial_datetime", "2025-01-01T00:00:00")
            .set("unit", "MW")
            .set("dimensions", {"row"})
            .set("dimension_sizes", {2})
            .set("labels", {"v"})
    );
    auto md_b = BinaryMetadata::from_element(
        Element()
            .set("version", "2")
            .set("initial_datetime", "2025-01-01T00:00:00")
            .set("unit", "GWh")
            .set("dimensions", {"row"})
            .set("dimension_sizes", {2})
            .set("labels", {"v"})
    );
    write_binary(path_a, md_a, [](const std::vector<int64_t>&, size_t) { return 1.0; });
    write_binary(path_b, md_b, [](const std::vector<int64_t>&, size_t) { return 1.0; });
    auto a = BinaryFile::open_file(path_a, 'r');
    auto b = BinaryFile::open_file(path_b, 'r');
    EXPECT_THROW({ auto e = (Expression(a) == Expression(b)); }, std::runtime_error);
}

// ============================================================================
// Logical operations (&& / || / !) on boolean-valued expressions
// ============================================================================

TEST_F(ExpressionFixture, LogicalAndOrTruthiness) {
    auto md = make_simple_metadata();
    // a is 0 on row 2, nonzero elsewhere; b is 0 on col 1, nonzero elsewhere. Distinct nonzero
    // values exercise "nonzero is true", not just literal 1.0.
    write_binary(path_a, md, [](const std::vector<int64_t>& dims, size_t /*k*/) { return (dims[0] == 2) ? 0.0 : 3.0; });
    write_binary(path_b, md, [](const std::vector<int64_t>& dims, size_t /*k*/) {
        return (dims[1] == 1) ? 0.0 : -2.0;
    });
    auto va = read_all_cells(path_a);
    auto vb = read_all_cells(path_b);

    {
        auto a = BinaryFile::open_file(path_a, 'r');
        auto b = BinaryFile::open_file(path_b, 'r');
        (Expression(a) && Expression(b)).save(path_out);
        auto vo = read_all_cells(path_out);
        ASSERT_EQ(vo.size(), va.size());
        for (size_t i = 0; i < vo.size(); ++i) {
            EXPECT_DOUBLE_EQ(vo[i], (va[i] != 0.0 && vb[i] != 0.0) ? 1.0 : 0.0) << " at index " << i;
        }
    }
    for (auto ext : {".parquet", ".toml"}) {
        auto f = path_out + ext;
        if (fs::exists(f)) {
            fs::remove(f);
        }
    }
    {
        auto a = BinaryFile::open_file(path_a, 'r');
        auto b = BinaryFile::open_file(path_b, 'r');
        (Expression(a) || Expression(b)).save(path_out);
        auto vo = read_all_cells(path_out);
        ASSERT_EQ(vo.size(), va.size());
        for (size_t i = 0; i < vo.size(); ++i) {
            EXPECT_DOUBLE_EQ(vo[i], (va[i] != 0.0 || vb[i] != 0.0) ? 1.0 : 0.0) << " at index " << i;
        }
    }
}

TEST_F(ExpressionFixture, LogicalNotInverts) {
    auto md = make_simple_metadata();
    write_binary(path_a, md, [](const std::vector<int64_t>& dims, size_t /*k*/) { return (dims[0] == 1) ? 5.0 : 0.0; });
    auto a = BinaryFile::open_file(path_a, 'r');
    (!Expression(a)).save(path_out);
    auto va = read_all_cells(path_a);
    auto vo = read_all_cells(path_out);
    ASSERT_EQ(vo.size(), va.size());
    for (size_t i = 0; i < vo.size(); ++i) {
        EXPECT_DOUBLE_EQ(vo[i], (va[i] == 0.0) ? 1.0 : 0.0) << " at index " << i;
    }
}

TEST_F(ExpressionFixture, LogicalPropagatesNaN) {
    auto md = make_simple_metadata();
    const double nan_v = std::numeric_limits<double>::quiet_NaN();
    write_binary(path_a, md, [&](const std::vector<int64_t>& dims, size_t /*k*/) {
        return (dims[0] == 1 && dims[1] == 1) ? nan_v : 1.0;
    });
    write_binary(path_b, md, [](const std::vector<int64_t>&, size_t) { return 1.0; });
    auto a = BinaryFile::open_file(path_a, 'r');
    auto b = BinaryFile::open_file(path_b, 'r');
    (Expression(a) && Expression(b)).save(path_out);
    auto va = read_all_cells(path_a);
    auto vo = read_all_cells(path_out);
    ASSERT_EQ(vo.size(), va.size());
    for (size_t i = 0; i < vo.size(); ++i) {
        if (std::isnan(va[i])) {
            EXPECT_TRUE(std::isnan(vo[i])) << " at index " << i;
        } else {
            EXPECT_DOUBLE_EQ(vo[i], 1.0) << " at index " << i;
        }
    }
}

TEST_F(ExpressionFixture, LogicalIsUnitlessAcrossUnits) {
    // Two comparisons whose source files have different units: && must NOT throw, and the result
    // is unitless. (Comparisons keep their source unit; logical ops are unit-agnostic.)
    auto md_mw = make_simple_metadata();  // unit MW
    auto md_gwh = BinaryMetadata::from_element(
        Element()
            .set("version", "2")
            .set("initial_datetime", "2025-01-01T00:00:00")
            .set("unit", "GWh")
            .set("dimensions", {"row", "col"})
            .set("dimension_sizes", {3, 2})
            .set("labels", {"val1", "val2"})
    );
    write_binary(path_a, md_mw, [](const std::vector<int64_t>& dims, size_t /*k*/) {
        return static_cast<double>(dims[0]);
    });
    write_binary(path_b, md_gwh, [](const std::vector<int64_t>& dims, size_t /*k*/) {
        return static_cast<double>(dims[1]);
    });
    auto a = BinaryFile::open_file(path_a, 'r');
    auto b = BinaryFile::open_file(path_b, 'r');
    // (a > 1.0) is MW-tagged, (b > 0.0) is GWh-tagged; && combines them without a unit error.
    Expression e = (Expression(a) > 1.0) && (Expression(b) > 0.0);
    EXPECT_EQ(e.get_metadata().unit, "");
    e.save(path_out);  // also exercises materialization
    EXPECT_TRUE(fs::exists(path_out + ".parquet"));
}

TEST_F(ExpressionFixture, LogicalDrivesIfElse) {
    auto md = make_simple_metadata();
    write_binary(path_a, md, [](const std::vector<int64_t>& dims, size_t /*k*/) {
        return static_cast<double>(dims[0]);  // 1, 2, 3 across rows
    });
    write_binary(path_b, md, [](const std::vector<int64_t>&, size_t) { return 100.0; });
    write_binary(path_c, md, [](const std::vector<int64_t>&, size_t) { return -100.0; });
    auto a = BinaryFile::open_file(path_a, 'r');
    auto then_v = BinaryFile::open_file(path_b, 'r');
    auto else_v = BinaryFile::open_file(path_c, 'r');
    // (1 < a) AND (a < 3) -> only row 2 selects "then"
    ifelse((Expression(a) > 1.0) && (Expression(a) < 3.0), Expression(then_v), Expression(else_v)).save(path_out);
    auto va = read_all_cells(path_a);
    auto vo = read_all_cells(path_out);
    ASSERT_EQ(vo.size(), va.size());
    for (size_t i = 0; i < vo.size(); ++i) {
        EXPECT_DOUBLE_EQ(vo[i], (va[i] > 1.0 && va[i] < 3.0) ? 100.0 : -100.0) << " at index " << i;
    }
}

TEST_F(ExpressionFixture, FileOperandsNeedNoWrapper) {
    auto md = make_simple_metadata();
    write_binary(path_a, md, [](const std::vector<int64_t>& dims, size_t k) {
        return static_cast<double>(dims[0] + dims[1] - 2) + 0.5 * static_cast<double>(k);
    });
    write_binary(path_b, md, [](const std::vector<int64_t>& dims, size_t k) {
        return static_cast<double>(100 + dims[0] * 10 + dims[1]) + static_cast<double>(k);
    });
    auto a = BinaryFile::open_file(path_a, 'r');
    auto b = BinaryFile::open_file(path_b, 'r');
    auto va = read_all_cells(path_a);
    auto vb = read_all_cells(path_b);

    (a + b).save(path_out);
    auto sum = read_all_cells(path_out);
    ASSERT_EQ(sum.size(), va.size());
    for (size_t i = 0; i < sum.size(); ++i) {
        EXPECT_DOUBLE_EQ(sum[i], va[i] + vb[i]) << " at index " << i;
    }

    (2.0 + a).save(path_out);
    auto shifted = read_all_cells(path_out);
    ASSERT_EQ(shifted.size(), va.size());
    for (size_t i = 0; i < shifted.size(); ++i) {
        EXPECT_DOUBLE_EQ(shifted[i], 2.0 + va[i]) << " at index " << i;
    }

    ifelse(a > 1.0, a, b).save(path_out);
    auto picked = read_all_cells(path_out);
    ASSERT_EQ(picked.size(), va.size());
    for (size_t i = 0; i < picked.size(); ++i) {
        EXPECT_DOUBLE_EQ(picked[i], va[i] > 1.0 ? va[i] : vb[i]) << " at index " << i;
    }

    a.save(path_out);
    auto copy = read_all_cells(path_out);
    ASSERT_EQ(copy.size(), va.size());
    for (size_t i = 0; i < copy.size(); ++i) {
        EXPECT_DOUBLE_EQ(copy[i], va[i]) << " at index " << i;
    }
}

TEST_F(ExpressionFixture, AbstractExpressionShape) {
    static_assert(std::is_abstract_v<AbstractExpression>);
    static_assert(std::has_virtual_destructor_v<AbstractExpression>);
    static_assert(!std::is_copy_assignable_v<AbstractExpression>);
    static_assert(!std::is_move_assignable_v<AbstractExpression>);
    static_assert(std::is_base_of_v<AbstractExpression, BinaryFile>);
    static_assert(std::is_base_of_v<AbstractExpression, Expression>);
    static_assert(std::is_final_v<Expression>);
    static_assert(std::is_constructible_v<Expression, const BinaryFile&>);
    static_assert(!std::is_convertible_v<const BinaryFile&, Expression>);
    static_assert(std::is_same_v<ExpressionAggregate::Operation, AggregateOperation>);
    static_assert(std::is_same_v<ExpressionAggregateAgents::Operation, AggregateOperation>);
}

TEST_F(ExpressionFixture, FileMethodsNeedNoWrapper) {
    auto md = make_simple_metadata();
    write_binary(path_a, md, [](const std::vector<int64_t>& dims, size_t k) {
        return static_cast<double>(dims[0] + dims[1] - 2) + 0.5 * static_cast<double>(k);
    });
    // val1 equals a's val1; val2 never does.
    write_binary(path_b, md, [](const std::vector<int64_t>& dims, size_t k) {
        return k == 0 ? static_cast<double>(dims[0] + dims[1] - 2) : static_cast<double>(100 + dims[0] * 10 + dims[1]);
    });
    auto a = BinaryFile::open_file(path_a, 'r');
    auto b = BinaryFile::open_file(path_b, 'r');
    auto va = read_all_cells(path_a);
    auto vb = read_all_cells(path_b);

    a.aggregate("col", AggregateOperation::Sum).save(path_out);
    Expression(a).aggregate("col", AggregateOperation::Sum).save(path_out2);
    expect_cells(read_all_cells(path_out), read_all_cells(path_out2));

    a.aggregate_agents(AggregateOperation::Max).save(path_out);
    Expression(a).aggregate_agents(AggregateOperation::Max).save(path_out2);
    expect_cells(read_all_cells(path_out), read_all_cells(path_out2));

    EXPECT_EQ(a.select_agents({"val1"}).get_metadata().labels, std::vector<std::string>({"val1"}));
    EXPECT_EQ(a.rename_agents({{"val1", "x"}}).get_metadata().labels, std::vector<std::string>({"x", "val2"}));

    (a - a).save(path_out);
    expect_cells(read_all_cells(path_out), std::vector<double>(va.size(), 0.0));
    (a == a).save(path_out);
    expect_cells(read_all_cells(path_out), std::vector<double>(va.size(), 1.0));

    (a == b).save(path_out);
    std::vector<double> mask(va.size());
    for (size_t i = 0; i < va.size(); ++i) {
        mask[i] = va[i] == vb[i] ? 1.0 : 0.0;
    }
    expect_cells(read_all_cells(path_out), mask);

    EXPECT_NO_THROW({ auto e = a - b; });
    EXPECT_NO_THROW({ auto e = a * b; });
    EXPECT_NO_THROW({ auto e = a / 2.0; });
    EXPECT_NO_THROW({ auto e = a >= b; });
    EXPECT_NO_THROW({ auto e = a <= 2.0; });
    EXPECT_NO_THROW({ auto e = 2.0 < a; });
    EXPECT_NO_THROW({ auto e = a != Expression(b); });
    EXPECT_NO_THROW({ auto e = 2.0 == a; });
    EXPECT_NO_THROW({ auto e = -a; });
    EXPECT_NO_THROW({ auto e = !a; });
    EXPECT_NO_THROW({ auto e = abs(a); });
    EXPECT_NO_THROW({ auto e = sqrt(a); });
    EXPECT_NO_THROW({ auto e = log(a); });
    EXPECT_NO_THROW({ auto e = exp(a); });
    EXPECT_NO_THROW({ auto e = a && b; });
    EXPECT_NO_THROW({ auto e = a || 0.0; });
}

TEST_F(ExpressionFixture, FileStaysOpenAndReadableAfterSave) {
    write_binary(path_a, make_simple_metadata(), [](const std::vector<int64_t>& dims, size_t k) {
        return static_cast<double>(dims[0] * 10 + dims[1]) + static_cast<double>(k);
    });
    auto source = read_all_cells(path_a);
    auto a = BinaryFile::open_file(path_a, 'r');
    const std::unordered_map<std::string, int64_t> cell{{"row", 1}, {"col", 1}};
    auto before = a.read(cell);

    a.save(path_out);
    EXPECT_TRUE(a.is_open());
    EXPECT_EQ(a.read(cell), before);
    a.save(path_out2);
    EXPECT_TRUE(a.is_open());
    EXPECT_EQ(a.read(cell), before);
    expect_cells(read_all_cells(path_out), source);
    expect_cells(read_all_cells(path_out2), source);

    (a * 2.0).save(path_out);
    EXPECT_TRUE(a.is_open());
    EXPECT_EQ(a.read(cell), before);
    std::vector<double> doubled(source.size());
    for (size_t i = 0; i < source.size(); ++i) {
        doubled[i] = 2.0 * source[i];
    }
    expect_cells(read_all_cells(path_out), doubled);

    // Nothing is cached on the handle: every node() call builds a new leaf.
    auto n1 = a.node();
    auto n2 = a.node();
    EXPECT_NE(n1.get(), n2.get());
}

TEST_F(ExpressionFixture, FailedSaveLeavesFileOpen) {
    write_binary(path_a, make_simple_metadata(), [](const std::vector<int64_t>& dims, size_t k) {
        return static_cast<double>(dims[0] * 10 + dims[1]) + static_cast<double>(k);
    });
    auto a = BinaryFile::open_file(path_a, 'r');
    const std::unordered_map<std::string, int64_t> cell{{"row", 1}, {"col", 1}};
    auto before = a.read(cell);

    expect_save_collision([&] { a.save(path_a); });
    expect_save_collision([&] { (a + 1.0).save(path_a); });

    EXPECT_TRUE(a.is_open());
    EXPECT_EQ(a.read(cell), before);
}

TEST_F(ExpressionFixture, ExpressionOutlivesItsFile) {
    write_binary(path_a, make_simple_metadata(), [](const std::vector<int64_t>& dims, size_t k) {
        return static_cast<double>(dims[0] * 10 + dims[1]) + static_cast<double>(k);
    });
    Expression e = [&] {
        auto a = BinaryFile::open_file(path_a, 'r');
        Expression built(a);
        a.close();
        return built;
    }();

    e.save(path_out);
    e.save(path_out2);
    auto source = read_all_cells(path_a);
    expect_cells(read_all_cells(path_out), source);
    expect_cells(read_all_cells(path_out2), source);
}

TEST_F(ExpressionFixture, UnopenedFileIsAnOperand) {
    write_binary(path_a, make_simple_metadata(), [](const std::vector<int64_t>& dims, size_t k) {
        return static_cast<double>(dims[0] * 10 + dims[1]) + static_cast<double>(k);
    });
    BinaryFile f(path_a);

    (f * 2.0).save(path_out);
    auto source = read_all_cells(path_a);
    std::vector<double> doubled(source.size());
    for (size_t i = 0; i < source.size(); ++i) {
        doubled[i] = 2.0 * source[i];
    }
    expect_cells(read_all_cells(path_out), doubled);
    EXPECT_FALSE(f.is_open());
    EXPECT_TRUE(f.get_metadata().labels.empty());
}

TEST_F(ExpressionFixture, GetMetadataReturnsHandleOrNodeMetadata) {
    write_binary(path_a, make_simple_metadata(), [](const std::vector<int64_t>&, size_t) { return 1.0; });
    const std::vector<std::string> labels{"val1", "val2"};

    BinaryFile f(path_a);
    const AbstractExpression& fe = f;
    EXPECT_EQ(&fe.get_metadata(), &f.get_metadata());
    EXPECT_TRUE(fe.get_metadata().labels.empty());
    EXPECT_EQ(Expression(f).get_metadata().labels, labels);

    auto a = BinaryFile::open_file(path_a, 'r');
    const AbstractExpression& ae = a;
    EXPECT_EQ(&ae.get_metadata(), &a.get_metadata());
    EXPECT_EQ(ae.get_metadata().labels, labels);

    Expression e(a);
    EXPECT_EQ(&e.get_metadata(), &e.node()->metadata());
}

TEST_F(ExpressionFixture, NodeCalledOncePerOperandLeftToRight) {
    auto md = make_simple_metadata();
    write_binary(path_a, md, [](const std::vector<int64_t>&, size_t) { return 1.0; });
    write_binary(path_b, md, [](const std::vector<int64_t>&, size_t) { return 2.0; });
    auto a = BinaryFile::open_file(path_a, 'r');
    auto b = BinaryFile::open_file(path_b, 'r');

    std::vector<std::string> calls;
    CountingExpression x{Expression(a), "x", calls};
    CountingExpression y{Expression(b), "y", calls};
    CountingExpression c{Expression(a), "c", calls};
    CountingExpression t{Expression(a), "t", calls};
    CountingExpression e{Expression(a), "e", calls};
    const std::vector<std::string> just_x{"x"};

    auto expect_calls = [&](const std::function<void()>& action, const std::vector<std::string>& want) {
        calls.clear();
        action();
        EXPECT_EQ(calls, want);
    };

    expect_calls([&] { (void)(x + 2.0); }, just_x);
    expect_calls([&] { (void)(2.0 + x); }, just_x);
    expect_calls([&] { (void)abs(x); }, just_x);
    expect_calls([&] { (void)-x; }, just_x);
    expect_calls([&] { (void)!x; }, just_x);
    expect_calls([&] { x.save(path_out); }, just_x);
    expect_calls([&] { (void)x.aggregate("col", AggregateOperation::Sum); }, just_x);
    expect_calls([&] { (void)Expression(x); }, just_x);
    expect_calls([&] { (void)x.get_metadata(); }, just_x);
    expect_calls([&] { (void)(x + y); }, {"x", "y"});
    expect_calls([&] { (void)(x == y); }, {"x", "y"});
    expect_calls([&] { (void)(2.0 == x); }, just_x);
    expect_calls([&] { (void)(x + x); }, {"x", "x"});
    expect_calls([&] { (void)ifelse(c, t, e); }, {"c", "t", "e"});
}
