# Binary Files

A binary file stores a dense N-dimensional array of 64-bit floats: one record of values per cell
of a grid of dimensions, with one value per label (agent) in each record. `Quiver` writes each
binary file as a single [Parquet](https://parquet.apache.org/) file, so it can be opened directly
by DuckDB, pyarrow, polars, pandas, Spark, DataFusion or Parquet2.jl, without `Quiver`.

Every `Quiver` function takes the path **without** its extension: `open_file("results/inflow", ...)`
reads or writes `results/inflow.parquet`.

## Schema

Consider a file with the dimensions `stage` (size 3) and `scenario` (size 2) and the labels
`plant_a` and `plant_b`. It holds one row per cell and label, 3 × 2 × 2 = 12 rows:

| stage | scenario | label   | value |
|-------|----------|---------|-------|
| 1     | 1        | plant_a | 1.5   |
| 1     | 1        | plant_b | 2.5   |
| 1     | 2        | plant_a | NaN   |
| 1     | 2        | plant_b | NaN   |
| ...   | ...      | ...     | ...   |

- One `INT32` column per dimension, named after the dimension. Values are 1-based, exactly the
  values passed to `read` and `write`.
- `label`: a string column with the label of the value.
- `value`: a `DOUBLE` column.

No column is nullable. A value that was never written is `NaN`, and `NaN` is how a binary file
represents a missing value.

Because the dimensions are columns of the file:

- A dimension cannot be named `label` or `value`.
- Dimension names must be unique ignoring upper and lower case (`Stage` and `stage` cannot both
  be dimensions).
- A dimension name cannot be empty.
- A file has at most 253 dimensions.

## Reading a file with other tools

### DuckDB

```sql
SELECT stage, scenario, label, nullif(value, 'nan'::double) AS value
FROM 'results/inflow.parquet';
```

`nullif(value, 'nan'::double)` turns the `NaN` of a missing value into a SQL `NULL`, so that
aggregates such as `avg` and `count` skip it. To get one column per label:

```sql
PIVOT (
    SELECT stage, scenario, label, nullif(value, 'nan'::double) AS value
    FROM 'results/inflow.parquet'
) ON label USING first(value)
ORDER BY stage, scenario;
```

### pyarrow

```python
import pyarrow.compute as pc
import pyarrow.parquet as pq

table = pq.read_table("results/inflow.parquet")
value = pc.if_else(pc.is_nan(table["value"]), None, table["value"])
table = table.set_column(table.schema.get_field_index("value"), "value", value)
```

### polars

```python
import polars as pl

df = pl.read_parquet("results/inflow.parquet").with_columns(pl.col("value").fill_nan(None))
```

`pl.scan_parquet` works the same way and reads only the row groups a filter on a dimension needs.

### pandas

```python
import pandas as pd

df = pd.read_parquet("results/inflow.parquet")
```

pandas already treats `NaN` as missing.

## Metadata

The metadata of the file (dimensions and their sizes, time dimensions and their frequencies,
initial datetime, unit and labels) is stored inside the Parquet file, in the key-value metadata
of its footer, under the key `quiver`. Its value is a TOML document:

```toml
dimension_sizes = [ 3, 2 ]
dimensions = [ 'stage', 'scenario' ]
frequencies = [ 'monthly' ]
initial_datetime = '2025-01-01T00:00:00'
labels = [ 'plant_a', 'plant_b' ]
time_dimensions = [ 'stage' ]
unit = 'm3/s'
version = '2'
```

In DuckDB:

```sql
SELECT decode(value) FROM parquet_kv_metadata('results/inflow.parquet') WHERE key = 'quiver';
```

In pyarrow:

```python
import tomllib
import pyarrow.parquet as pq

metadata = tomllib.loads(pq.read_metadata("results/inflow.parquet").metadata[b"quiver"].decode())
```

There is no metadata file next to the `.parquet`. A `.toml` file exists only next to a CSV:
`bin_to_csv("results/inflow")` writes `results/inflow.csv` and `results/inflow.toml`, and
`csv_to_bin("results/inflow")` reads those two files and writes `results/inflow.parquet`.

## What must not be done

!!! warning
    Do not save a binary file again with another tool. Read it with any tool you like, but write
    it only with `Quiver`.

`Quiver` updates values in place, at fixed positions inside the file, so it only opens a file
that has exactly the layout it writes. A file that pyarrow, polars, DuckDB or any other tool
wrote — even one that was read from a `Quiver` file and saved back with the same columns and the
same metadata — is compressed and encoded differently, and `open_file` rejects it:

```
Cannot open_file: 'results/inflow.parquet' is not a Quiver binary file: the value chunk of row group 1 is not PLAIN and uncompressed
```

To change the data with another tool, write the result to a CSV in the format `bin_to_csv`
produces and convert it with `csv_to_bin`, or write it through `Quiver`'s own `write`.

Also:

- Do not edit the `quiver` metadata by hand. It must describe the rows of the file exactly.
- Files written by `Quiver` versions before 0.14.0 (`.qvr` with a `.toml` next to it) cannot be
  opened and 0.14.0 cannot convert them. Generate them again. The one exception is a file that the
  old version already exported with `bin_to_csv`: change `version` to `"2"` in its `.toml` and run
  `csv_to_bin` on the `.csv` + `.toml` pair.
- A file that does not exist fails with `File not found: results/inflow.parquet`.
