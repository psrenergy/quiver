"""Rebuild the foreign Parquet fixtures: files pyarrow wrote, which must not open as Quiver binary files.

    uv run --with pyarrow python tests/fixtures/generate_parquet.py

Each holds the rows of a 3 x 2 Quiver file of two labels. What differs is what
BinaryTempFileFixture.ForeignParquetFileIsRejected expects each to be rejected for.
"""

from pathlib import Path

import pyarrow as pa
import pyarrow.parquet as pq

ROOT = Path(__file__).parent
LABELS = ("val1", "val2")
QUIVER = {
    "quiver": """version = "2"
dimensions = [ "row", "col" ]
dimension_sizes = [ 3, 2 ]
time_dimensions = []
frequencies = []
initial_datetime = "2025-01-01T00:00:00"
unit = "MW"
labels = [ "val1", "val2" ]
"""
}


def table(dimensions, metadata):
    cells = [(row, col) for row in (1, 2, 3) for col in (1, 2)]
    schema = pa.schema(
        [pa.field(name, pa.int32(), nullable=False) for name in dimensions]
        + [pa.field("label", pa.string(), nullable=False), pa.field("value", pa.float64(), nullable=False)],
        metadata=metadata,
    )
    return pa.table(
        [
            [row for row, _ in cells for _ in LABELS],
            [col for _, col in cells for _ in LABELS],
            [label for _ in cells for label in LABELS],
            [float(i) for i in range(len(cells) * len(LABELS))],
        ],
        schema=schema,
    )


# No "quiver" key.
pq.write_table(table(("row", "col"), None), ROOT / "parquet_foreign.parquet")
# A Quiver file read and written back with pyarrow's defaults: the key survives, the layout does not.
pq.write_table(table(("row", "col"), QUIVER), ROOT / "parquet_resaved.parquet")
# The value column uncompressed and PLAIN, but with min/max statistics.
pq.write_table(
    table(("row", "col"), QUIVER),
    ROOT / "parquet_resaved_statistics.parquet",
    compression="NONE",
    use_dictionary=False,
    write_statistics=True,
)
# The key over columns it does not describe.
pq.write_table(table(("stage", "block"), QUIVER), ROOT / "parquet_resaved_other_columns.parquet")
# The value column as Quiver lays it out but for its pages: each record a data page of its own.
RAW = dict(compression="NONE", use_dictionary=False, write_statistics=False, data_page_version="1.0")
pq.write_table(
    table(("row", "col"), QUIVER),
    ROOT / "parquet_resaved_pages.parquet",
    data_page_size=1,
    write_batch_size=len(LABELS),
    **RAW,
)
# The whole layout of a Quiver file, one page per chunk included. Only the writer's name tells it apart.
pq.write_table(table(("row", "col"), QUIVER), ROOT / "parquet_resaved_layout.parquet", **RAW)
