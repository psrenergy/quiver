# Parquet Files

`quiver::ParquetFile` writes and reads a multidimensional table of doubles as one ordinary
[Apache Parquet](https://parquet.apache.org/) file. The file describes itself: its column names,
units, descriptions and layout are all in the file, so DuckDB, pyarrow, polars or an agent that is
handed only the `.parquet` can use it with no Quiver code.

It is a separate file type from the `.qvr` binary files (`BinaryFile`), and for now it exists in
C++ only: no C API, no bindings, no expressions, and no converter to or from `.qvr`.

## What the file looks like

One row per cell. The columns are the dimensions, in order, followed by one column per label,
except that all the time dimensions of a file share one column, `datetime`, which stands where the
first of them is declared. Rows are in dimension order, the first dimension outermost.

| Column | Parquet type | Content |
|--------|--------------|---------|
| a dimension without a frequency | `INT32`, required | the 1-based index |
| `datetime` (only if the file has a time dimension) | `INT64` `TIMESTAMP(isAdjustedToUTC=false, MICROS)`, required | the start of the row's innermost period |
| a label | `DOUBLE`, optional | the value; null if it was never written |

A cell is one combination of the dimension values, and a label is one value column (one series).
Column names are the names as given, so a name with a space or a dot needs quoting in SQL.
`datetime` is reserved: no dimension or label can have that name, in any letter case.

A file with dimensions `scenario` (2), `stage` (monthly, 14) and `block` (hourly, 744), labels
`load`, `price` and `spill`, and an initial datetime of 2023-12-15 06:00 has 20,544 rows (not
2 x 14 x 744 = 20,832: the 14 months hold 10,272 hours) and starts like this:

```text
scenario  datetime             load   price  spill
1         2023-12-01 00:00:00  ...
1         2023-12-01 01:00:00  ...
```

### Time dimensions

A dimension declared with a frequency (`yearly`, `monthly`, `weekly`, `daily`, `hourly`) is a time
dimension, and the file has one initial datetime. Quiver computes the timestamps with the same
calendar rules as binary files:

- A time dimension nests inside the time dimension before it. Frequencies must go from the lowest
  to the highest, without repeats, and `weekly` can only be the outermost. An inner dimension's
  size must fit its parent's period: 12 months in a year, 28 to 31 days in a month, 672 to 744
  hours in a month, and so on.
- **The time dimensions are one column.** `datetime` holds the start of the row's period of the
  innermost time dimension, a period that lasts one unit of that dimension's frequency: in the
  example above, the first instant of the hour. The period of an outer yearly, monthly, daily or
  hourly dimension is `date_trunc` of it (`date_trunc('month', datetime)` is the stage), for
  grouping and filtering; a weekly one is below. The `quiver` footer key still lists every time
  dimension with its size and frequency, and names the column (`"time_column": "datetime"`, and
  `"column": "datetime"` on each of them).
- Years and months are calendar periods: period 1 of the outermost dimension is the year or month
  that holds the initial datetime, so it starts at January 1 or at the 1st, not at the initial
  datetime. A week is seven days counted from the day of the initial datetime, not a calendar
  week, so `date_trunc('week', ...)` does not give it: the week of a row is
  `floor(date_diff('day', <date of the initial datetime>, datetime::date) / 7) + 1`.
- An inner index is a calendar position inside its parent's period (day of the month, hour of the
  month). The initial datetime only anchors the calendar: the cells of the first period that fall
  before it are ordinary cells. It must be a whole second in the years 1678 to 2261, and the
  outermost time dimension must end by the year 2261 too (the years a nanosecond clock holds).
- **A calendar cell that does not exist is not a row.** With 31 days declared in every month,
  February still has 28 or 29 rows per combination of the other dimensions, so the row count is
  the number of cells that exist, not the product of the sizes, and `datetime` is never null.
  `write` and `read` refuse a cell that does not exist (`{"stage", 3}, {"block", 697}` in the
  example: February 2024 has 696 hours).
- **Sort order.** Rows follow the declared dimension order. When the time dimensions are declared
  next to each other, that is also the order of the dimension columns, and every row group
  declares them all in `sorting_columns`. When a dimension without a frequency is declared between
  two time dimensions (`stage`, `scenario`, `block`), `datetime` restarts for each of its values,
  so only the columns before `datetime` are declared as sorted. Such a file is not sorted by
  `datetime`, and its `layout` text says so.

Timestamps have no time zone: they are the wall-clock instants the caller's calendar describes.
That calendar has no daylight-saving shifts (every day has 24 hours), so a reader should not
localize them.
The file does not say whether a value is a mean over its period, a sum or an instantaneous
reading; put that in the label's description.

### Nulls

A value that was never written is a real Parquet null. In the C++ API values are doubles, so NaN
written becomes null in the file and null reads back as NaN. The file never holds a NaN.

### Metadata a generic reader sees

- **Column names** are the dimension and label names.
- **Field metadata** on every column, stored in the Arrow schema (`ARROW:schema`), which pyarrow
  shows as `schema.field("load").metadata`: `role` (`dimension`, `time` or `value`), and when set
  `unit` and `description`. `datetime` has `role` `time`, the `frequency` of the innermost time
  dimension, and a generated `description` that names the time dimensions it combines, with their
  frequencies and the author's descriptions.
- **Footer key-values**, readable from any tool (`parquet_kv_metadata` in DuckDB):
  - `description`: the file's free-text description, when one was given.
  - `layout`: a paragraph in English that explains the layout above: cells, labels, how the time
    dimensions listed in the `quiver` key are combined in `datetime`, `date_trunc` for the outer
    periods and the formula for a week, the initial datetime, why the row count is not a product,
    the sort order, nulls, and the DuckDB query that prints the `quiver` key. It is written for
    the file it is in: a file with no time dimension has no sentence about `datetime`, and a file
    that is not sorted by `datetime` has one that says so.
  - `quiver`: a JSON document with everything `ParquetFile` needs to reopen the file and
    everything the field metadata says, for tools that do not decode the Arrow schema:

    ```json
    {
      "format": "quiver parquet file",
      "version": 1,
      "description": "Nested: monthly stages with hourly blocks",
      "initial_datetime": "2023-12-15T06:00:00",
      "time_column": "datetime",
      "dimensions": [
        { "name": "scenario", "size": 2, "column": "scenario" },
        { "name": "stage", "size": 14, "column": "datetime", "frequency": "monthly", "description": "Monthly stage" },
        { "name": "block", "size": 744, "column": "datetime", "frequency": "hourly" }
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
every row group (the dimension columns the rows are sorted by, ascending, nulls last; see "Sort
order" above). A row group holds at most 2^20 rows and
at most 2^23 values (`2^23 / labels` rows), and a page at most 20,000 rows (Arrow's default), so
a reader that uses the page index can skip most of a column chunk. In a test that corrupted the
pages a filter excludes, DuckDB 2.0.1 and polars 2.2.0 still answered, so they skipped them;
pyarrow 27.0.0 failed, so it prunes row groups only. `ParquetFile::read` does not use the page
index either. That test and the row-group count below were run on files with one timestamp column
per time dimension, the layout before `datetime`, and were not repeated.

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
the one choice that is never far from the best. For the two dimension columns (`scenario` and
`datetime`) of 350,400 rows, `DELTA_BINARY_PACKED` took 6 kB, a dictionary 327 kB and `PLAIN`
973 kB.

Measured through `ParquetFile` itself (Release build, MSVC, Windows, one machine), with
350,400 rows of 20 labels (56 MB of doubles): 40 scenarios of the 8,760 hours of 2025, declared as
12 monthly stages of 744 hourly blocks:

| Values | File size | Share of the raw doubles |
|--------|-----------|--------------------------|
| smooth, full precision | 29.2 MB | 52% |
| noise, full precision | 52.7 MB | 94% |
| rounded to 2 decimals | 12.9 MB | 23% |
| clipped (many zeros and repeated bounds) | 20.3 MB | 36% |
| 90% nulls | 6.4 MB | 11% |

Writing took 46 to 174 MB of values per second, generating the data included, and reading every
cell back in order 132 to 449 MB/s, over three runs on a machine that was doing other work: the
spread between runs was as wide as between kinds of values, and the layout with one timestamp
column per time dimension, timed alongside, was in the same range. Ten times the rows (561 MB of
values) were written and read back with a peak working set of 82 MB; the same payload as 35,040
rows of 2,000 labels peaked at 179 MB. With a single label the cost per row dominates: 1.8 to 3.1
million rows per second written and 2.1 to 3.9 million read (the previous layout, which computed
the calendar for every row: 1.1 to 1.6 million written). A Debug build writes about 5 MB/s at 20
labels, because Arrow is unoptimized there too, and far less on wide files (0.65 MB/s at 20,000
labels); those two Debug figures are from the previous layout and were not repeated, and no
Release build was timed above 2,000 labels.

Opening a file computes the calendar once: a table with 8 bytes (to read) or 16 bytes (to write)
for every combination of the time indices (14 x 744 in the example), which is what makes the row
of a cell a calculation and not a search. A file may have at most 2^27 such combinations; a
calendar inside the years 1678 to 2261 has at most about 5 million.

`read` verifies page checksums. Decoding with verification on, measured with pyarrow 27.0.0 on
one thread, took 22% longer on incompressible doubles (94 ms against 77 ms for 64 MB) and the
same time on a file that compresses to a tenth.

## Reading a file with other tools

DuckDB:

```sql
SELECT date_trunc('month', datetime) AS stage, avg(price) FROM 'prices.parquet' WHERE scenario = 2 GROUP BY stage;
SELECT decode(key), decode(value) FROM parquet_kv_metadata('prices.parquet') WHERE decode(key) <> 'ARROW:schema';
-- one row per (cell, label) instead of one column per label
UNPIVOT 'prices.parquet' ON COLUMNS(* EXCLUDE (scenario, datetime)) INTO NAME label VALUE value;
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
- **`dims`** names every dimension with a 1-based index, time dimensions included: the API
  addresses a cell by its indices, whatever the file's columns are.
- **Writes come in increasing cell order** (first dimension outermost). Cells that are skipped
  become rows of nulls; writing a cell at or before the last one written is an error. The writer keeps one
  row group in memory, so a file can be larger than memory.
- **Reads are random access.** A read decodes the row group that holds the cell and keeps it, so
  reads in file order decode each row group once.
- **`open_file(path, 'r')` accepts only files `ParquetFile` wrote** (it checks `created_by`, the
  `quiver` key, and that the columns, their types, the row count and the row groups are the ones
  that key describes) and refuses any other file, including one still being written.
- **A file is complete only when closed.** Until then, and if the process dies first, the
  `.parquet` on disk is not a valid Parquet file (it can be 4 bytes long). Nothing stops a second
  writer from opening the same path and truncating it under the first.
- **Metadata rules**: names are not empty, are not `datetime`, and are unique across dimensions
  and labels, all ignoring ASCII case (they are column names, and DuckDB matches columns
  case-insensitively); sizes are positive and their product fits a 64-bit integer; the sizes of
  the time dimensions multiply to at most 2^27; the outermost time dimension ends by the year
  2261; at least one label; an initial datetime when a dimension has a frequency; all text is
  UTF-8.
