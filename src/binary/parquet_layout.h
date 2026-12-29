#ifndef QUIVER_PARQUET_LAYOUT_H
#define QUIVER_PARQUET_LAYOUT_H

#include "quiver/binary/binary_metadata.h"

#include <cstdint>
#include <string>
#include <vector>

// The Parquet container of a Quiver binary file, created and its footer read through Apache Arrow's parquet
// module. Records are then read and overwritten in place by BinaryFile, at the offsets given here.
//
// One row per (cell, label), label innermost:
//   required int32 <dimension 1..n>   1-based, the values of the dims map
//   required binary label (STRING)
//   required double value
// The dimension and label columns are dictionary-encoded and Zstandard-compressed, and are written once.
// Each row group's value chunk is one PLAIN, uncompressed data page with no statistics and no CRC, so
// its payload is the raw little-endian doubles of whole records and can be overwritten in place.
// The file's BinaryMetadata travels as TOML under the footer key "quiver".
namespace quiver::parquet {

// Where the records live. A record is the labels.size() consecutive doubles of one cell; every row
// group holds cells_per_group records, the last one possibly fewer.
struct Layout {
    int64_t cells_per_group = 0;
    std::vector<int64_t> payload_offsets;  // per row group: file offset of its first double
};

struct Footer {
    BinaryMetadata metadata;
    Layout layout;
};

// Both take the file path without its extension, like the rest of the binary subsystem.

// Creates the whole file with every value NaN, footer included, so it is valid Parquet on return.
Layout write_skeleton(const std::string& file_path, const BinaryMetadata& metadata);

// Reads the footer and checks, from it and the file's first four bytes alone, that the file has the
// layout write_skeleton produces. A Parquet file from another writer is rejected even when it carries the "quiver" key.
Footer read_footer(const std::string& file_path);

}  // namespace quiver::parquet

#endif  // QUIVER_PARQUET_LAYOUT_H
