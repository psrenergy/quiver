#ifndef QUIVER_CSV_CONVERTER_H
#define QUIVER_CSV_CONVERTER_H

#include "../export.h"

#include <string>

namespace quiver {

// `file_path` names the binary file without its ".parquet" extension. Its text form is the pair
// `file_path` + ".csv" and `file_path` + ".toml" (the metadata): bin_to_csv writes both, csv_to_bin reads both.
QUIVER_API void bin_to_csv(const std::string& file_path, bool aggregate_time_dimensions = true);
QUIVER_API void csv_to_bin(const std::string& file_path);

}  // namespace quiver

#endif  // QUIVER_CSV_CONVERTER_H
