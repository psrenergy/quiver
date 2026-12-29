"""Check, with pyarrow and DuckDB, that the binary files Quiver writes are the Parquet files it means them to be.

    uv run --with pyarrow --with duckdb python tests/fixtures/check_parquet.py [path/to/quiver_cli]

Quiver writes the files through Arrow's Parquet writer, but its own reader takes the record offsets from the
footer and reads raw doubles. It never decodes a dimension column, the label column or a page header, so the
C++ suites pass whatever those bytes are. Here quiver_cli writes the files and two readers read them back:
pyarrow (the same Parquet library, through Python) every column, the row groups, the statistics and the
footer key; DuckDB (its own Parquet reader) every row through SQL. Both then filter on the value column, which finds a cell rewritten after its first write only
if the file carries no stale statistics for it. CI runs this after the C++ build (.github/workflows/ci.yml).
"""

import math
import os
import subprocess
import sys
import tempfile
import tomllib
from pathlib import Path

import duckdb
import pyarrow as pa
import pyarrow.parquet as pq

ROOT = Path(__file__).resolve().parents[2]
BUILT_CLI = ROOT / "build" / "bin" / ("quiver_cli.exe" if os.name == "nt" else "quiver_cli")
CLI = sys.argv[1] if len(sys.argv) > 1 else BUILT_CLI

# name: rows, cols, labels
GEOMETRIES = {
    # A row group is max(floor, 2^20 / labels) cells, floor = clamp(2^23 / labels, 1, 256): two of 1,024
    # cells and a last one of 102.
    "groups": (50, 43, 1024),
    # Many labels and few cells: 256 cells would be a group, so the 12 there are make one of 72,012 rows.
    "far": (3, 4, 6001),
    # One cell, far below the 256-cell floor.
    "single": (1, 1, 3),
}

# Writes every cell but those with cell % 3 == 1, last cell first, then writes the last cell again: -k for
# label k, the file's only negative values.
LUA = """
local function fill(name, rows, cols, n)
    local labels = {}
    for k = 1, n do labels[k] = "agent_" .. k end
    local f = db:open_file(name, "w", quiver.metadata{ initial_datetime = "2025-01-01T00:00:00", unit = "MW",
        labels = labels, dimensions = { "row", "col" }, dimension_sizes = { rows, cols } })
    local record = {}
    for cell = rows * cols - 1, 0, -1 do
        if cell % 3 ~= 1 then
            for k = 1, n do record[k] = cell * 10000 + k + 0.5 end
            f:write(record, { row = cell // cols + 1, col = cell % cols + 1 })
        end
    end
    for k = 1, n do record[k] = -k end
    f:write(record, { row = rows, col = cols })
    f:close()
end
""" + "".join(f'fill("{name}", {rows}, {cols}, {n})\n' for name, (rows, cols, n) in GEOMETRIES.items())


def check(path, rows, cols, n):
    cells = range(rows * cols)
    labels = [f"agent_{k}" for k in range(1, n + 1)]
    table = pq.read_table(path)
    assert table.schema.remove_metadata() == pa.schema(
        [
            pa.field("row", pa.int32(), nullable=False),
            pa.field("col", pa.int32(), nullable=False),
            pa.field("label", pa.string(), nullable=False),
            pa.field("value", pa.float64(), nullable=False),
        ]
    ), table.schema
    row = [cell // cols + 1 for cell in cells for _ in labels]
    col = [cell % cols + 1 for cell in cells for _ in labels]
    assert table["row"].to_pylist() == row
    assert table["col"].to_pylist() == col
    assert table["label"].to_pylist() == labels * len(cells)
    values = table["value"].to_pylist()
    assert len(values) == len(row)
    last = len(cells) - 1
    for i, value in enumerate(values):
        cell, k = divmod(i, n)
        if cell == last:
            assert value == -(k + 1), (path.name, i, value)
        else:
            assert math.isnan(value) if cell % 3 == 1 else value == cell * 10000 + k + 1.5, (path.name, i, value)
    patched = [(rows, cols, label, -float(k)) for k, label in enumerate(labels, 1)]
    negative = pq.read_table(path, filters=[("value", "<", 0)])
    found = zip(*(negative[c].to_pylist() for c in negative.column_names))
    assert sorted(found, key=lambda r: -r[3]) == patched
    check_duckdb(path, rows, cols, n, patched)

    metadata = pq.ParquetFile(path).metadata
    assert metadata.created_by.startswith("quiver "), metadata.created_by
    toml = tomllib.loads(metadata.metadata[b"quiver"].decode())
    assert toml["labels"] == labels and toml["dimension_sizes"] == [rows, cols], toml
    cells_per_group = min(len(cells), max(min(256, max(1, 2**23 // n)), 2**20 // n))
    assert metadata.num_row_groups == math.ceil(len(cells) / cells_per_group), metadata.num_row_groups
    first = 0
    for g in range(metadata.num_row_groups):
        group = metadata.row_group(g)
        for c, expected in enumerate((row, col)):
            chunk = group.column(c)
            in_group = expected[first : first + group.num_rows]
            statistics = chunk.statistics
            assert chunk.compression == "ZSTD" and "RLE_DICTIONARY" in chunk.encodings, chunk
            assert (statistics.min, statistics.max, statistics.null_count) == (min(in_group), max(in_group), 0), chunk
        label = group.column(2)
        assert label.compression == "ZSTD" and "RLE_DICTIONARY" in label.encodings, label
        value = group.column(3)
        assert value.compression == "UNCOMPRESSED" and set(value.encodings) <= {"PLAIN", "RLE"}, value
        assert not value.has_dictionary_page and (value.statistics is None or not value.statistics.has_min_max), value
        first += group.num_rows
    assert first == len(row)


def check_duckdb(path, rows, cols, n, patched):
    scan = f"read_parquet('{path.as_posix()}')"
    types = [(name, kind) for name, kind, *_ in duckdb.sql(f"describe select * from {scan}").fetchall()]
    assert types == [("row", "INTEGER"), ("col", "INTEGER"), ("label", "VARCHAR"), ("value", "DOUBLE")], types
    # Every row is checked against the value its own row, col and label imply, so row order does not matter.
    counts = duckdb.sql(f"""
        with t as (select *, ("row" - 1) * {cols} + col - 1 as cell, substr(label, 7)::bigint as k from {scan})
        select count(*), count(distinct ("row", col, label)),
            count(*) filter (where "row" not between 1 and {rows} or col not between 1 and {cols}
                or k not between 1 and {n} or label != 'agent_' || k),
            count(*) filter (where not case when cell = {rows * cols - 1} then value = -k
                when cell % 3 = 1 then isnan(value) else value = (cell * 10000 + k)::double + 0.5 end),
            count(nullif(value, 'nan'::double))
        from t""").fetchall()
    count = rows * cols * n
    nulls = sum(cell % 3 == 1 for cell in range(rows * cols - 1)) * n
    # rows, distinct (row, col, label), out of range, wrong value, not null under the documented nullif
    assert counts == [(count, count, 0, 0, count - nulls)], (path.name, counts)
    negative = f'select "row", col, label, value from {scan} where value < 0 order by value desc'
    assert duckdb.sql(negative).fetchall() == patched
    footer = f"select count(*) from parquet_kv_metadata('{path.as_posix()}') where key = 'quiver'"
    assert duckdb.sql(footer).fetchall() == [(1,)]


with tempfile.TemporaryDirectory() as directory:
    directory = Path(directory)
    (directory / "write.lua").write_text(LUA, encoding="utf-8")
    schema = ROOT / "tests" / "schemas" / "valid" / "basic.sql"
    subprocess.run([CLI, "--schema", schema, directory / "check.db", directory / "write.lua"], check=True)
    for name, geometry in GEOMETRIES.items():
        check(directory / f"{name}.parquet", *geometry)
        print(f"ok {name}: {geometry[0]} x {geometry[1]} cells, {geometry[2]} labels")
