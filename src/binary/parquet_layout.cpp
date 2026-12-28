#include "parquet_layout.h"

#include "binary_utils.h"

#include <algorithm>
#include <bit>
#include <cstring>
#include <fstream>
#include <limits>
#include <numeric>
#include <optional>
#include <stdexcept>
#include <string_view>
#include <utility>

namespace quiver::parquet {

namespace {

static_assert(std::endian::native == std::endian::little, "Parquet stores little-endian values");

constexpr std::string_view MAGIC = "PAR1";
constexpr std::string_view METADATA_KEY = "quiver";
constexpr int64_t TARGET_ROWS_PER_GROUP = int64_t{1} << 20;
// A dictionary is per column chunk, so with very many labels a group of few cells would be mostly label names.
constexpr int64_t MIN_CELLS_PER_GROUP = 256;
constexpr int64_t NAN_BLOCK_DOUBLES = int64_t{1} << 17;                  // 1 MiB
constexpr int64_t MAX_PAGE_BYTES = std::numeric_limits<int32_t>::max();  // a page size is an i32

// Parquet and Thrift constants, by their names in parquet.thrift and the compact protocol.
enum ThriftType : int { T_I32 = 5, T_I64 = 6, T_BINARY = 8, T_LIST = 9, T_STRUCT = 12 };
enum PhysicalType : int { INT32 = 1, DOUBLE = 5, BYTE_ARRAY = 6 };
enum Encoding : int { PLAIN = 0, RLE = 3, RLE_DICTIONARY = 8 };
enum PageType : int { DATA_PAGE = 0, DICTIONARY_PAGE = 2 };
enum Codec : int { UNCOMPRESSED = 0, SNAPPY = 1 };
constexpr int REQUIRED = 0;

// ============================================================================
// Writing
// ============================================================================

// Thrift compact protocol, write side.
struct ThriftWriter {
    std::string out;
    std::vector<int> last_id;  // one per open struct

    void varint(uint64_t v) {
        while (v >= 0x80) {
            out.push_back(static_cast<char>(v | 0x80));
            v >>= 7;
        }
        out.push_back(static_cast<char>(v));
    }
    void zigzag(int64_t v) {
        varint((static_cast<uint64_t>(v) << 1) ^ static_cast<uint64_t>(v >> 63));
    }
    void binary(std::string_view s) {
        varint(s.size());
        out.append(s);
    }
    void field(int id, int type) {
        const int delta = id - last_id.back();
        if (delta > 0 && delta <= 15) {
            out.push_back(static_cast<char>((delta << 4) | type));
        } else {
            out.push_back(static_cast<char>(type));
            zigzag(id);
        }
        last_id.back() = id;
    }
    void i32(int id, int64_t v) {
        field(id, T_I32);
        zigzag(v);
    }
    void i64(int id, int64_t v) {
        field(id, T_I64);
        zigzag(v);
    }
    void str(int id, std::string_view s) {
        field(id, T_BINARY);
        binary(s);
    }
    void list(int id, int element_type, size_t count) {
        field(id, T_LIST);
        if (count < 15) {
            out.push_back(static_cast<char>((count << 4) | element_type));
        } else {
            out.push_back(static_cast<char>(0xF0 | element_type));
            varint(count);
        }
    }
    // A top-level struct, or a list element
    void begin() {
        last_id.push_back(0);
    }
    // A struct-valued field
    void begin(int id) {
        field(id, T_STRUCT);
        last_id.push_back(0);
    }
    void end() {
        out.push_back(0);
        last_id.pop_back();
    }
};

// A raw Snappy block. With `period` > 0 the caller states that bytes [lead, size) repeat every `period` bytes,
// so the block is one literal and copies at that distance (a 4-byte offset once it exceeds 65,535, which the
// matcher below cannot reach). Otherwise a greedy 4-byte hash matcher over the last 64 KiB.
std::string snappy_compress(std::string_view in, size_t lead = 0, size_t period = 0) {
    std::string out;
    const size_t n = in.size();
    for (uint64_t v = n;; v >>= 7) {  // preamble: the uncompressed length as a varint
        if (v < 0x80) {
            out.push_back(static_cast<char>(v));
            break;
        }
        out.push_back(static_cast<char>(v | 0x80));
    }
    auto literal = [&](size_t from, size_t to) {
        while (from < to) {
            const size_t length = std::min<size_t>(to - from, 65536);
            if (length <= 60) {
                out.push_back(static_cast<char>((length - 1) << 2));
            } else {
                out.push_back(static_cast<char>(61 << 2));
                out.push_back(static_cast<char>((length - 1) & 0xFF));
                out.push_back(static_cast<char>((length - 1) >> 8));
            }
            out.append(in.substr(from, length));
            from += length;
        }
    };
    auto copy = [&](size_t offset, size_t length) {
        const bool far = offset > 65535;
        while (length > 0) {
            const size_t part = std::min<size_t>(length, 64);
            out.push_back(static_cast<char>(((part - 1) << 2) | (far ? 3 : 2)));
            for (int byte = 0; byte < (far ? 4 : 2); ++byte) {
                out.push_back(static_cast<char>(offset >> (8 * byte)));
            }
            length -= part;
        }
    };

    if (period > 0) {
        const size_t head = std::min(n, lead + period);
        literal(0, head);
        copy(period, n - head);
        return out;
    }

    std::vector<uint32_t> table(size_t{1} << 14, 0);  // hash of 4 bytes -> their position + 1
    size_t i = 0;
    size_t pending = 0;  // start of the bytes not yet emitted
    while (i + 4 <= n) {
        uint32_t word;
        std::memcpy(&word, in.data() + i, 4);
        uint32_t& slot = table[(word * 0x1E35A7BDu) >> 18];
        const size_t candidate = slot;
        slot = static_cast<uint32_t>(i + 1);
        const size_t offset = i + 1 - candidate;
        if (candidate == 0 || offset > 65535 || std::memcmp(in.data() + i - offset, in.data() + i, 4) != 0) {
            ++i;
            continue;
        }
        size_t length = 4;
        while (i + length < n && in[i + length] == in[i + length - offset]) {
            ++length;
        }
        literal(pending, i);
        copy(offset, length);
        i += length;
        pending = i;
    }
    literal(pending, n);
    return out;
}

std::string page_header(PageType type, int64_t uncompressed, int64_t compressed, int64_t values, Encoding encoding) {
    ThriftWriter t;
    t.begin();
    t.i32(1, type);
    t.i32(2, uncompressed);
    t.i32(3, compressed);
    t.begin(type == DATA_PAGE ? 5 : 7);  // DataPageHeader / DictionaryPageHeader
    t.i32(1, values);
    t.i32(2, encoding);
    if (type == DATA_PAGE) {
        t.i32(3, RLE);  // definition and repetition level encodings: required fields, though a flat
        t.i32(4, RLE);  // schema of required columns has no levels
    }
    t.end();
    t.end();
    return std::move(t.out);
}

// The header of a value page. Its size varies with `rows` (varints), which is why the payload offsets are a
// table and not arithmetic, and it is what read_footer measures a foreign file's value chunk against.
std::string value_page_header(int64_t rows) {
    return page_header(DATA_PAGE, rows * 8, rows * 8, rows, PLAIN);
}

void append_int32(std::string& out, int32_t value) {
    out.append(reinterpret_cast<const char*>(&value), sizeof(value));
}

// The uncompressed pages of one dictionary-encoded column chunk.
struct Pages {
    std::string dictionary;
    std::string data;
    int32_t dictionary_count = 0;
    size_t lead = 0;  // the snappy_compress hint for `data`
    size_t period = 0;
    std::optional<std::pair<int32_t, int32_t>> min_max;
};

// Dimension `index` over cells [first_cell, last_cell). Its value at a cell is cell / stride % size + 1 and a
// cell spans n_labels rows, so the column is RLE runs computed without materializing a row.
Pages dimension_pages(
    const BinaryMetadata& metadata,
    size_t index,
    int64_t first_cell,
    int64_t last_cell,
    int64_t stride
) {
    const auto n_labels = static_cast<int64_t>(metadata.labels.size());
    const int64_t size = metadata.dimensions[index].size;

    std::vector<std::pair<int32_t, int64_t>> runs;  // value, rows
    int32_t min = std::numeric_limits<int32_t>::max();
    int32_t max = 0;
    for (int64_t cell = first_cell; cell < last_cell;) {
        const int64_t next = std::min(last_cell, (cell / stride + 1) * stride);
        const auto value = static_cast<int32_t>(cell / stride % size + 1);
        runs.emplace_back(value, (next - cell) * n_labels);
        min = std::min(min, value);
        max = std::max(max, value);
        cell = next;
    }

    Pages pages;
    pages.min_max = {min, max};
    for (int64_t value = min; value <= max; ++value) {  // int64: max can be INT32_MAX
        append_int32(pages.dictionary, static_cast<int32_t>(value));
    }
    pages.dictionary_count = max - min + 1;

    const int bit_width = std::max(1, static_cast<int>(std::bit_width(static_cast<uint32_t>(max - min))));
    ThriftWriter hybrid;  // for varint() only
    hybrid.out.push_back(static_cast<char>(bit_width));
    for (const auto& [value, rows] : runs) {
        hybrid.varint(static_cast<uint64_t>(rows) << 1);  // an RLE run
        const auto dictionary_index = static_cast<uint32_t>(value - min);
        hybrid.out.append(reinterpret_cast<const char*>(&dictionary_index), (bit_width + 7) / 8);
    }
    pages.data = std::move(hybrid.out);
    return pages;
}

// The label column of a row group of `rows` rows: the dictionary index is row % n_labels, never a run, so the
// page is one bit-packed run whose bytes repeat with a period snappy_compress is told.
Pages label_pages(const BinaryMetadata& metadata, int64_t rows) {
    const auto n_labels = static_cast<int64_t>(metadata.labels.size());

    Pages pages;
    for (const auto& label : metadata.labels) {
        append_int32(pages.dictionary, static_cast<int32_t>(label.size()));
        pages.dictionary += label;
    }
    pages.dictionary_count = static_cast<int32_t>(n_labels);

    const int bit_width = std::max(1, static_cast<int>(std::bit_width(static_cast<uint64_t>(n_labels - 1))));
    const int64_t groups_of_eight = (rows + 7) / 8;  // the padding indices continue the cycle; readers ignore them
    ThriftWriter hybrid;                             // for varint() only
    hybrid.out.push_back(static_cast<char>(bit_width));
    hybrid.varint((static_cast<uint64_t>(groups_of_eight) << 1) | 1);  // a bit-packed run
    pages.lead = hybrid.out.size();
    const uint64_t cycle_bits = static_cast<uint64_t>(n_labels) * bit_width;
    pages.period = static_cast<size_t>(cycle_bits / std::gcd(cycle_bits, uint64_t{8}));

    uint64_t bits = 0;
    int n_bits = 0;
    for (int64_t i = 0, label = 0; i < groups_of_eight * 8; ++i) {
        bits |= static_cast<uint64_t>(label) << n_bits;
        n_bits += bit_width;
        for (; n_bits >= 8; n_bits -= 8, bits >>= 8) {
            hybrid.out.push_back(static_cast<char>(bits));
        }
        if (++label == n_labels) {
            label = 0;
        }
    }
    pages.data = std::move(hybrid.out);
    return pages;
}

// The file being written, and how many bytes went into it: the offsets the footer records.
struct File {
    std::ofstream out;
    int64_t position = 0;

    void write(std::string_view bytes) {
        out.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
        position += static_cast<int64_t>(bytes.size());
    }
};

// What the footer records about one column chunk.
struct Chunk {
    PhysicalType type = DOUBLE;
    std::string_view name;
    int64_t uncompressed = 0;  // page headers included
    int64_t compressed = 0;
    int64_t data_page_offset = 0;
    std::optional<int64_t> dictionary_page_offset;  // engaged: RLE_DICTIONARY and Snappy; else PLAIN, uncompressed
    std::optional<std::pair<int32_t, int32_t>> min_max;
};

// A dictionary page and the data page indexing it, both Snappy-compressed.
Chunk write_dictionary_chunk(File& file, PhysicalType type, std::string_view name, int64_t rows, const Pages& pages) {
    Chunk chunk;
    chunk.type = type;
    chunk.name = name;
    auto write_page = [&](PageType page_type,
                          std::string_view payload,
                          const std::string& packed,
                          int64_t values,
                          Encoding encoding) {
        const std::string header = page_header(
            page_type,
            static_cast<int64_t>(payload.size()),
            static_cast<int64_t>(packed.size()),
            values,
            encoding
        );
        file.write(header);
        file.write(packed);
        chunk.uncompressed += static_cast<int64_t>(header.size() + payload.size());
        chunk.compressed += static_cast<int64_t>(header.size() + packed.size());
    };
    chunk.dictionary_page_offset = file.position;
    write_page(DICTIONARY_PAGE, pages.dictionary, snappy_compress(pages.dictionary), pages.dictionary_count, PLAIN);
    chunk.data_page_offset = file.position;
    write_page(DATA_PAGE, pages.data, snappy_compress(pages.data, pages.lead, pages.period), rows, RLE_DICTIONARY);
    chunk.min_max = pages.min_max;
    return chunk;
}

// One NaN-filled value page, after the 0-7 zero bytes that start its payload on a multiple of 8.
Chunk write_value_chunk(File& file, int64_t rows, const std::vector<double>& nan_block) {
    const std::string header = value_page_header(rows);
    constexpr std::string_view zeros("\0\0\0\0\0\0\0", 7);
    file.write(zeros.substr(0, static_cast<size_t>(8 - (file.position + static_cast<int64_t>(header.size())) % 8) % 8));

    Chunk chunk;
    chunk.name = VALUE_COLUMN;
    chunk.data_page_offset = file.position;
    file.write(header);
    for (int64_t remaining = rows; remaining > 0;) {
        const int64_t count = std::min(remaining, static_cast<int64_t>(nan_block.size()));
        file.write({reinterpret_cast<const char*>(nan_block.data()), static_cast<size_t>(count) * sizeof(double)});
        remaining -= count;
    }
    chunk.uncompressed = chunk.compressed = file.position - chunk.data_page_offset;
    return chunk;
}

void append_column_chunk(ThriftWriter& footer, const Chunk& chunk, int64_t rows) {
    const bool dictionary = chunk.dictionary_page_offset.has_value();
    footer.begin();
    footer.i64(2, 0);  // file_offset: deprecated, still required
    footer.begin(3);   // ColumnMetaData
    footer.i32(1, chunk.type);
    footer.list(2, T_I32, dictionary ? 3 : 2);
    footer.zigzag(PLAIN);
    footer.zigzag(RLE);
    if (dictionary) {
        footer.zigzag(RLE_DICTIONARY);
    }
    footer.list(3, T_BINARY, 1);  // path_in_schema
    footer.binary(chunk.name);
    footer.i32(4, dictionary ? SNAPPY : UNCOMPRESSED);
    footer.i64(5, rows);
    footer.i64(6, chunk.uncompressed);
    footer.i64(7, chunk.compressed);
    footer.i64(9, chunk.data_page_offset);
    if (dictionary) {
        footer.i64(11, *chunk.dictionary_page_offset);
    }
    if (chunk.min_max) {
        footer.begin(12);                                                                         // Statistics
        footer.i64(3, 0);                                                                         // null_count
        footer.str(5, {reinterpret_cast<const char*>(&chunk.min_max->second), sizeof(int32_t)});  // max_value
        footer.str(6, {reinterpret_cast<const char*>(&chunk.min_max->first), sizeof(int32_t)});   // min_value
        footer.end();
    }
    footer.end();
    footer.end();
}

void append_schema_column(ThriftWriter& footer, PhysicalType type, std::string_view name) {
    footer.begin();
    footer.i32(1, type);
    footer.i32(3, REQUIRED);
    footer.str(4, name);
    if (type == BYTE_ARRAY) {
        footer.i32(6, 0);  // converted_type UTF8, for readers older than logical types
        footer.begin(10);  // LogicalType
        footer.begin(1);   // STRING
        footer.end();
        footer.end();
    }
    footer.end();
}

// ============================================================================
// Reading
// ============================================================================

// Why a file is not a Quiver binary file. read_footer turns it into the Pattern 1 message.
struct NotQuiver {
    std::string reason;
};

// Thrift compact protocol, read side: a struct walker that skips every field its caller does not consume.
struct ThriftReader {
    const uint8_t* cursor;
    const uint8_t* end;
    int depth = 0;

    [[noreturn]] static void fail() {
        throw NotQuiver{"its footer is malformed"};
    }

    uint8_t byte() {
        if (cursor >= end) {
            fail();
        }
        return *cursor++;
    }
    uint64_t varint() {
        uint64_t value = 0;
        for (int shift = 0; shift < 64; shift += 7) {
            const uint8_t b = byte();
            value |= static_cast<uint64_t>(b & 0x7F) << shift;
            if (!(b & 0x80)) {
                return value;
            }
        }
        fail();
    }
    int64_t zigzag() {
        const uint64_t value = varint();
        return static_cast<int64_t>(value >> 1) ^ -static_cast<int64_t>(value & 1);
    }
    std::string_view binary() {
        const uint64_t size = varint();
        if (size > static_cast<uint64_t>(end - cursor)) {
            fail();
        }
        const std::string_view value(reinterpret_cast<const char*>(cursor), static_cast<size_t>(size));
        cursor += size;
        return value;
    }
    std::pair<int, uint64_t> list() {  // element type, count
        const uint8_t b = byte();
        return {b & 0x0F, (b >> 4) == 15 ? varint() : static_cast<uint64_t>(b >> 4)};
    }
    // Entering a struct or a skipped container. Both recurse, and a level of nesting costs a footer one byte.
    void descend() {
        if (++depth > 32) {
            fail();
        }
    }
    // on_field(id) returns true when it consumed the field's value; otherwise the value is skipped.
    template <typename OnField>
    void structure(OnField&& on_field) {
        descend();
        for (int id = 0;;) {
            const uint8_t b = byte();
            if (b == 0) {
                break;
            }
            id = (b >> 4) ? id + (b >> 4) : static_cast<int>(zigzag());
            if (!on_field(id)) {
                skip(b & 0x0F, /*in_container=*/false);
            }
        }
        --depth;
    }
    void skip(int type, bool in_container) {
        switch (type) {
        case 1:  // true and false: a field carries its value in the type nibble, a container element takes a byte
        case 2:
            if (in_container) {
                byte();
            }
            break;
        case 3:  // i8
            byte();
            break;
        case 4:  // i16, i32, i64
        case T_I32:
        case T_I64:
            varint();
            break;
        case 7:  // double
            if (end - cursor < 8) {
                fail();
            }
            cursor += 8;
            break;
        case T_BINARY:
            binary();
            break;
        case T_LIST:
        case 10: {  // set
            descend();
            const auto [element_type, count] = list();
            for (uint64_t i = 0; i < count; ++i) {
                skip(element_type, /*in_container=*/true);
            }
            --depth;
            break;
        }
        case 11: {  // map
            const uint64_t count = varint();
            if (count == 0) {
                break;
            }
            descend();
            const uint8_t types = byte();
            for (uint64_t i = 0; i < count; ++i) {
                skip(types >> 4, /*in_container=*/true);
                skip(types & 0x0F, /*in_container=*/true);
            }
            --depth;
            break;
        }
        case T_STRUCT:
            structure([](int) { return false; });
            break;
        default:
            fail();
        }
    }
};

struct SchemaElement {
    std::string_view name;  // into the footer bytes
    int64_t type = -1;
    int64_t repetition = -1;
    int64_t children = 0;
};

// The fields of a ColumnChunk that decide whether its payload is raw doubles at a known offset.
struct ColumnChunk {
    int64_t codec = -1;
    int64_t compressed = -1;
    int64_t data_page_offset = -1;
    bool plain = true;  // every listed encoding is PLAIN or RLE (the level encoding every chunk lists)
    bool dictionary = false;
    bool min_max = false;
};

struct RowGroup {
    int64_t rows = -1;
    uint64_t columns = 0;
    ColumnChunk value;  // the last column chunk
};

struct FileMetaData {
    std::vector<SchemaElement> schema;  // the root, then the columns
    int64_t num_rows = -1;
    std::vector<RowGroup> row_groups;
    std::optional<std::string> quiver_toml;
};

ColumnChunk read_column_chunk(ThriftReader& reader) {
    ColumnChunk chunk;
    reader.structure([&](int id) {
        if (id != 3) {  // meta_data
            return false;
        }
        reader.structure([&](int field) {
            switch (field) {
            case 2: {  // encodings
                const uint64_t count = reader.list().second;
                for (uint64_t i = 0; i < count; ++i) {
                    const int64_t encoding = reader.zigzag();
                    chunk.plain &= encoding == PLAIN || encoding == RLE;
                }
                return true;
            }
            case 4:
                chunk.codec = reader.zigzag();
                return true;
            case 7:
                chunk.compressed = reader.zigzag();  // total_compressed_size
                return true;
            case 9:
                chunk.data_page_offset = reader.zigzag();
                return true;
            case 11:
                chunk.dictionary = true;  // dictionary_page_offset
                return false;
            case 12:  // statistics: anything but null_count and distinct_count is a min or a max
                reader.structure([&](int statistic) {
                    chunk.min_max |= statistic != 3 && statistic != 4;
                    return false;
                });
                return true;
            default:
                return false;
            }
        });
        return true;
    });
    return chunk;
}

// The schema names of the result are views into `footer`.
FileMetaData read_file_metadata(std::string_view footer) {
    const auto* begin = reinterpret_cast<const uint8_t*>(footer.data());
    ThriftReader reader{begin, begin + footer.size()};
    FileMetaData file;
    reader.structure([&](int id) {
        switch (id) {
        case 2: {  // schema
            const uint64_t count = reader.list().second;
            for (uint64_t i = 0; i < count; ++i) {
                SchemaElement element;
                reader.structure([&](int field) {
                    switch (field) {
                    case 1:
                        element.type = reader.zigzag();
                        return true;
                    case 3:
                        element.repetition = reader.zigzag();
                        return true;
                    case 4:
                        element.name = reader.binary();
                        return true;
                    case 5:
                        element.children = reader.zigzag();
                        return true;
                    default:
                        return false;
                    }
                });
                // What no writer produces is refused here, not after the whole list is stored: an element
                // can be a single byte of footer, so a list of empty ones would cost many times the file.
                if (element.name.empty()) {
                    reader.fail();
                }
                file.schema.push_back(element);
            }
            return true;
        }
        case 3:
            file.num_rows = reader.zigzag();
            return true;
        case 4: {  // row_groups
            const uint64_t count = reader.list().second;
            for (uint64_t i = 0; i < count; ++i) {
                RowGroup group;
                reader.structure([&](int field) {
                    if (field == 1) {  // columns
                        group.columns = reader.list().second;
                        for (uint64_t column = 0; column < group.columns; ++column) {
                            group.value = read_column_chunk(reader);
                        }
                        return true;
                    }
                    if (field == 3) {
                        group.rows = reader.zigzag();
                        return true;
                    }
                    return false;
                });
                if (group.rows < 0 || group.columns == 0) {  // as for the schema
                    reader.fail();
                }
                file.row_groups.push_back(group);
            }
            return true;
        }
        case 5: {  // key_value_metadata
            const uint64_t count = reader.list().second;
            for (uint64_t i = 0; i < count; ++i) {
                std::string_view key;
                std::string_view value;
                reader.structure([&](int field) {
                    if (field == 1) {
                        key = reader.binary();
                    } else if (field == 2) {
                        value = reader.binary();
                    } else {
                        return false;
                    }
                    return true;
                });
                if (key == METADATA_KEY) {
                    file.quiver_toml = value;
                }
            }
            return true;
        }
        default:
            return false;
        }
    });
    return file;
}

// The footer bytes of the file, and the offset they start at (where the last row group must have ended).
std::pair<std::string, int64_t> read_footer_bytes(const std::string& path) {
    std::ifstream in(path, std::ios::binary | std::ios::ate);
    if (!in) {
        throw std::runtime_error("File not found: " + path);
    }
    const auto size = static_cast<int64_t>(in.tellg());
    const auto magic_size = static_cast<int64_t>(MAGIC.size());
    char head[4];
    char tail[8];  // the footer length, then the magic
    if (size < 2 * magic_size + 4) {
        throw NotQuiver{"it is too short to be a Parquet file"};
    }
    in.seekg(0).read(head, sizeof(head));
    in.seekg(size - 8).read(tail, sizeof(tail));
    if (std::string_view(head, 4) != MAGIC || std::string_view(tail + 4, 4) != MAGIC) {
        throw NotQuiver{"it does not start and end with the Parquet magic 'PAR1'"};
    }
    uint32_t footer_length;
    std::memcpy(&footer_length, tail, sizeof(footer_length));
    const int64_t footer_start = size - 8 - static_cast<int64_t>(footer_length);
    if (footer_start < magic_size) {
        throw NotQuiver{"its footer length exceeds the file"};
    }
    std::string footer(footer_length, '\0');
    in.seekg(footer_start).read(footer.data(), static_cast<std::streamsize>(footer.size()));
    if (!in) {
        throw NotQuiver{"its footer cannot be read"};
    }
    return {std::move(footer), footer_start};
}

Footer validated_footer(const std::string& path) {
    const auto [footer_bytes, footer_start] = read_footer_bytes(path);
    const FileMetaData file = read_file_metadata(footer_bytes);
    if (!file.quiver_toml) {
        throw NotQuiver{"its footer has no '" + std::string(METADATA_KEY) + "' key"};
    }

    Footer footer;
    try {
        footer.metadata = BinaryMetadata::from_toml_content(*file.quiver_toml);
    } catch (const std::exception& e) {
        throw NotQuiver{"its '" + std::string(METADATA_KEY) + "' metadata is invalid: " + e.what()};
    }
    const auto& dimensions = footer.metadata.dimensions;
    const auto n_labels = static_cast<int64_t>(footer.metadata.labels.size());

    // The schema: a flat list of the dimensions, the label and the value
    const size_t n_columns = dimensions.size() + 2;
    bool columns_match = file.schema.size() == n_columns + 1 &&
                         file.schema[0].children == static_cast<int64_t>(n_columns) &&
                         file.schema[n_columns - 1].name == LABEL_COLUMN && file.schema[n_columns].name == VALUE_COLUMN;
    for (size_t i = 0; columns_match && i < dimensions.size(); ++i) {
        columns_match = file.schema[i + 1].name == dimensions[i].name;
    }
    if (!columns_match) {
        throw NotQuiver{"its columns are not the dimensions followed by 'label' and 'value'"};
    }
    if (file.schema.back().type != DOUBLE || file.schema.back().repetition != REQUIRED) {
        throw NotQuiver{"its 'value' column is not a required DOUBLE"};
    }

    // The grid: whole records, in row groups of one size except the last
    int64_t expected_rows = n_labels;
    for (const auto& dimension : dimensions) {
        expected_rows *= dimension.size;
    }
    if (file.num_rows != expected_rows) {
        throw NotQuiver{
            "it holds " + std::to_string(file.num_rows) + " rows, its metadata describes " +
            std::to_string(expected_rows)
        };
    }
    int64_t rows_in_groups = 0;
    for (size_t g = 0; g < file.row_groups.size(); ++g) {
        const RowGroup& group = file.row_groups[g];
        const std::string where = "row group " + std::to_string(g + 1);
        const int64_t full_rows = file.row_groups[0].rows;
        const bool last = g + 1 == file.row_groups.size();
        if (group.rows <= 0 || group.rows > MAX_PAGE_BYTES / 8 || group.rows % n_labels != 0 ||
            (last ? group.rows > full_rows : group.rows != full_rows)) {
            throw NotQuiver{where + " does not hold the uniform number of whole records"};
        }
        if (group.columns != n_columns) {
            throw NotQuiver{where + " does not hold one chunk per column"};
        }

        // The value chunk: one page of raw doubles that a write can overwrite without falsifying anything
        const ColumnChunk& value = group.value;
        if (value.codec != UNCOMPRESSED || !value.plain || value.dictionary) {
            throw NotQuiver{"the value chunk of " + where + " is not PLAIN and uncompressed"};
        }
        if (value.min_max) {
            throw NotQuiver{"the value chunk of " + where + " carries min/max statistics"};
        }
        const auto header_size = static_cast<int64_t>(value_page_header(group.rows).size());
        if (value.compressed != header_size + group.rows * 8) {
            throw NotQuiver{"the value chunk of " + where + " is not a single data page"};
        }
        if (value.data_page_offset < static_cast<int64_t>(MAGIC.size()) ||
            value.data_page_offset > footer_start - value.compressed) {
            throw NotQuiver{"the value chunk of " + where + " lies outside the file"};
        }
        footer.layout.payload_offsets.push_back(value.data_page_offset + header_size);
        rows_in_groups += group.rows;
    }
    if (rows_in_groups != file.num_rows) {
        throw NotQuiver{"its row groups do not add up to its row count"};
    }
    footer.layout.cells_per_group = file.row_groups[0].rows / n_labels;
    return footer;
}

}  // namespace

Layout write_skeleton(const std::string& file_path, const BinaryMetadata& metadata) {
    const std::string toml = metadata.to_toml();  // validates, before the file is created
    const auto& dimensions = metadata.dimensions;
    const auto n_labels = static_cast<int64_t>(metadata.labels.size());
    const size_t n_columns = dimensions.size() + 2;
    int64_t cells = 1;
    for (const auto& dimension : dimensions) {
        cells *= dimension.size;
    }

    Layout layout;
    layout.cells_per_group = std::min(cells, std::max(MIN_CELLS_PER_GROUP, TARGET_ROWS_PER_GROUP / n_labels));
    if (layout.cells_per_group * n_labels * 8 > MAX_PAGE_BYTES) {
        throw std::runtime_error(
            "Cannot open_file: a row group of " + std::to_string(layout.cells_per_group) + " cells with " +
            std::to_string(n_labels) + " labels would reach the 2 GiB limit of a Parquet page"
        );
    }
    const int64_t n_groups = (cells + layout.cells_per_group - 1) / layout.cells_per_group;

    const std::string path = file_path + std::string(PARQUET_EXTENSION);
    File file{std::ofstream(path, std::ios::binary)};
    file.write(MAGIC);

    ThriftWriter footer;  // FileMetaData, built as the chunks go out
    footer.begin();
    footer.i32(1, 1);                         // version
    footer.list(2, T_STRUCT, n_columns + 1);  // schema: the root, then the columns
    footer.begin();
    footer.i32(3, REQUIRED);
    footer.str(4, "schema");
    footer.i32(5, static_cast<int64_t>(n_columns));
    footer.end();
    for (const auto& dimension : dimensions) {
        append_schema_column(footer, INT32, dimension.name);
    }
    append_schema_column(footer, BYTE_ARRAY, LABEL_COLUMN);
    append_schema_column(footer, DOUBLE, VALUE_COLUMN);
    footer.i64(3, cells * n_labels);  // num_rows
    footer.list(4, T_STRUCT, static_cast<size_t>(n_groups));

    const std::vector<double> nan_block(
        static_cast<size_t>(std::min(layout.cells_per_group * n_labels, NAN_BLOCK_DOUBLES)),
        std::numeric_limits<double>::quiet_NaN()
    );
    Pages labels;  // the same for every row group but a shorter last one
    int64_t labels_rows = 0;
    for (int64_t group = 0; group < n_groups; ++group) {
        const int64_t first_cell = group * layout.cells_per_group;
        const int64_t last_cell = std::min(cells, first_cell + layout.cells_per_group);
        const int64_t rows = (last_cell - first_cell) * n_labels;
        const int64_t group_offset = file.position;
        int64_t uncompressed = 0;
        int64_t compressed = 0;

        footer.begin();  // RowGroup
        footer.list(1, T_STRUCT, n_columns);
        auto add = [&](const Chunk& chunk) {
            append_column_chunk(footer, chunk, rows);
            uncompressed += chunk.uncompressed;
            compressed += chunk.compressed;
        };
        int64_t stride = cells;  // cells between two changes of the dimension's value
        for (size_t i = 0; i < dimensions.size(); ++i) {
            stride /= dimensions[i].size;
            const Pages pages = dimension_pages(metadata, i, first_cell, last_cell, stride);
            add(write_dictionary_chunk(file, INT32, dimensions[i].name, rows, pages));
        }
        if (rows != labels_rows) {
            labels = label_pages(metadata, rows);
            labels_rows = rows;
        }
        add(write_dictionary_chunk(file, BYTE_ARRAY, LABEL_COLUMN, rows, labels));
        add(write_value_chunk(file, rows, nan_block));
        layout.payload_offsets.push_back(file.position - rows * 8);

        footer.i64(2, uncompressed);  // total_byte_size
        footer.i64(3, rows);
        footer.i64(5, group_offset);
        footer.i64(6, compressed);
        footer.end();
    }

    footer.list(5, T_STRUCT, 1);  // key_value_metadata
    footer.begin();
    footer.str(1, METADATA_KEY);
    footer.str(2, toml);
    footer.end();
    footer.str(6, "quiver " QUIVER_VERSION);  // created_by
    footer.list(7, T_STRUCT, n_columns);      // column_orders: TYPE_ORDER, which makes min_value/max_value usable
    for (size_t i = 0; i < n_columns; ++i) {
        footer.begin();
        footer.begin(1);
        footer.end();
        footer.end();
    }
    footer.end();

    file.write(footer.out);
    const auto footer_length = static_cast<uint32_t>(footer.out.size());
    file.write({reinterpret_cast<const char*>(&footer_length), sizeof(footer_length)});
    file.write(MAGIC);
    file.out.flush();
    if (!file.out) {
        throw std::runtime_error("Failed to open_file: cannot write '" + path + "'");
    }
    return layout;
}

Footer read_footer(const std::string& file_path) {
    const std::string path = file_path + std::string(PARQUET_EXTENSION);
    try {
        return validated_footer(path);
    } catch (const NotQuiver& rejection) {
        throw std::runtime_error("Cannot open_file: '" + path + "' is not a Quiver binary file: " + rejection.reason);
    }
}

}  // namespace quiver::parquet
