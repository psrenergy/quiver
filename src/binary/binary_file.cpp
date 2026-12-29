#include "quiver/binary/binary_file.h"

#include "binary_utils.h"
#include "parquet_layout.h"
#include "quiver/binary/dimension.h"

#include <chrono>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <unordered_set>

namespace quiver {

static std::unordered_set<std::string> write_registry;

struct BinaryFile::Impl {
    std::unique_ptr<std::iostream> io;
    std::string file_path;
    std::string registered_path;  // non-empty only for writers; used to unregister on destruction
    BinaryMetadata metadata;
    parquet::Layout layout;         // where the records are; set by open()
    int64_t current_position = -1;  // tracked file position to skip redundant seeks
    char last_operation = '\0';     // 'r' or 'w': a stream needs a seek between a write and a read

    Impl(std::unique_ptr<std::iostream> io, std::string file_path, BinaryMetadata metadata)
        : io(std::move(io)), file_path(std::move(file_path)), metadata(std::move(metadata)) {}

    Impl(Impl&&) noexcept = default;
    Impl& operator=(Impl&&) noexcept = default;

    // Cleanup lives here, not in ~BinaryFile(), because unique_ptr::operator= destroys the
    // old Impl via ~Impl() without calling ~BinaryFile(). Putting it here ensures move-assignment
    // correctly flushes and unregisters the replaced writer.
    ~Impl() {
        if (!registered_path.empty()) {
            write_registry.erase(registered_path);
        }
        if (io) {
            io->flush();
        }
    }
};

BinaryFile::BinaryFile(const std::string& file_path)
    : impl_(std::make_unique<Impl>(nullptr, file_path, BinaryMetadata{})) {}

BinaryFile::~BinaryFile() = default;
BinaryFile::BinaryFile(BinaryFile&& other) noexcept = default;
BinaryFile& BinaryFile::operator=(BinaryFile&& other) noexcept = default;

BinaryFile BinaryFile::open_file(
    const std::string& file_path,
    char mode,
    const std::optional<BinaryMetadata>& metadata
) {
    BinaryFile binary_file(file_path);
    binary_file.open(mode, metadata);
    return binary_file;
}

void BinaryFile::open(char mode, const std::optional<BinaryMetadata>& metadata) {
    namespace fs = std::filesystem;
    const auto& file_path = impl_->file_path;
    auto canonical = fs::weakly_canonical(file_path).string();

    if (write_registry.count(canonical)) {
        throw std::runtime_error("Cannot open_file: file is already open for writing: " + canonical);
    }

    switch (mode) {
    case 'r': {
        // The footer carries the metadata and says where the records are
        auto footer = parquet::read_footer(file_path);
        impl_->metadata = std::move(footer.metadata);
        impl_->layout = std::move(footer.layout);

        impl_->io =
            std::make_unique<std::fstream>(file_path + std::string(PARQUET_EXTENSION), std::ios::in | std::ios::binary);
        return;
    }
    case 'w': {
        // Validate metadata provided
        if (!metadata.has_value()) {
            throw std::invalid_argument("Metadata must be provided when opening a file in write mode.");
        }

        // Write the whole file, every value null (NaN). It is valid from here on; write() only overwrites records.
        impl_->layout = parquet::write_skeleton(file_path, metadata.value());
        impl_->metadata = metadata.value();

        // Reopen without truncating, to overwrite records in place
        impl_->io = std::make_unique<std::fstream>(
            file_path + std::string(PARQUET_EXTENSION),
            std::ios::in | std::ios::out | std::ios::binary
        );

        write_registry.insert(canonical);
        impl_->registered_path = canonical;
        return;
    }
    default:
        throw std::invalid_argument(
            "Invalid file mode: " + std::string(1, mode) + ". Use 'r' for read or 'w' for write."
        );
    }
}

void BinaryFile::close() {
    if (!impl_->io) {
        return;
    }
    impl_->io->flush();
    impl_->io.reset();
    if (!impl_->registered_path.empty()) {
        write_registry.erase(impl_->registered_path);
        impl_->registered_path.clear();
    }
    impl_->current_position = -1;
}

bool BinaryFile::is_open() const {
    return impl_->io && impl_->io->good();
}

std::vector<double> BinaryFile::read(const std::unordered_map<std::string, int64_t>& dims, bool allow_nulls) {
    validate_file_is_open();
    validate_dimension_values(dims);

    go_to_position(calculate_file_position(dims), 'r');

    std::vector<double> data(impl_->metadata.labels.size());
    auto bytes = static_cast<int64_t>(data.size() * sizeof(double));
    impl_->io->read(reinterpret_cast<char*>(data.data()), bytes);
    impl_->current_position += bytes;

    if (!allow_nulls) {
        for (size_t i = 0; i < data.size(); ++i) {
            if (std::isnan(data[i])) {
                std::string dim_str;
                for (const auto& [name, value] : dims) {
                    if (!dim_str.empty()) {
                        dim_str += ", ";
                    }
                    dim_str += name + "=" + std::to_string(value);
                }
                throw std::runtime_error("Cannot read: data at {" + dim_str + "} contains null values");
            }
        }
    }

    return data;
}

void BinaryFile::write(const std::vector<double>& data, const std::unordered_map<std::string, int64_t>& dims) {
    validate_file_is_open();
    validate_dimension_values(dims);
    validate_data_length(data);

    go_to_position(calculate_file_position(dims), 'w');

    auto bytes = static_cast<int64_t>(data.size() * sizeof(double));
    impl_->io->write(reinterpret_cast<const char*>(data.data()), bytes);
    impl_->current_position += bytes;
}

int64_t BinaryFile::calculate_file_position(const std::unordered_map<std::string, int64_t>& dims) const {
    const auto& metadata = impl_->metadata;
    const auto& layout = impl_->layout;

    // Row-major index of the cell
    int64_t cell = 0;
    for (const auto& dim : metadata.dimensions) {
        cell = cell * dim.size + (dims.at(dim.name) - 1);
    }

    // A row group holds whole records, so the record is at a fixed stride inside its group's payload
    const auto record_bytes = static_cast<int64_t>(metadata.labels.size() * sizeof(double));
    return layout.payload_offsets[cell / layout.cells_per_group] + (cell % layout.cells_per_group) * record_bytes;
}

void BinaryFile::go_to_position(int64_t position, char mode) {
    // A writer is one read/write stream: without a seek between the two directions a read returns bytes that
    // were never in the file and the next write is lost, even at the position the last operation ended on.
    if (impl_->current_position == position && impl_->last_operation == mode) {
        return;
    }
    impl_->last_operation = mode;
    switch (mode) {
    case 'r':
        impl_->io->seekg(position);
        break;
    case 'w':
        impl_->io->seekp(position);
        break;
    default:
        throw std::invalid_argument(
            "Invalid seek mode: " + std::string(1, mode) + ". Use 'r' for read or 'w' for write."
        );
    }
    impl_->current_position = position;
}

void BinaryFile::validate_file_is_open() const {
    if (!impl_->io || !impl_->io->good()) {
        throw std::runtime_error("File is not open: " + impl_->file_path);
    }
}

void BinaryFile::validate_dimension_values(const std::unordered_map<std::string, int64_t>& dims) {
    const auto& metadata = impl_->metadata;
    const auto& dimensions = metadata.dimensions;

    // Check count
    if (dims.size() != dimensions.size()) {
        throw std::invalid_argument(
            "Expected " + std::to_string(dimensions.size()) + " dimensions, got " + std::to_string(dims.size())
        );
    }

    // Check all dimension names exist and values are in bounds
    for (size_t i = 0; i < dimensions.size(); ++i) {
        const auto& dim = dimensions[i];
        auto it = dims.find(dim.name);
        if (it == dims.end()) {
            throw std::invalid_argument("Missing required dimension: '" + dim.name + "'");
        }
        int64_t value = it->second;
        if (value < 1 || value > dim.size) {
            throw std::invalid_argument(
                "Dimension '" + dim.name + "' value " + std::to_string(value) + " is out of bounds [1, " +
                std::to_string(dim.size) + "]"
            );
        }
    }

    if (metadata.number_of_time_dimensions() > 1) {
        // The start of the cell the coordinates name
        auto datetime = metadata.initial_datetime;
        for (const auto& dim : dimensions) {
            if (dim.is_time_dimension()) {
                datetime = dim.time->add_offset_from_int(datetime, dims.at(dim.name));
            }
        }

        // An inner value past the real length of its parent's period (day 30 of February, hour 700 of February)
        // spills into the next period, where its position is no longer the value given
        for (size_t i = 0; i < dimensions.size(); ++i) {
            const auto& dim = dimensions[i];
            if (!dim.is_time_dimension() || dim.time->parent_dimension_index == -1) {
                continue;
            }

            int64_t expected_value = dims.at(dim.name);
            int64_t resulting_value = position_in_parent(metadata, i, datetime);
            if (expected_value != resulting_value) {
                throw std::invalid_argument(
                    "Invalid values for time dimensions: dimension '" + dim.name + "' has value " +
                    std::to_string(expected_value) + " but the resulting datetime implies " +
                    std::to_string(resulting_value)
                );
            }
        }
    }
}

void BinaryFile::validate_data_length(const std::vector<double>& data) {
    if (data.size() != impl_->metadata.labels.size()) {
        throw std::invalid_argument(
            "Data length " + std::to_string(data.size()) + " does not match expected length " +
            std::to_string(impl_->metadata.labels.size())
        );
    }
}

const BinaryMetadata& BinaryFile::get_metadata() const {
    return impl_->metadata;
}

const std::string& BinaryFile::get_file_path() const {
    return impl_->file_path;
}

}  // namespace quiver
