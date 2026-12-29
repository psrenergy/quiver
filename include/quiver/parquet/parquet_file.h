#ifndef QUIVER_PARQUET_FILE_H
#define QUIVER_PARQUET_FILE_H

#include "../binary/time_properties.h"
#include "../export.h"

#include <chrono>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

namespace quiver {

struct ParquetDimension {
    std::string name;
    int64_t size;
    std::string description;  // optional: empty is none
    // Set for a time dimension. A time dimension nests inside the time dimension before it (binary files' rules:
    // docs/parquet_files.md), and in the file all of them are the one TIMESTAMP column "datetime", so no dimension
    // or label can be named that.
    std::optional<TimeFrequency> frequency;
};

struct ParquetLabel {
    std::string name;
    std::string unit;         // optional: empty is none
    std::string description;  // optional: empty is none
};

struct ParquetMetadata {
    std::string description;  // optional free text about the file: empty is none
    std::vector<ParquetDimension> dimensions;
    std::vector<ParquetLabel> labels;
    // The instant inside period 1 of the outermost time dimension, a whole second. Required when a dimension has
    // a frequency.
    std::optional<std::chrono::system_clock::time_point> initial_datetime;
};

// An ordinary, self-describing Parquet file: one row per cell that exists on the calendar, an index column per
// dimension without a frequency, one "datetime" column for the time dimensions and a nullable DOUBLE column per
// label. Layout and footer: docs/parquet_files.md.
class QUIVER_API ParquetFile {
public:
    ~ParquetFile();

    // Non-copyable
    ParquetFile(const ParquetFile&) = delete;
    ParquetFile& operator=(const ParquetFile&) = delete;

    // Movable
    ParquetFile(ParquetFile&& other) noexcept;
    ParquetFile& operator=(ParquetFile&& other) noexcept;

    // Opens file_path + ".parquet" (a UTF-8 path). Mode 'w' creates or truncates it and requires metadata;
    // mode 'r' reads the metadata from the footer and accepts only files this class wrote.
    static ParquetFile open_file(
        const std::string& file_path,
        char mode,
        const std::optional<ParquetMetadata>& metadata = {}
    );
    // Completes a file open for writing: cells never written are nulls. The destructor closes too.
    void close();

    // dims holds a 1-based index for every dimension, time dimensions included; an index past the end of its
    // period (day 30 of February) names no cell and is refused. One value per label. A null in the file is NaN
    // here, in both directions.
    std::vector<double> read(const std::unordered_map<std::string, int64_t>& dims);
    // Cells must be written in increasing order (first dimension outermost); skipped cells are nulls.
    void write(const std::vector<double>& data, const std::unordered_map<std::string, int64_t>& dims);

    // Getters
    const ParquetMetadata& get_metadata() const;
    const std::string& get_file_path() const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;

    explicit ParquetFile(std::unique_ptr<Impl> impl);
};

}  // namespace quiver

#endif  // QUIVER_PARQUET_FILE_H
