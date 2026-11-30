#include "database_impl.h"
#include "ui_metadata.h"
#include "utils/string.h"

#include <sqlite3.h>

#include <ostream>
#include <sstream>
#include <string>
#include <utility>

namespace quiver {

namespace {

// Integer value distributions are reported only for non-primary-key INTEGER columns whose distinct
// value count does not exceed this threshold (the enum/category case); higher-cardinality columns
// (and float/text/primary-key columns) report coverage counts only.
constexpr int64_t kMaxDistributionCardinality = 64;

// The group kinds every report lists, in order, under these section headers.
constexpr std::pair<const char*, GroupTableType> kGroupSections[] = {
    {"  Vectors:", GroupTableType::Vector},
    {"  Sets:", GroupTableType::Set},
    {"  Time Series:", GroupTableType::TimeSeries},
};

// Print a group's value columns in declaration order; a time series' dimension
// columns (its primary key minus id -- the set find_dimension_columns returns) are
// bracketed, vector tables hide their structural vector_index.
void print_group_columns(std::ostream& out, const TableDefinition& table, GroupTableType type) {
    bool first = true;
    for (const auto& col_name : table.column_order) {
        if (col_name == "id" || (type == GroupTableType::Vector && col_name == "vector_index")) {
            continue;
        }
        const auto& col = table.columns.at(col_name);
        if (!first) {
            out << ", ";
        }
        if (type == GroupTableType::TimeSeries && col.primary_key) {
            out << "[" << col_name << "]";
        } else {
            out << col_name << "(" << data_type_to_string(col.type) << ")";
        }
        first = false;
    }
}

const char* plural(int64_t n) {
    return n == 1 ? "" : "s";
}

// Whitespace/control-byte normalization for UI sidecar text, and the mitigation against terminal
// escape sequences smuggled in through sidecar text: maps every byte below 0x20 or equal to 0x7F
// to a space -- a deliberate superset of the named \r/\n/\t that also neutralizes ESC (0x1B) and
// every other C0 control -- **and** the two-byte UTF-8 encoding of the C1 block (U+0080-U+009F,
// `0xC2 0x80`-`0xC2 0x9F`). The C1 half is not
// optional: U+009B is CSI and U+009D is OSC, the 8-bit forms of `ESC [` and `ESC ]` that xterm and
// the Linux console honour by default, so dropping only C0 left a sidecar string able to colour a
// terminal or retitle its window. Every *other* byte at 0x80 or above is a UTF-8 continuation or
// lead byte and is never touched, which is what keeps the text intact. Runs of spaces then
// collapse to one and both ends are trimmed. An empty result means the value is absent and no
// clause is emitted -- never an empty pair of quotes.
std::string normalize_ui_text(const std::string& raw) {
    std::string collapsed;
    collapsed.reserve(raw.size());
    bool last_was_space = false;
    for (size_t i = 0; i < raw.size(); ++i) {
        const char c = raw[i];
        const auto uc = static_cast<unsigned char>(c);
        bool is_control = uc < 0x20 || uc == 0x7F;
        if (uc == 0xC2 && i + 1 < raw.size()) {
            const auto next = static_cast<unsigned char>(raw[i + 1]);
            if (next >= 0x80 && next <= 0x9F) {
                is_control = true;
                ++i;  // the C1 code point is two bytes; both collapse into the one space
            }
        }
        const char out_char = is_control ? ' ' : c;
        if (out_char == ' ') {
            if (!last_was_space) {
                collapsed.push_back(' ');
            }
            last_was_space = true;
        } else {
            collapsed.push_back(out_char);
            last_was_space = false;
        }
    }
    return quiver::string::trim(collapsed);
}

// Wraps text in ASCII double quotes with backslash doubled and double quote escaped, and no other
// escaping. This is what makes every separator unambiguous: arbitrary user text only ever
// appears between an unescaped opening and closing quote.
std::string quote_ui_text(const std::string& text) {
    std::string quoted = "\"";
    quoted.reserve(text.size() + 2);
    for (char c : text) {
        if (c == '\\' || c == '"') {
            quoted.push_back('\\');
        }
        quoted.push_back(c);
    }
    quoted.push_back('"');
    return quoted;
}

// ASCII-lowercase, then keep only a-z/0-9. Spelled as an explicit ASCII test rather than
// std::tolower(char): passing a negative char to std::tolower is undefined behavior, and a
// meaningful fraction of corpus strings are non-ASCII UTF-8. squash() therefore drops non-ASCII
// bytes, which biases toward *printing* a label rather than suppressing it -- that is the safe
// direction and is deliberate; do not "fix" it to a Unicode-aware fold.
std::string squash(const std::string& s) {
    std::string out;
    out.reserve(s.size());
    for (char c : s) {
        const char lower = (c >= 'A' && c <= 'Z') ? static_cast<char>(c + 32) : c;
        if ((lower >= 'a' && lower <= 'z') || (lower >= '0' && lower <= '9')) {
            out.push_back(lower);
        }
    }
    return out;
}

// Redundancy test shared by the label and tooltip clauses. Both squashes must be **non-empty**:
// squash() drops every byte outside a-z/0-9, so a symbol-only ("%", "(-)") or non-Latin
// ("Начальный объём") string squashes to "" and would otherwise compare equal to an absent
// label's "" -- silently suppressing a tooltip that restates nothing. The label clause has the
// same shape but only reaches it when the column name squashes empty too; going through one
// predicate is what keeps the two halves honest with each other.
bool is_redundant(const std::string& squashed_text, const std::string& squashed_against) {
    return !squashed_text.empty() && squashed_text == squashed_against;
}

// Appends zero to three "; keyword body" clauses for one scalar attribute, in the fixed
// order label, enum, tooltip. Each clause carries its own leading "; " so eliding one leaves no
// dangling separator.
void write_ui_clauses(std::ostream& out, const UiAttribute* meta, const std::string& name) {
    if (!meta) {
        return;
    }

    const std::string name_key = squash(name);
    const std::string normalized_label = normalize_ui_text(meta->label);
    const std::string label_key = squash(normalized_label);
    if (!normalized_label.empty() && !is_redundant(label_key, name_key)) {
        out << "; label " << quote_ui_text(normalized_label);
    }

    // Enum clause: never suppressed for redundancy -- it is the one field that cannot be
    // re-derived from the column name. std::map<int64_t, std::string> already iterates in
    // ascending key order, so there is no sort. An entry whose label normalizes to empty is
    // dropped; when no entry survives, the whole clause is omitted (never an empty brace pair).
    std::string enum_body;
    for (const auto& [code, label] : meta->enum_labels) {
        const std::string normalized_entry = normalize_ui_text(label);
        if (normalized_entry.empty()) {
            continue;
        }
        if (!enum_body.empty()) {
            enum_body += ", ";
        }
        enum_body += std::to_string(code) + ": " + quote_ui_text(normalized_entry);
    }
    if (!enum_body.empty()) {
        out << "; enum {" << enum_body << "}";
    }

    const std::string normalized_tooltip = normalize_ui_text(meta->tooltip);
    if (!normalized_tooltip.empty()) {
        // Compared against the sidecar label too, even when the label clause itself was
        // suppressed as redundant. `label_key` above is that comparand: normalize_ui_text only
        // rewrites bytes squash() discards anyway, so squash(normalize(x)) == squash(x) and
        // the raw-vs-normalized distinction is unobservable.
        const std::string tooltip_key = squash(normalized_tooltip);
        if (!is_redundant(tooltip_key, name_key) && !is_redundant(tooltip_key, label_key)) {
            out << "; tooltip " << quote_ui_text(normalized_tooltip);
        }
    }
}

// SQLite's ON DELETE action as a lowercase clause: "SET NULL" -> "on delete set null".
std::string on_delete_clause(const ForeignKey& fk) {
    std::string clause = "on delete ";
    for (char c : fk.on_delete) {
        clause.push_back((c >= 'A' && c <= 'Z') ? static_cast<char>(c + 32) : c);
    }
    return clause;
}

// foreign_key_list preserves the target spelling in REFERENCES, which can differ from CREATE TABLE.
std::string declared_table_name(const Schema& schema, const std::string& target) {
    if (!schema.has_table(target)) {
        for (const auto& name : schema.table_names()) {
            if (sqlite3_stricmp(name.c_str(), target.c_str()) == 0) {
                return name;
            }
        }
    }
    return target;
}

// List direct inbound references in table name and source column declaration order.
void write_referenced_by(std::ostream& out, const Schema& schema, const std::string& collection) {
    std::string entries;
    for (const auto& table_name : schema.table_names()) {
        const bool is_group = schema.is_vector_table(table_name) || schema.is_set_table(table_name) ||
                              schema.is_time_series_table(table_name);
        const bool owns_group = is_group && schema.get_parent_collection(table_name) == collection;
        for (const auto& fk : schema.get_table(table_name)->foreign_keys) {
            if (sqlite3_stricmp(fk.to_table.c_str(), collection.c_str()) != 0) {
                continue;
            }
            // REFERENCES Owner without a target column also names its primary key.
            if (owns_group && fk.column_count == 1 && fk.from_column == "id" &&
                (fk.to_column.empty() || sqlite3_stricmp(fk.to_column.c_str(), "id") == 0) &&
                fk.on_delete == "CASCADE" && fk.on_update == "CASCADE") {
                continue;
            }
            if (!entries.empty()) {
                entries += ", ";
            }
            entries += table_name + "." + fk.from_column + " (" + on_delete_clause(fk) + ")";
        }
    }
    if (!entries.empty()) {
        out << "  Referenced by: " << entries << "\n";
    }
}

}  // namespace

std::string Database::describe() const {
    impl_->require_schema();

    std::ostringstream out;
    out << "Database: " << impl_->path << "\n";
    out << "Version: " << current_version() << "\n";

    for (const auto& collection : impl_->schema->collection_names()) {
        out << "\n" << describe_collection(collection);
    }

    return out.str();
}

std::string Database::describe_collection(const std::string& collection) const {
    impl_->require_collection(collection, "describe_collection");

    const int64_t element_count = number_of_elements(collection);
    const std::string quoted_collection = "\"" + collection + "\"";

    std::ostringstream out;
    out << "Collection: " << collection << " (" << element_count << " element" << plural(element_count) << ")\n";
    write_referenced_by(out, *impl_->schema, collection);
    out << "  Scalars:\n";

    const auto* collection_table = impl_->schema->get_table(collection);

    for (const auto& scalar : list_scalar_attributes(collection)) {
        const std::string quoted_col = "\"" + scalar.name + "\"";

        const auto counts = impl_->execute(
            "SELECT COUNT(*) - COUNT(" + quoted_col + "), COUNT(" + quoted_col + ") FROM " + quoted_collection
        );
        const int64_t null_count = *counts[0].get_integer(0);
        const int64_t non_null_count = *counts[0].get_integer(1);
        out << "    - " << scalar.name << " (" << data_type_to_string(scalar.data_type) << ")";
        if (scalar.primary_key) {
            out << " PRIMARY KEY";
        }
        if (scalar.not_null && !scalar.primary_key) {
            out << " NOT NULL";
        }
        bool first_reference = true;
        for (const auto& fk : collection_table->foreign_keys) {
            if (fk.from_column == scalar.name) {
                out << (first_reference ? " references " : "; references ")
                    << declared_table_name(*impl_->schema, fk.to_table) << ", " << on_delete_clause(fk);
                first_reference = false;
            }
        }
        write_ui_clauses(out, impl_->ui_metadata.find(collection, scalar.name), scalar.name);
        out << "; " << non_null_count << " non-null, " << null_count << " null";

        // Integer value distribution: only for non-primary-key INTEGER columns whose distinct
        // cardinality is bounded. The LIMIT-based pre-check keeps high-cardinality columns
        // (ids, large FKs) from materializing a huge list. Both queries count integer cells only:
        // a non-STRICT INTEGER column can also hold TEXT/REAL cells, which are not codes.
        if (scalar.data_type == DataType::Integer && !scalar.primary_key) {
            const auto integer_cells = " WHERE typeof(" + quoted_col + ") = 'integer'";
            const auto distinct_sql = "SELECT COUNT(*) FROM (SELECT DISTINCT " + quoted_col + " FROM " +
                                      quoted_collection + integer_cells + " LIMIT ?)";
            const auto distinct = *impl_->execute(distinct_sql, {kMaxDistributionCardinality + 1})[0].get_integer(0);
            if (distinct > 0 && distinct <= kMaxDistributionCardinality) {
                const auto rows = impl_->execute(
                    "SELECT " + quoted_col + ", COUNT(*) FROM " + quoted_collection + integer_cells + " GROUP BY " +
                    quoted_col + " ORDER BY " + quoted_col
                );
                out << "; values {";
                for (size_t i = 0; i < rows.row_count(); ++i) {
                    if (i != 0) {
                        out << ", ";
                    }
                    out << *rows[i].get_integer(0) << ": " << *rows[i].get_integer(1);
                }
                out << "}";
            }
        }
        out << "\n";
    }

    // Per group: count elements that have at least one row in the group table.
    for (const auto& [header, type] : kGroupSections) {
        auto groups = impl_->schema->group_names(collection, type);
        if (groups.empty()) {
            continue;
        }
        out << header << "\n";
        for (const auto& group_name : groups) {
            const auto table_name = Schema::group_table_name(collection, group_name, type);
            const auto* table = impl_->schema->get_table(table_name);
            const auto non_empty =
                *impl_->execute("SELECT COUNT(DISTINCT id) FROM \"" + table_name + "\"")[0].get_integer(0);
            out << "    - " << group_name << ": ";
            print_group_columns(out, *table, type);
            out << "; " << non_empty << "/" << element_count << " non-empty\n";
        }
    }

    return out.str();
}

}  // namespace quiver
