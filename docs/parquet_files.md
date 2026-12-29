# Parquet Files

`quiver::ParquetFile` writes and reads a multidimensional table of doubles as one ordinary
[Apache Parquet](https://parquet.apache.org/) file. The file describes itself: its column names,
units, descriptions and layout are all in the file, so DuckDB, pyarrow, polars or an agent that is
handed only the `.parquet` can use it with no Quiver code.

It is a separate file type from the `.qvr` binary files (`BinaryFile`), and for now it exists in
C++ only: no C API, no bindings, no expressions, and no converter to or from `.qvr`.

## What the file looks like

One row per cell, and every cell is a row. The columns are the dimensions, in order, followed by
one column per label. Rows are sorted by the dimension columns, the first one outermost.

| Column | Parquet type | Content |
|--------|--------------|---------|
| a dimension | `INT32`, required | the 1-based index |
| a time dimension | `INT64` `TIMESTAMP(isAdjustedToUTC=false, MICROS)` | the start of its period |
| a label | `DOUBLE`, optional | the value; null if it was never written |

A cell is one combination of the dimension values, and a label is one value column (one series).
Column names are the names as given, so a name with a space or a dot needs quoting in SQL.

A file with dimensions `scenario` (2), `stage` (monthly, 14) and `block` (hourly, 744), labels
`load`, `price` and `spill`, and an initial datetime of 2023-12-15 06:00 starts like this:

```text
scenario  stage                block                load   price  spill
1         2023-12-01 00:00:00  2023-12-01 00:00:00  ...
1         2023-12-01 00:00:00  2023-12-01 01:00:00  ...
```

### Time dimensions

A dimension declared with a frequency (`yearly`, `monthly`, `weekly`, `daily`, `hourly`) is a time
dimension, and the file has one initial datetime. Quiver computes the timestamps with the same
calendar rules as binary files:

- A time dimension nests inside the time dimension before it. Frequencies must go from the lowest
  to the highest, without repeats, and `weekly` can only be the outermost. An inner dimension's
  size must fit its parent's period: 12 months in a year, 28 to 31 days in a month, 672 to 744
  hours in a month, and so on.
- Each time column holds the start of that dimension's period for the row, a period that lasts one
  unit of the frequency. In the example above, `stage` is the first instant of the month and
  `block` the first instant of the hour. The innermost time column is therefore the row's own
  time and the outer ones are the periods around it, for grouping and filtering. A column named
  `hour` holds a full timestamp, not a number from 1 to 744; `where year = 2023` does not compare.
- Years and months are calendar periods: period 1 of the outermost dimension is the year or month
  that holds the initial datetime, so its column starts at January 1 or at the 1st, not at the
  initial datetime. A week is seven days counted from the day of the initial datetime.
- An inner index is a calendar position inside its parent's period (day of the month, hour of the
  month). The initial datetime only anchors the calendar: the cells of the first period that fall
  before it are ordinary cells. It must be a whole second in the years 0001 to 9999.
- **A calendar cell that does not exist is still a row.** With 31 days in every month, day 30 of
  February has a row, because the file is dense and a row's position follows from its indices. On
  that row the inner time column is null (and every time column nested inside it), the outer time
  columns still hold their period, and every label is null. `write` and `read` refuse such a cell.
  `where block is not null` (the innermost time column) selects the real cells; without it,
  `count(*)` counts the padding rows too.

Timestamps have no time zone: they are the wall-clock instants the caller's calendar describes.
The file does not say whether a value is a mean over its period, a sum or an instantaneous
reading; put that in the label's description.

### Nulls

A value that was never written is a real Parquet null. In the C++ API values are doubles, so NaN
written becomes null in the file and null reads back as NaN. The file never holds a NaN.

### Metadata a generic reader sees

- **Column names** are the dimension and label names.
- **Field metadata** on every column, stored in the Arrow schema (`ARROW:schema`), which pyarrow
  shows as `schema.field("load").metadata`: `role` (`dimension` or `value`), and when set `unit`,
  `description` and, for a time dimension, `frequency`.
- **Footer key-values**, readable from any tool (`parquet_kv_metadata` in DuckDB):
  - `description`: the file's free-text description, when one was given.
  - `layout`: a paragraph in English that explains the layout above: cells, labels, what each
    time column holds, the initial datetime, the padding rows and the filter that drops them,
    nulls, and the DuckDB query that prints the `quiver` key.
  - `quiver`: a JSON document with everything `ParquetFile` needs to reopen the file and
    everything the field metadata says, for tools that do not decode the Arrow schema:

    ```json
    {
      "format": "quiver parquet file",
      "version": 1,
      "description": "Nested: monthly stages with hourly blocks",
      "initial_datetime": "2023-12-15T06:00:00",
      "dimensions": [
        { "name": "scenario", "size": 2 },
        { "name": "stage", "size": 14, "frequency": "monthly", "description": "Monthly stage" },
        { "name": "block", "size": 744, "frequency": "hourly" }
      ],
      "labels": [
        { "name": "load", "unit": "MW", "description": "System load" },
        { "name": "price", "unit": "$/MWh" }
      ]
    }
    ```
- `created_by` is `quiver <version>`.

### Format features

Parquet format version 2.6, data pages V2 with CRC checksums, Zstandard compression, statistics
on every column, a page index (column index and offset index), and `sorting_columns` declared in
every row group (the dimensions, ascending, nulls last). A row group holds at most 2^20 rows and
at most 2^23 values (`2^23 / labels` rows), and a page at most 20,000 rows (Arrow's default), so
a reader that uses the page index can skip most of a column chunk. In a test that corrupted the
pages a filter excludes, DuckDB 2.0.1 and polars 2.2.0 still answered, so they skipped them;
pyarrow 27.0.0 failed, so it prunes row groups only. `ParquetFile::read` does not use the page
index either.

Row groups are pruned on the first dimension: the file is sorted by it, so each group holds a
narrow range of it and the full range of the inner ones. Put the dimension you filter on most
first. In a file of scenario x stage x block, DuckDB scanned 1 of 2 row groups for a filter on
`scenario` and both for a filter on `stage`.

### Many labels

Every label is a column, and Parquet's footer names every column of every row group. Measured on
files written by `ParquetFile` (labels with a unit and a 20-character description, 240 rows up to
20,000 labels and 24 rows above):

| Labels | Footer | pyarrow opens in | DuckDB reads one column in |
|--------|--------|------------------|----------------------------|
| 5,000 | 3.2 MB | under 60 ms | under 60 ms |
| 20,000 | 12.7 MB | 194 ms | 213 ms |
| 100,000 | 63.6 MB | 1.0 s | 0.95 s |

That is about 635 bytes per label, plus about 120 bytes per label for each further row group
(measured at 2,000 labels and 3 groups), and a row group holds only `2^23 / labels` rows. So the
layout is comfortable up to about 5,000 labels, workable to about 20,000 in a file of a few row
groups, and a poor fit beyond that: a large file of 100,000 labels was not written, and by the
per-group figure its footer would be around a fifth of its values. `select *` is slow well before
that (DuckDB: 4 s at 20,000 labels, 33 s at 100,000).

The dimension columns are `DELTA_BINARY_PACKED`; the label columns are `PLAIN`. Measured with
pyarrow 27.0.0 (the same Arrow C++ release Quiver links) on 1,000,000 rows of 8 label columns
(64 MB of doubles), Zstandard in all cases:

| Values | `PLAIN` | `BYTE_STREAM_SPLIT` | dictionary |
|--------|---------|---------------------|------------|
| smooth, full precision | 31.8 MB | 27.8 MB | 35.2 MB |
| noise, full precision | 60.2 MB | 55.6 MB | 62.2 MB |
| rounded to 2 decimals | 14.8 MB | 25.4 MB | 9.7 MB |
| clipped (many zeros and repeated bounds) | 23.1 MB | 29.0 MB | 24.5 MB |
| 90% nulls | 7.3 MB | 6.9 MB | 8.6 MB |

`BYTE_STREAM_SPLIT` is 4% to 13% smaller on full-precision values and 26% to 72% larger on
values that repeat; a dictionary is the reverse, and 1.4 to 1.8 times slower to write. `PLAIN` is
the one choice that is never far from the best. For three dimension columns of 357,120 rows,
`DELTA_BINARY_PACKED` took 12 kB, a dictionary 329 kB and `PLAIN` 977 kB.

Measured through `ParquetFile` itself (Release build, MSVC, Windows, one machine), with
357,120 rows of 20 labels (56 MB of doubles) under two time dimensions:

| Values | File size | Share of the raw doubles |
|--------|-----------|--------------------------|
| smooth, full precision | 29.6 MB | 53% |
| noise, full precision | 52.8 MB | 94% |
| rounded to 2 decimals | 13.0 MB | 23% |
| clipped (many zeros and repeated bounds) | 20.3 MB | 36% |
| 90% nulls | 6.4 MB | 11% |

Writing took 86 to 134 MB of values per second, generating the data included, and reading every
cell back in order 270 to 420 MB/s. Ten times the rows (561 MB of values)
were written and read back with a peak working set of 82 MB; the same payload as 35,712 rows of
2,000 labels peaked at 176 MB. With a single label the cost per row dominates: about 2 million
rows per second written and 3 million read. A Debug build writes about 5 MB/s at 20 labels,
because Arrow is unoptimized there too, and far less on wide files (0.65 MB/s at 20,000 labels);
no Release build was timed above 2,000 labels.

`read` verifies page checksums. Decoding with verification on, measured with pyarrow 27.0.0 on
one thread, took 22% longer on incompressible doubles (94 ms against 77 ms for 64 MB) and the
same time on a file that compresses to a tenth.

## Reading a file with other tools

DuckDB:

```sql
SELECT stage, avg(price) FROM 'prices.parquet' WHERE scenario = 2 AND block IS NOT NULL GROUP BY stage;
SELECT decode(key), decode(value) FROM parquet_kv_metadata('prices.parquet') WHERE decode(key) <> 'ARROW:schema';
-- one row per (cell, label) instead of one column per label
UNPIVOT 'prices.parquet' ON COLUMNS(* EXCLUDE (scenario, stage, block)) INTO NAME label VALUE value;
```

The keys and values of `parquet_kv_metadata` are BLOBs: `decode(value)` gives the text, where a
cast to `varchar` escapes it and is no longer JSON. Units and descriptions are not in `DESCRIBE`
or `parquet_schema`; in DuckDB they are in the `quiver` key only.

pyarrow:

```python
import pyarrow.parquet as pq

schema = pq.read_schema("prices.parquet")
schema.field("price").metadata      # {b'role': b'value', b'unit': b'$/MWh'}
schema.metadata[b"description"]     # the file description
table = pq.read_table("prices.parquet")
```

polars:

```python
import polars as pl

pl.read_parquet("prices.parquet")
```

Parquet2.jl 0.2.37 does not read these files: it has no `DELTA_BINARY_PACKED` decoder.

## C++ API

```cpp
#include <quiver/parquet/parquet_file.h>

using namespace quiver;
using namespace std::chrono;

ParquetMetadata metadata;
metadata.description = "Spot prices by scenario";
metadata.dimensions = {
    {"scenario", 2, "Inflow scenario", {}},
    {"stage", 14, "", TimeFrequency::Monthly},
    {"block", 744, "", TimeFrequency::Hourly},
};
metadata.labels = {{"load", "MW", "System load"}, {"price", "$/MWh", ""}};
metadata.initial_datetime = sys_days{2023y / December / 15} + hours{6};

{
    auto file = ParquetFile::open_file("prices", 'w', metadata);  // writes prices.parquet
    file.write({950.0, 41.5}, {{"scenario", 1}, {"stage", 1}, {"block", 1}});
    file.write({940.0, 39.0}, {{"scenario", 1}, {"stage", 1}, {"block", 3}});  // block 2 stays null
}  // closing completes the file: every cell not written is null

auto file = ParquetFile::open_file("prices", 'r');
std::vector<double> row = file.read({{"scenario", 1}, {"stage", 1}, {"block", 3}});  // {940.0, 39.0}
const ParquetMetadata& read_back = file.get_metadata();
```

- **Paths** are extensionless, as for binary files: `open_file("prices", ...)` opens
  `prices.parquet`. The path is UTF-8.
- **Modes**: `'w'` creates or truncates the file and requires metadata; `'r'` reads the metadata
  from the footer. There is no append and no reopening for writing.
- **`dims`** names every dimension with a 1-based index, time dimensions included.
- **Writes come in increasing cell order** (first dimension outermost). Cells that are skipped
  become nulls; writing a cell at or before the last one written is an error. The writer keeps one
  row group in memory, so a file can be larger than memory.
- **Reads are random access.** A read decodes the row group that holds the cell and keeps it, so
  reads in file order decode each row group once.
- **`open_file(path, 'r')` accepts only files `ParquetFile` wrote** (it checks `created_by`, the
  `quiver` key, and that the columns, their types and the row groups are the ones that key
  describes) and refuses any other file, including one still being written.
- **A file is complete only when closed.** Until then, and if the process dies first, the
  `.parquet` on disk is not a valid Parquet file (it can be 4 bytes long). Nothing stops a second
  writer from opening the same path and truncating it under the first.
- **Metadata rules**: names are not empty and are unique across dimensions and labels ignoring
  ASCII case (they are column names, and DuckDB matches columns case-insensitively); sizes are
  positive and their product fits a 64-bit integer; at least one label; an initial datetime when
  a dimension has a frequency; all text is UTF-8.
