#include "schema.h"

#include <sqlite3.h>

#include <algorithm>
#include <cctype>
#include <stdexcept>
#include <string_view>

namespace quiver {

static bool is_safe_identifier(const std::string& name) {
    if (name.empty()) {
        return false;
    }
    return std::all_of(name.begin(), name.end(), [](char c) {
        return std::isalnum(static_cast<unsigned char>(c)) || c == '_';
    });
}

// TableDefinition methods

std::optional<DataType> TableDefinition::get_data_type(const std::string& column) const {
    auto it = columns.find(column);
    if (it != columns.end()) {
        return it->second.type;
    }
    return std::nullopt;
}

bool TableDefinition::has_column(const std::string& column) const {
    return columns.find(column) != columns.end();
}

const ColumnDefinition* TableDefinition::get_column(const std::string& column) const {
    auto it = columns.find(column);
    if (it != columns.end()) {
        return &it->second;
    }
    return nullptr;
}

const ForeignKey* TableDefinition::get_foreign_key(const std::string& column) const {
    for (const auto& fk : foreign_keys) {
        if (fk.from_column == column) {
            return &fk;
        }
    }
    return nullptr;
}

// Schema factory

Schema Schema::from_database(sqlite3* db) {
    Schema schema;
    schema.load_from_database(db);
    return schema;
}

// Schema public methods

const TableDefinition* Schema::get_table(const std::string& name) const {
    auto it = tables_.find(name);
    if (it != tables_.end()) {
        return &it->second;
    }
    return nullptr;
}

bool Schema::has_table(const std::string& name) const {
    return tables_.find(name) != tables_.end();
}

std::string Schema::vector_table_name(const std::string& collection, const std::string& group) {
    return collection + "_vector_" + group;
}

std::string Schema::set_table_name(const std::string& collection, const std::string& group) {
    return collection + "_set_" + group;
}

std::string Schema::time_series_table_name(const std::string& collection, const std::string& group) {
    return collection + "_time_series_" + group;
}

std::string Schema::time_series_files_table_name(const std::string& collection) {
    return collection + "_time_series_files";
}

std::string Schema::group_table_name(const std::string& collection, const std::string& group, GroupTableType type) {
    switch (type) {
    case GroupTableType::Vector:
        return vector_table_name(collection, group);
    case GroupTableType::Set:
        return set_table_name(collection, group);
    case GroupTableType::TimeSeries:
        return time_series_table_name(collection, group);
    default:
        return "";
    }
}

bool Schema::is_collection(const std::string& table) const {
    if (table == "Configuration") {
        return true;
    }
    return table.find('_') == std::string::npos;
}

bool Schema::is_vector_table(const std::string& table) const {
    return table.find("_vector_") != std::string::npos;
}

bool Schema::is_set_table(const std::string& table) const {
    return table.find("_set_") != std::string::npos;
}

bool Schema::is_time_series_table(const std::string& table) const {
    // Must contain _time_series_ but not end with _time_series_files
    if (table.find("_time_series_") == std::string::npos) {
        return false;
    }
    // Exclude time_series_files tables
    return !is_time_series_files_table(table);
}

bool Schema::is_time_series_files_table(const std::string& table) const {
    return table.ends_with("_time_series_files");
}

std::string Schema::get_parent_collection(const std::string& table) const {
    auto pos = table.find('_');
    if (pos != std::string::npos) {
        return table.substr(0, pos);
    }
    return "";
}

std::string Schema::get_time_series_files_parent_collection(const std::string& table) const {
    constexpr std::string_view suffix = "_time_series_files";
    if (table.ends_with(suffix)) {
        return table.substr(0, table.size() - suffix.size());
    }
    return "";
}

std::string Schema::find_vector_table(const std::string& collection, const std::string& attribute) const {
    // First try: Collection_vector_attribute, when it holds the column: a group may be named after
    // another group's column
    auto vt = vector_table_name(collection, attribute);
    if (const auto* table_def = get_table(vt); table_def && table_def->has_column(attribute)) {
        return vt;
    }

    // Second try: search all vector tables for the collection
    for (const auto& table_name : table_names()) {
        if (!is_vector_table(table_name)) {
            continue;
        }
        if (get_parent_collection(table_name) != collection) {
            continue;
        }

        const auto* table_def = get_table(table_name);
        if (table_def && table_def->has_column(attribute)) {
            return table_name;
        }
    }

    throw std::runtime_error("Vector attribute not found: '" + attribute + "' in collection '" + collection + "'");
}

std::string Schema::find_set_table(const std::string& collection, const std::string& attribute) const {
    // First try: Collection_set_attribute, when it holds the column (see find_vector_table)
    auto st = set_table_name(collection, attribute);
    if (const auto* table_def = get_table(st); table_def && table_def->has_column(attribute)) {
        return st;
    }

    // Second try: search all set tables for the collection
    for (const auto& table_name : table_names()) {
        if (!is_set_table(table_name)) {
            continue;
        }
        if (get_parent_collection(table_name) != collection) {
            continue;
        }

        const auto* table_def = get_table(table_name);
        if (table_def && table_def->has_column(attribute)) {
            return table_name;
        }
    }

    throw std::runtime_error("Set attribute not found: '" + attribute + "' in collection '" + collection + "'");
}

bool Schema::is_group_table(const std::string& table, GroupTableType type) const {
    switch (type) {
    case GroupTableType::Vector:
        return is_vector_table(table);
    case GroupTableType::Set:
        return is_set_table(table);
    case GroupTableType::TimeSeries:
        return is_time_series_table(table);
    default:
        return false;
    }
}

std::vector<std::string> Schema::group_names(const std::string& collection, GroupTableType type) const {
    // "Items_vector_" etc. The time-series prefix also matches Items_time_series_files, which
    // is_group_table excludes below.
    const auto prefix = group_table_name(collection, "", type);

    std::vector<std::string> result;
    for (const auto& table_name : table_names()) {
        if (!is_group_table(table_name, type)) {
            continue;
        }
        if (get_parent_collection(table_name) != collection) {
            continue;
        }
        if (table_name.starts_with(prefix)) {
            result.push_back(table_name.substr(prefix.size()));
        }
    }
    return result;
}

std::vector<Schema::TableMatch> Schema::find_all_tables_for_column(
    const std::string& collection,
    const std::string& column
) const {
    std::vector<TableMatch> matches;

    // Check vector: direct name match first
    auto vt = vector_table_name(collection, column);
    if (has_table(vt)) {
        matches.push_back({.table_name = vt, .type = GroupTableType::Vector});
    }

    for (const auto& [name, table] : tables_) {
        if (get_parent_collection(name) != collection) {
            continue;
        }
        if (!table.has_column(column)) {
            continue;
        }
        if (name == vt) {
            continue;  // already added above
        }

        if (is_vector_table(name)) {
            matches.push_back({.table_name = name, .type = GroupTableType::Vector});
        } else if (is_set_table(name)) {
            matches.push_back({.table_name = name, .type = GroupTableType::Set});
        } else if (is_time_series_table(name)) {
            matches.push_back({.table_name = name, .type = GroupTableType::TimeSeries});
        }
    }
    return matches;
}

std::optional<Schema::TableMatch> Schema::find_group_table(
    const std::string& collection,
    const std::string& group
) const {
    for (const auto type : {GroupTableType::Vector, GroupTableType::Set, GroupTableType::TimeSeries}) {
        const auto name = group_table_name(collection, group, type);
        if (has_table(name)) {
            return TableMatch{name, type};
        }
    }
    return std::nullopt;
}

std::vector<std::string> Schema::table_names() const {
    std::vector<std::string> names;
    names.reserve(tables_.size());
    for (const auto& [name, _] : tables_) {
        names.push_back(name);
    }
    return names;
}

std::vector<std::string> Schema::collection_names() const {
    std::vector<std::string> names;
    for (const auto& [name, _] : tables_) {
        if (is_collection(name)) {
            names.push_back(name);
        }
    }
    return names;
}

// Schema private methods

void Schema::load_from_database(sqlite3* db) {
    // Get all table names
    const char* sql = "SELECT name FROM sqlite_master WHERE type='table' AND name NOT LIKE 'sqlite_%'";

    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(db, sql, -1, &stmt, nullptr) != SQLITE_OK) {
        throw std::runtime_error("Failed to query table names");
    }

    // A step can fail midway (a Sandbox time limit interrupts a long read), and a truncated list that
    // still validates would be published for good.
    std::vector<std::string> names;
    int rc = SQLITE_OK;
    while ((rc = sqlite3_step(stmt)) == SQLITE_ROW) {
        const char* name = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 0));
        if (name) {
            names.emplace_back(name);
        }
    }
    sqlite3_finalize(stmt);
    if (rc != SQLITE_DONE) {
        throw std::runtime_error(std::string("Failed to query table names: ") + sqlite3_errmsg(db));
    }

    // Load each table's metadata
    for (const auto& name : names) {
        // The only path into query_columns/query_foreign_keys/query_indexes, which splice the name into PRAGMA SQL
        if (!is_safe_identifier(name)) {
            throw std::runtime_error("Failed to validate schema: invalid table name '" + name + "'");
        }
        TableDefinition table;
        table.name = name;

        std::map<std::string, int> column_positions;
        auto columns = query_columns(db, name, column_positions);
        for (const auto& col : columns) {
            table.column_order.push_back(col.name);
        }
        for (auto& col : columns) {
            table.columns[col.name] = std::move(col);
        }

        table.foreign_keys = query_foreign_keys(db, name);
        // Preserve SQLite's constraint order for multiple references on the same column.
        std::ranges::stable_sort(table.foreign_keys, {}, [&](const ForeignKey& fk) {
            return column_positions.at(fk.from_column);
        });
        table.indexes = query_indexes(db, name);

        tables_[name] = std::move(table);
    }
}

std::vector<ColumnDefinition> Schema::query_columns(
    sqlite3* db,
    const std::string& table,
    std::map<std::string, int>& column_positions
) {
    std::vector<ColumnDefinition> columns;
    auto sql = "PRAGMA table_xinfo(" + table + ")";

    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(db, sql.c_str(), -1, &stmt, nullptr) != SQLITE_OK) {
        throw std::runtime_error("Failed to query columns for table: " + table);
    }

    while (sqlite3_step(stmt) == SQLITE_ROW) {
        ColumnDefinition col;
        const char* name = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 1));
        col.name = name ? name : "";
        column_positions.emplace(col.name, sqlite3_column_int(stmt, 0));
        // Hidden and generated columns participate in FK reporting, but are not writable attributes.
        if (sqlite3_column_int(stmt, 6) != 0) {
            continue;
        }
        const char* type = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 2));
        const char* dflt_value = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 4));

        std::string type_str = type ? type : "";
        const auto data_type = data_type_from_string(type_str);
        if (!data_type) {
            sqlite3_finalize(stmt);
            throw std::runtime_error(
                "Failed to validate schema: column '" + col.name + "' in table '" + table + "' has unsupported type '" +
                (type_str.empty() ? "(none)" : type_str) + "'"
            );
        }
        col.type = *data_type;
        col.not_null = sqlite3_column_int(stmt, 3) != 0;
        col.primary_key = sqlite3_column_int(stmt, 5) != 0;
        if (dflt_value) {
            col.default_value = std::string(dflt_value);
        }

        // Infer DATE_TIME type from column name for TEXT columns
        if (col.type == DataType::Text && is_date_time_column(col.name)) {
            col.type = DataType::DateTime;
        }

        columns.push_back(std::move(col));
    }
    if (sqlite3_finalize(stmt) != SQLITE_OK) {
        throw std::runtime_error("Failed to query columns for table: " + table);
    }
    return columns;
}

std::vector<ForeignKey> Schema::query_foreign_keys(sqlite3* db, const std::string& table) {
    std::vector<ForeignKey> fks;
    std::map<int, int> columns_per_constraint;
    auto sql = "PRAGMA foreign_key_list(" + table + ")";

    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(db, sql.c_str(), -1, &stmt, nullptr) != SQLITE_OK) {
        throw std::runtime_error("Failed to query foreign keys for table: " + table);
    }

    while (sqlite3_step(stmt) == SQLITE_ROW) {
        ForeignKey fk;
        fk.constraint_id = sqlite3_column_int(stmt, 0);
        ++columns_per_constraint[fk.constraint_id];
        const char* to_table = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 2));
        const char* from_col = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 3));
        const char* to_col = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 4));
        const char* on_update = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 5));
        const char* on_delete = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 6));

        fk.to_table = to_table ? to_table : "";
        fk.from_column = from_col ? from_col : "";
        fk.to_column = to_col ? to_col : "";
        fk.on_update = on_update ? on_update : "";
        fk.on_delete = on_delete ? on_delete : "";

        fks.push_back(std::move(fk));
    }
    if (sqlite3_finalize(stmt) != SQLITE_OK) {
        throw std::runtime_error("Failed to query foreign keys for table: " + table);
    }
    for (auto& fk : fks) {
        fk.column_count = columns_per_constraint.at(fk.constraint_id);
    }
    return fks;
}

std::vector<Index> Schema::query_indexes(sqlite3* db, const std::string& table) {
    std::vector<Index> indexes;
    auto sql = "PRAGMA index_list(" + table + ")";

    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(db, sql.c_str(), -1, &stmt, nullptr) != SQLITE_OK) {
        return indexes;
    }

    while (sqlite3_step(stmt) == SQLITE_ROW) {
        Index idx;
        const char* name = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 1));
        idx.name = name ? name : "";
        idx.unique = sqlite3_column_int(stmt, 2) != 0;

        // Get columns for this index
        if (!is_safe_identifier(idx.name)) {
            continue;
        }
        auto idx_sql = "PRAGMA index_info(" + idx.name + ")";
        sqlite3_stmt* idx_stmt = nullptr;
        if (sqlite3_prepare_v2(db, idx_sql.c_str(), -1, &idx_stmt, nullptr) == SQLITE_OK) {
            while (sqlite3_step(idx_stmt) == SQLITE_ROW) {
                const char* col_name = reinterpret_cast<const char*>(sqlite3_column_text(idx_stmt, 2));
                if (col_name) {
                    idx.columns.emplace_back(col_name);
                }
            }
            sqlite3_finalize(idx_stmt);
        }
        indexes.push_back(std::move(idx));
    }
    sqlite3_finalize(stmt);
    return indexes;
}

}  // namespace quiver
