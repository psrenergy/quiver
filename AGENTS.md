# Project: Quiver

SQLite wrapper library with C++ core, C API for FFI, and language bindings (Julia, Dart, Python, JS/Bun, plus embedded Lua).

## Repo Map

This repo uses **nested AGENTS.md files**: this root file holds everything cross-cutting; each
area's internals live in the AGENTS.md next to it (loaded automatically when working there).

```
include/quiver/ + src/    # C++ core, Sandbox, binary + expression subsystems -> src/AGENTS.md
src/xlsx/                # Internal XLSX reader, Lua-only (OpenXLSX)
src/json/                # Internal JSON reader, Lua-only (nlohmann/json)
include/quiver/c/ + src/c/ # C API for FFI                                       -> src/c/AGENTS.md
bindings/julia/           # Quiver.jl (canonical; published repo is a mirror)    -> bindings/julia/AGENTS.md
bindings/dart/            # quiverdb on pub (ffigen + native-assets hook)        -> bindings/dart/AGENTS.md
bindings/python/          # quiverdb on PyPI (CFFI ABI-mode)                     -> bindings/python/AGENTS.md
bindings/js/              # quiverdb on npm (Bun FFI, hand-written loader)       -> bindings/js/AGENTS.md
tests/                    # C++/C API suites + shared SQL schemas                -> tests/AGENTS.md
.github/                  # CI + release/publish workflows, composite actions    -> .github/AGENTS.md
scripts/                  # build-all/test-all/clean-all.bat, format.bat, tidy.bat,
                          # generator.bat (runs all three FFI generators),
                          # assert_version.py (check + bump), validate_wheel*.py + test-wheel-install.bat,
                          # ci/{dispatch_workflow.sh, native_s3.sh}, julia/generate_artifacts.jl
cmake/                    # CompilerOptions.cmake, Dependencies.cmake, Platform.cmake
docs/                     # User-facing docs: introduction, rules, attributes, migrations, time_series,
                          # binary_files
assets/                   # logo.svg
```

Top-level configs: `CMakePresets.json`, `.clang-format`, `.clang-tidy`, `.clangd`,
`.gitattributes`, `.pre-commit-config.yaml`, `codecov.yml`.

## Principles

- **Human-Centric**: Codebase optimized for human readability, not machine parsing
- **Status**: WIP project - breaking changes acceptable, no backwards compatibility required
- **ABI Stability**: Use Pimpl only when hiding private dependencies; plain value types use Rule of Zero
- **Target Standard**: C++20 - use modern language features where they simplify logic
- **Philosophy**: Clean code over defensive code (assume callers obey contracts, avoid excessive null checks). Simple solutions over complex abstractions. Delete unused code, do not deprecate.
- **Intelligence**: Logic resides in C++ layer. Bindings/wrappers remain thin.
- **Error Messages**: All error messages are defined in the C++/C API layer. Bindings retrieve and surface them — they never craft their own. The only exception is pre-FFI type-marshalling errors (e.g., Python/Dart rejecting an unsupported value type before the FFI call), which the C API cannot diagnose because the value never reaches it; those messages are crafted locally and should name the offending column and type.
- **Homogeneity**: Binding interfaces must be consistent and intuitive. API surface should feel uniform across wrappers.
- **Ownership**: RAII used strictly. Ownership of pointers/resources must be explicit and unambiguous.
- **Constraint**: Be critical. If code is already optimal, state that clearly. Do not invent useless suggestions just to provide output.
- All public C++ methods should be bound to C API, then to Julia/Dart/Python/JS/Lua (exception: the binary/expression subsystems are exposed only in Julia and Lua by decision — not Dart/Python/JS)
- All *.sql test schemas in `tests/schemas/`, bindings reference from there
- **Self-Updating**: Keep the AGENTS.md nearest to your change up to date (root + `src/`, `src/c/`, `bindings/{julia,dart,python,js}/`, `tests/`, `.github/`)
- **Changelog**: user-visible changes get an entry in `CHANGELOG.md` under the current unreleased version section. Prefix a breaking one **BREAKING** and say what a caller must do about it. A `0.x` **minor** bump signals breaking changes, a **patch** bump does not — bump accordingly (all five manifests, see Versioning)

## Design Decisions

Settled questions — don't relitigate without the user; each was decided deliberately:

- **Time-series group data is column-oriented** (`{column: [values]}`) in every binding — the
  canonical cross-binding shape. The C++ core keeps row-shaped `vector<map<string, Value>>`.
- **`DatabaseOptions`** (`read_only`, `console_level`, `log_path`) is exposed as optional parameters on the
  open/factory methods of every binding (`logPath` in Dart/JS). A nonempty `log_path` names the
  log file, enables it even for read-only/in-memory databases, and fails opening on a log error.
  Relative paths start at the database directory (`:memory:` uses CWD). Files are truncated on
  open; spdlog creates parent directories. An unset/empty path keeps the default policy.
  Database and log paths are UTF-8, including on Windows (spdlog uses wide filenames there).
  The C API borrows the path only during the call; bindings must keep its storage alive until return.
- **Schema metadata loads lazily, on first use** (`Impl::require_schema`, `src/database_impl.h`).
  `Database(path, options)` — the only implementation behind `quiver_database_open` and every
  binding's `open()` — opens the file without reading the schema, so eager loading would have to
  live in the constructor, where it would validate a half-migrated database before `migrate_up`
  ran. Loading on first `require_schema` instead makes `open()` usable everywhere (it previously
  yielded a handle whose every metadata/CRUD call threw "no schema loaded") while
  `from_schema`/`from_migrations` keep validating eagerly at construction. `schema` is `mutable`
  so the const readers can trigger it, and `load_schema_metadata` publishes it only after
  validation passes, so a failed lazy load leaves nothing published for the next call (a schema
  published early would never be validated again). A non-quiver database now reports the
  validator's actual reason.
- **The group writers are column-oriented while the group readers are row-oriented** in every
  FFI binding (`read_vector_group_by_id` returns rows in Julia, Dart, Python and JS; Python even
  adds a synthetic 0-based `vector_index`). The only asymmetric reader/writer pair in those bindings, and deliberate for now:
  the columnar shape is the canonical cross-binding one for group *writes* (it is what the C API
  takes), and changing either side is a breaking API change, not a fix.
- **Binary + expression subsystems are exposed in Julia and Lua only.** Dart, Python, and JS
  deliberately do not expose them (no FFI consumer); the tests-at-every-layer rule has this one
  documented exception. Lua binds the C++ classes directly via sol2 (`src/sandbox/binary.cpp` and
  `src/sandbox/expression.cpp`) with method syntax + string aggregation operations; pure-metadata builders live under a `quiver.*`
  namespace while file I/O is db-scoped (see cross-layer table and the sandbox decision below).
  `helper_maps.jl` is a second documented Julia-only exception (see convenience methods below).
- **A binary file is an expression.** In C++, `BinaryFile` and `Expression` (`final`) derive from
  `AbstractExpression` (`include/quiver/expression/abstract_expression.h`), which has one pure
  virtual `node()` and a virtual `get_metadata()`; `save`, `aggregate`, `aggregate_agents`,
  `select_agents` and `rename_agents` are non-virtual members built on `node()`. Copy and move are
  protected, so nothing slices or assigns through a base reference. Every operator and
  `abs`/`sqrt`/`log`/`exp`/`ifelse` takes `const AbstractExpression&` per expression operand, the
  `double` overloads stay (`ifelse` has none in any layer), and `Expression(const
  AbstractExpression&)` is `explicit`. `BinaryFile::node()` returns a fresh path-based
  `ExpressionFile`, never the caller's handle: `save()` opens and closes its inputs, so a node
  holding the caller's handle would close the caller's reader or writer, and would dangle once the
  caller closed it. A file's `get_metadata()` is the one override: its handle's in-memory metadata.
  **Lua**: sol2 checks every operand as `const AbstractExpression&`. The base is registered through
  compile-time traits (`SOL_BASE_CLASSES` for each derived type, `SOL_DERIVED_CLASSES` for the base,
  in `src/sandbox/internal.h`), because the runtime base-classes tag measured +2.3% on 1M
  `f:read` calls; `AbstractExpression` is never a registered usertype. The last candidate of each
  overload set keeps the Pattern 1 operand text and raises the too-many-arguments error, and a file
  takes the six expression methods directly. **Julia**: `abstract type AbstractExpression end` in
  `Quiver.jl`, with `Binary.File <: AbstractExpression` and `Expression <: AbstractExpression`;
  every operation is defined once on it and converts a file through `quiver_expression_from_file`,
  and `get_metadata` is one generic owned by `Binary`. **C API**: no abstract or borrowed expression
  handle, because a `quiver_expression_t*` that is owned or borrowed depending on where it came from
  breaks the ownership rule; `quiver_expression_from_file` (it copies the path) stays the bridge.
  Rejected: making `Expression` the abstract type and renaming the concrete one (operations must
  return a concrete value, Julia's `AbstractArray`/`Array` is the naming model, and every
  `Expression e = a + b;` keeps compiling); a node reusing the caller's open handle (above);
  file-taking variants of every `quiver_expression_*`. An open decision: in Lua, `==` and `<`
  between two files, and `==` between two expressions, are always true (sol2's automatic
  `__eq`/`__lt` over the expression-returning C++ operators); this design leaves that unchanged.
- **A binary file is one Parquet file, written through Apache Arrow's parquet module and patched
  in place by Quiver.** `path` +
  `.parquet` replaced the `.qvr` + `.toml` pair, so DuckDB, pyarrow, polars, pandas, Spark,
  DataFusion and Parquet2.jl read a file directly and nothing has to travel beside it. The layout
  is long: one row per (cell, label), label innermost, with a `required int32` column per dimension
  (1-based, the `dims` values), `label` (string) and `value` (`required double`). The dimension and
  label columns are dictionary-encoded, Zstandard-compressed and written once; each row group's
  `value` chunk is one PLAIN, uncompressed data page with no statistics, so its payload is
  byte-identical to the old `.qvr` records and `write()` overwrites them in place. The metadata
  TOML lives in the footer under the key-value key `quiver` (file version `"2"`; `validate()`
  rejects `"1"`). Public paths stay extensionless and no C API, Julia or Lua signature changed.
  Consequences: the dimension names `label` and `value` are reserved and names must be unique
  ignoring ASCII case (they are column names now, and DuckDB matches columns case-insensitively);
  open-for-read checks the footer and refuses anything `write_skeleton` would not have produced
  (`Cannot open_file: '<path>.parquet' is not a Quiver binary file: <reason>`), which includes a
  Quiver file another tool re-saved; the `.toml` survives only beside the CSV text form
  (`bin_to_csv` writes `.csv` + `.toml`, `csv_to_bin` reads them); old `.qvr` files are not
  readable and there is no converter — regenerate them (the one bridge: a `.csv` + `.toml` pair
  `bin_to_csv` wrote before the upgrade goes through `csv_to_bin` once its `version` is `"2"`). Rejected, with what was measured: `.npy` (not self-describing, and not popular enough for the maintainer);
  HDF5 / NetCDF / libduckdb (dependency weight); a hand-written Parquet writer and footer reader
  (Thrift compact codec, Snappy compressor; it shipped first, and the maintainer rejected owning
  format code in favour of the library); Arrow
  IPC (stock DuckDB cannot read it, and the long layout is 1.75x the raw payload); a wide layout
  with one column per label (a record scatters over `n_labels` buffers: 3-6x slower through mmap,
  500-1500x through streams); statistics on `value` (after an in-place patch DuckDB and pyarrow
  silently return wrong filter results); a nullable `value` (definition levels shift the offsets,
  so NaN is still the null — `nullif(value, 'nan'::double)` in SQL); delta-encoded dimensions or an
  integer label index (Parquet2.jl cannot read `DELTA_BINARY_PACKED`, the names disappear from
  DuckDB, and it saves nothing below ~500 labels); a sidecar next to the `.parquet` (two sources of
  truth). Known costs: the Arrow build (Build System); creating a file encodes every row of the
  dimension and label columns, about 100 MB/s of payload in Release on the development machine
  (5 MB/s in a Debug build, where Arrow is unoptimized too), where the hand-written writer went
  as fast as the disk took the bytes, up to 1 GB/s; Arrow decodes a whole footer before Quiver can
  refuse it, into about 230x its size, so `read_footer` caps Arrow's Thrift list size by the file
  size (a crafted 21 MB file went from 4.8 GB to 34 MB before refusal; the worst case found is
  143 MB for a 199 KB file in a Debug build) and a file has at most 253 dimensions
  (`Cannot open_file: <n> dimensions exceed the 253 a binary file can have`); the label column
  costs under 1% of the values up to about 100,000 labels when the count is a multiple of 8, more
  when it is not, and is not fixed above about 1,000,000 labels. Its indices are one cycle
  (0 to `n_labels` - 1) per cell, and Zstandard (level 3, a 2^27 window, long-distance matching)
  removes every repeat it can reach, where Snappy, used first, looked back 64 KB and left a file of
  more than about 30,000 labels 24% to 39% larger than its values (2,625 MiB for 2,060 MiB of values
  at 2,700 cells x 100,000 labels; 2,075 MiB now). Measured, label chunk against values: 0.2% at
  30,000 labels, 0.6% at 100,000, 4.2% at 1,000,000, 9.1% at 2,000,000. Two things are left. The
  first cycle of each row group has nothing to repeat, and a row group above 32,768 labels holds
  only `2^23 / n_labels` cells (8 at 1,000,000, 4 at 2,000,000). And Parquet bit-packs the indices,
  so the cycle repeats byte for byte only every `8 / gcd(8, n_labels x bits)` cells: every cell for
  a multiple of 8, every 2, 4 or 8 otherwise, 8 for an odd count. So any label count that is not a
  multiple of 8 costs more: 0.4% at 100,008, 1.0% at 100,004, 1.3% at 100,002, 3.0% at 100,001;
  1.1% at 30,001, 9.4% at 300,001, 7.4% at 999,999; and above 2^20 labels, where a group has fewer
  than 8 cells, 5.5% at 1,100,008, 9.7% at 1,100,004, 17.5% at 1,100,002 and 29% at 1,100,001
  (42% with Snappy) and at 1,500,001 (45%). No codec fixes that, and the layouts that would (delta
  indices, a plain label column whose page is `rows x name length`) are rejected or unbounded in
  memory; the lever left is more cells in a row group of a many-label file, which raises the
  per-group memory bound — open, for the maintainer; creating a many-label file peaks at
  1.3x to 2.4x the old writer's memory (148 against 63 MB at 40,000 labels), bounded by the row
  group and not by the file; the published binaries embed Arrow, Thrift and simdjson (Apache-2.0),
  Zstandard, xsimd and uriparser (BSD-3), zlib and Boost, and ship no third-party licence or NOTICE
  text yet — open, for the maintainer; no Quiver test decodes
  what is written for the
  columns its own reader skips (`tests/fixtures/check_parquet.py` is the pyarrow and DuckDB
  cross-check, run by `ci.yml`'s `build` job on its `ubuntu-24.04` legs and in no local suite); a file with one giant innermost dimension and four or fewer labels is +25% to +100%
  larger than its raw payload; NaN is still the null. Layout, row groups and validation:
  `src/AGENTS.md` ("On-Disk Format").
- **Lua file operations are db-scoped and sandboxed to the database directory.** Every file-touching
  Lua operation (`db:open_file`, `db:bin_to_csv`, `db:csv_to_bin`, `db:export_csv`, `db:import_csv`,
  `db:validate_migrations`, `db:read_csv`, `db:read_csv_stream`, `db:write_csv`,
  `db:read_xlsx`, `db:read_xlsx_stream`, `db:read_json`, `save` on a file or an expression)
  resolves relative paths against the directory containing the database file and rejects — reads
  and writes alike — anything that escapes it (subdirectories OK; checked via `weakly_canonical`
  with strict containment). In-memory databases (`:memory:`) reject all file operations.
  The six writers (`db:write_csv`, `db:export_csv`, `db:open_file` with mode `"w"`, `db:bin_to_csv`,
  `db:csv_to_bin`, `save`) go through `RunHandles::resolve_write_path` on top of that, which
  refuses two more things. One is the database file and its `-journal`/`-wal`/`-shm` (each writer
  opens with truncate, so `db:write_csv("study.db")` zeroed the live database under a host
  transaction a rollback could not undo; the file is located by SQLite's own absolute name, names
  compare case-folded and spelled as Win32 opens them (cut at `:`, trailing dots/spaces dropped), a binary writer checks the files it creates (`path` + `.parquet` for `open_file`/`csv_to_bin`/`save`, `path` + `.csv` and `.toml` for `bin_to_csv`),
  and a directory named like the journal is refused too, since SQLite could then never open it). The other is any write at all when the host
  opened the database read-only: the flag is read through `friend class Sandbox` in `database.h`,
  deliberately not a public accessor that every layer would have to bind. Reads stay available.
  `dofile`/`loadfile` are removed from the Lua environment. String-form `load` stays for text chunks
  only: it always loads with mode `"t"`, so a precompiled binary chunk is refused, because Lua does
  not verify bytecode. The script given to `Sandbox::run` is loaded with mode `"t"` too, so a host
  must pass source, not bytecode. The enabled standard libraries are the pure-computation set
  `base`/`string`/`table`/`math`/`coroutine`/`utf8`; `os`/`io`/`package`/`debug` stay unloaded.
  Raw SQL cannot bypass the sandbox either: `query_*` is read-only in every layer (see below), so
  `ATTACH`, `VACUUM INTO` and transaction control through SQL are refused.
  Julia's standalone `open_file` is unaffected — this is Sandbox policy
  (`resolve_sandbox_path` in `src/sandbox/path_policy.cpp`), not binary-subsystem policy.
- **One scalar typing policy lives in C++**: an int64 is accepted for INTEGER and REAL columns
  (int-for-REAL coercion), a double only for REAL (a float into an INTEGER column is rejected), a
  string for TEXT / DATE_TIME, and an FK label for an INTEGER foreign key wherever
  `create_element`/`update_element` or the vector/set group writers resolve it to an id first (the
  time-series writers take ids only). `validate_value` (`src/type_validator.cpp`, scalar
  create/update) delegates the shape
  check to `value_matches_type`, which the time-series writers call directly; bindings never coerce
  schema-dependently. `import_csv` writes through a raw `INSERT`, so it applies the rule to CSV
  text itself: `parse_integer` (`src/database_csv_import.cpp`) and `utils::parse_float`
  (`src/utils/number.h`) accept a cell only if it parses whole, so `1.5` is not an INTEGER and
  `9.99abc` / `1,5` are not REALs — in the "C" locale's number format whatever locale the host
  process set, since export always writes `.`. `csv_to_bin` reads its data cells through the same
  `utils::parse_float`.
- **Lua element arrays preserve each cell's type.** `table_to_element` converts every dense
  cell through `lua_to_value` into `std::vector<Value>`; C++ validates it against the schema.
  A REAL array accepts mixed integers, floats and booleans in either order. Empty arrays keep
  the core's skip-on-create / clear-on-update semantics; nil holes still require group writers.
- **A DATE_TIME string is validated on write, and stored verbatim.** The accepted grammar is
  `YYYY-MM-DD`, optionally followed by `THH:MM:SS` or ` HH:MM:SS`, every field fixed-width and
  zero-padded, year `0001`-`9999`, the calendar day must exist, no leap second; anything else
  (`2005`, `2005-01`, `not-a-date`, `2024-02-31`, `2024-1-5`, `2024-01-15T10:30`, trailing garbage)
  is a Pattern 1 rejection naming the column. That band is the intersection of what Python's
  `fromisoformat`, Julia's `DateTime` and Dart's `DateTime.parse` all accept — a value the core
  stores is a value every binding can read, and that is the whole point of the gate, so any change
  that widens the grammar has to be checked against all three. Being TEXT was previously the *only*
  requirement, so an unreadable date landed in the column and detonated later in whichever binding
  first parsed it, on a read naming neither the write nor the column. One predicate,
  `datetime::is_valid_iso8601` (`src/utils/datetime.h`), is called from both halves of the typing
  policy above. The core never normalizes — padding a partial date to midnight would make
  `read_scalar_string_by_id` return something the caller never wrote (leading/trailing whitespace
  is the exception: `Impl::execute` trims every bound string, so the predicate trims too and
  the gate judges what is actually stored). `import_csv` is the deliberate exception to
  "no normalizing": it *parses* a cell, so it canonicalizes to `YYYY-MM-DDTHH:MM:SS` (which is what
  lets an exported date-only value round-trip) — and then runs the same predicate over the
  canonical string, because import writes through a raw `INSERT` that `validate_value` never sees.
- **`update_element` / `delete_element` throw on a missing id** (`"Element not found: <id> in
  collection '<c>'"`, Pattern 2) — not a silent no-op. The error surfaces through the C API error
  channel and every binding.
- **`query_*` validate parameter count**: `execute` rejects a mismatch between bound parameters and
  `?` placeholders (too few or too many) instead of binding NULL / ignoring extras.
- **`query_*` only runs read-only SQL, in every layer.** The SQL may come from an untrusted Lua
  script, and raw `ATTACH`, `VACUUM INTO` and `COMMIT` escaped the filesystem sandbox and the
  host's transaction. `Impl::execute(sql, params, read_only)` installs SQLite's authorizer
  (allowlist `SELECT`/`READ`/`FUNCTION`/`RECURSIVE`) while the statement compiles and then checks
  `sqlite3_stmt_readonly`, which is what catches `VACUUM` (the authorizer never sees it). One
  message: `Cannot query: SQL must be read-only; writes, PRAGMA, ATTACH, VACUUM and transaction
  control are not allowed`. Table-valued `pragma_*()` functions stay allowed. Writes go through the
  typed API; tests that must plant invalid data use `quiver::test::exec_sql` (a second connection).
- **Migration `down_sql` is a required feature** — do not remove the down path.
- **Dry runs live on `Database`, not on `Sandbox`.** `begin_dry_run`/`end_dry_run`/`in_dry_run`
  hold one transaction and always roll it back; while active, the public
  `begin_transaction`/`commit`/`rollback` are absorbed (no-ops). Absorbing is the whole point —
  without it a script using `db:transaction(fn)` (the pattern the Lua reference recommends) dies on
  a nested `BEGIN`. A `dry_run(bool)` parameter on `Sandbox::run` was implemented first and
  rejected: it duplicated transaction semantics inside the Lua *binding* layer and gated the
  feature behind Lua for no reason. Consequences, all documented rather than fixed: a nested
  rollback is **not** partial (everything is undone at the end regardless); `in_transaction()`
  still reports `true`; `import_csv` still throws its `transaction already active` precondition;
  and a caller could once escape via a raw `COMMIT` through `query_*` — closed now that `query_*`
  is read-only, but `end_dry_run` keeps guarding on `sqlite3_get_autocommit` instead of throwing,
  as defense. A per-table changeset (SQLite session extension)
  was skipped — a script that wants a change count already has `SELECT total_changes()`.
- **A script cannot end a scope the host opened.** `Sandbox::run` snapshots, at entry, whether a
  dry run is open and whether a plain transaction is; a scope open then is the host's, including
  one an earlier `run()` left open. The Lua `db:commit()`/`db:rollback()` throw Pattern 1 under a
  host transaction (`Cannot commit: the transaction was open before the script started, so it
  belongs to the host`) and `db:end_dry_run()` under a host dry run. Under a host dry run
  `commit`/`rollback` still reach `Database` and are absorbed, as the decision above requires. This
  is the same escape 0.13.4 closed for a raw `COMMIT` through `query_*`, through the typed API:
  the host-dry-run pattern was escapable with `db:end_dry_run()`, and
  both agent hosts (harness, claw) wrapped `db` in a Lua table proxy to block it. Only ending is
  refused; a nested `db:begin_transaction()`/`db:transaction(fn)` under a host transaction still
  throws `transaction already active` — absorbing it (a committing sibling of `begin_dry_run`)
  would touch this decision and the no-SAVEPOINTs one, so it is the maintainer's call. A snapshot
  rather than tracking who opened the scope: tracking goes stale when the host ends a script's
  transaction through FFI and opens its own. Outside `run()` every scope counts as the host's,
  because Lua still runs then: `lua_close` calls the script's `__gc` finalizers when the Sandbox is
  destroyed. The FFI `commit`/`rollback` are untouched.
- **Writers check everything before their first write, and there are no SAVEPOINTs.**
  `Impl::TransactionGuard` no-ops inside a caller-owned transaction or a dry run, so it cannot roll
  back a failed call there. Every writer that can run inside one therefore resolves and validates
  all of its input before its first INSERT/UPDATE/DELETE (`import_csv` cannot: it refuses to nest and
  rolls back its own transaction). The group and time-series writers already do; `create_element` /
  `update_element` used to write the scalar row before checking their arrays (a Lua `pcall` inside
  `db:transaction` committed half a call), and now route, FK-resolve and validate every array in
  `Impl::prepare_group_data` first. The documented limit is what only SQLite checks: a UNIQUE /
  PRIMARY KEY, NOT NULL, CHECK or foreign-key failure on an INSERT, or a trigger that raises (a set
  written `{"a", "a"}`, a NULL cell in a NOT NULL group column, a NOT NULL column the call leaves
  out — e.g. a `date_time` array, which every time-series group of the collection shares, written
  to a group whose value column the call does not name) still throws after the call's earlier
  writes, and inside a caller-owned transaction those writes stay for the commit. Autocommit calls
  are still all-or-nothing. A SAVEPOINT per nested guard would close that gap and was rejected in
  the v0.3 research (commit `f92af8d`, "SAVEPOINT Complexity Leaking Into the Design") as the
  nesting complexity the no-op guard exists to avoid.
- **`Sandbox::run` returns the script's return value as a JSON string.** One encoder in C++
  (`src/sandbox/return_json.cpp`, anonymous namespace); every binding passes the string through without
  parsing, so no binding gains a JSON dependency (Julia would have needed one). Only the first
  returned value is encoded; no `return` yields `""`, distinct from `return nil` → `"null"`.
  Non-finite numbers become `null`, a table keyed `1..n` is an array (`{}` → `[]`) and any other
  table is a key-sorted object — so a nullable bulk read, which Lua represents as `nil` holes,
  comes back as an object (`{"1":10,"3":30}`), not `[10,null,30]`. A function/coroutine/userdata
  throws, as does nesting past 32 levels (the cycle guard), output past 64 MiB (the *size* cap —
  depth alone does not bound a table that shares sub-tables), a string that is not valid UTF-8
  (JSON must be UTF-8, a Lua string need not), and a table where an integer key and a string key
  spell the same thing (two Lua keys, one JSON key — refused rather than silently dropped).
- **`Sandbox::run` takes an optional, soft time limit** (`run(script, timeout_ms)`, 0 = none,
  negative throws). It is checked between Lua instructions (a count hook firing every 10000,
  which coroutines inherit) and between SQLite VM steps (a progress handler), and fails the script with
  `Cannot run: script exceeded its time limit of <N> ms`. No Lua call that catches an error can
  swallow it (`pcall`, `xpcall` and its handler, `coroutine.resume`/`close`/`wrap`, `load`'s reader):
  the prelude's wrappers re-raise once the deadline has passed. Both are removed at `run()`'s exit,
  before `GcGuard`'s collection, so the host's next calls are never interrupted. The ceiling is
  deliberate: a long read query is interrupted, but work outside the Lua VM and SQLite's (an
  expression `save`, an XLSX load, `export_csv`'s file write, a Lua string pattern match, a write —
  the progress handler never interrupts a write, because SQLite would roll back the whole
  transaction, the host's included) finishes first; Lua runs `__gc` finalizers, and the `__close` of
  a coroutine the limit killed, with hooks off, so a loop inside one is not stopped; and memory stays
  uncapped. A hard limit means a separate process. A timeout behaves like any script error
  (`db:transaction(fn)` rolls back; a scope the script opened by hand stays open). It is the one
  in-process limit every binding can use: Bun's FFI call and Julia's `ccall` block the thread a host
  timer would need, and a Python timer thread (CFFI releases the GIL) has no API it could call to stop
  the script. A set limit costs a tight pure-Lua loop about 2x (Lua 5.4 traps every instruction while
  a hook is set); no limit, no cost.
- **`import_csv` refuses to run inside an open transaction** — Pattern 1 precondition, not a silent
  rollback. Import must own its transaction (a `TransactionGuard`, rolled back on any error):
  nested inside a caller's, the guard would no-op, so a failure partway through would leave
  import's earlier writes, its DELETEs included, for the caller's commit. The original reason
  (import toggled `PRAGMA foreign_keys`, a no-op mid-transaction) is gone: import now keeps foreign
  keys on throughout. Whether to let it nest instead is an open decision for the maintainer.
- **`BinaryMetadata::number_of_time_dimensions()` is derived** from `dimensions`, never stored.
  `TimeProperties::initial_value` is the deliberate opposite: it is stored, because the per-cell
  traversal (`next_dimensions`, `ExpressionAggregate::compute_row`) reads it, and it is computed only by
  `BinaryMetadata::derive_initial_values()`, which `build_metadata` (behind both `from_toml_content`
  and `from_element`) and the `ExpressionAggregate` constructor call. Do not turn it into an on-read derivation.
- **A binary time coordinate names a calendar cell, and a week starts on the day of `initial_datetime`.** An inner
  time value is its position inside the parent's period (day of month/year/week, hour of day/month/year/week);
  `add_offset_from_int` steps from period starts: yearly and monthly steps start from January 1 / the 1st, never
  from `initial_datetime`'s day of the month, so month ends and leap years cannot shift a cell, and a week is seven
  days counted from `initial_datetime`'s day, never from January 1.
  One function, `position_in_parent` (`src/binary/binary_utils.h`), yields both the initial values and the
  read/write check. Details in `src/AGENTS.md` ("Time Coordinates").
- **One C API error channel**: everything (Sandbox included) reports via
  `quiver_get_last_error`; no per-handle error channels.
- **Python's `Element` is internal**; users pass `**kwargs` to create/update.
- **JS keeps a string-based datetime surface** — no DateTime wrappers.
- **Lua has no row-aligned whole-group readers.** `read_vector_group_by_id` /
  `read_set_group_by_id` are not bound; `db:read_vectors_by_id` / `db:read_sets_by_id` read each
  column independently. The per-column readers now preserve NULL cells as `nil` holes, so cell *i*
  of every column of one group is the same row — but a Lua inner list has **no count authority**
  (`read_element_ids` counts elements, not rows, and vectors/sets have no dimension column), so a
  trailing NULL is invisible (`[10, NULL]` reads as `{10}`) and a NULL-only row reads as `{}`,
  exactly like no rows; the JSON result cannot tell them apart either. Only a `NOT NULL` column of
  the group gives the row count. Accepted rather than
  fixed: a sentinel would break the "`nil` is NULL" rule the time-series and scalar readers share,
  and a script that needs exact row shape does that read in the host binding. Pinned by
  `ReadVectorPreservesNullCellsAsNilHoles`; recorded in the agent-facing Lua reference
  (`bindings/js/src/sandbox-api.ts`).
- **Boolean wrappers are Julia/Dart/Python/JS only; Lua is deliberately excluded.** SQLite has no
  boolean type, so a boolean lives in an INTEGER column as 0/1 and the wrappers are a
  strict-conversion convenience with no C++ or C API counterpart (the fourth documented per-binding
  omission, alongside JS-datetime, binary/expression, and the Lua whole-group readers above).
  The exclusion is **read-side only** — see the write-side policy below, which every layer
  including Lua now honours. Lua needs no readers: it has a native boolean, and a script that wants
  one writes `read_scalar_integers(...)[i] == 1`. What it gives up is the strict-conversion gate
  below, not just sugar: `== 1` maps a stray `2` to `false` rather than raising, and a `nil` from a
  NULL cell is not equal to 0 (`nil ~= 0` is `true` in Lua), so the tempting `~= 0` spelling reads
  a NULL as `true`. If a column's 0/1-ness has to be enforced, a `CHECK (col IN (0, 1))` in the
  schema does it at write time for every layer and for raw SQL alike, which is where that belongs.
  The conversion is **strict**: only 0 and 1 convert; any
  other integer raises the binding's native conversion error (`ArgumentError` in Julia and Dart,
  `ValueError` in Python, `RangeError` in JS) naming the offending `collection.attribute`. This is
  one of the few locally-crafted messages — the core never sees these readers, so it cannot
  diagnose a stray `2`. **On the write side a boolean is accepted wherever an integer is, in every
  layer including Lua**: `create_element`/`update_element` (scalars and arrays), query parameters,
  the vector/set/time-series group writers, and `upsert_time_series_row` — all mapping it to
  INTEGER 1/0, which therefore also reaches a REAL column through the int-for-REAL coercion. There
  is no boolean setter in the C API and none is needed: each binding converts before the FFI call
  (`Element.set` in Dart, `setElementField` / `setElementArray` / `marshalParams` /
  `updateGroupColumns` / `upsertRowColumns` in JS, `lua_to_value` / `lua_cell_as` in
  `src/sandbox/internal.h`). Julia and Python need no conversion branch because `Bool <: Integer` and
  `bool` is an `int` subclass respectively, so a boolean takes each writer's integer branch. That
  is worth a test rather than an assumption: in Julia the group and row marshallers are
  branch-order-dependent (`Bool <: Real` too, so their `Integer` test must precede the `Real`
  one), and in Python it holds only while every write path tests `isinstance(v, int)` —
  `type(v) is int` would reject a bool (pinned by `test_boolean_input` in
  `bindings/python/tests/test_database_boolean.py`).
  `db:update_relation` is the one deliberate refusal: only `nil` may clear a relation.
  All of them return one entry per element, aligned with `read_element_ids`, and all preserve
  NULLs positionally — the scalar readers per element, the vector/set readers per cell.
- **Binary `dims` parameter is the map-based form only** — indexed overloads were prototyped and
  deliberately dropped (perf rationale in `src/AGENTS.md`).
- **`update_time_series_files` and `upsert_time_series_row` patch: an unnamed column is not a
  written column.** A named column takes the caller's value, a null included; an unnamed one keeps
  what it has. **Lua cannot write NULL through either**: `{ x = nil }` is `{}`, so omission is
  Lua's only signal and it means *preserve* — the same limitation Lua has on
  `create_element`/`update_element` scalars, and a write-only sentinel would be a value
  `read_time_series_files` could never emit. A `nil` cell in `update_time_series_group` still
  writes NULL. **Nothing else patches**: `create_element`/`update_element` arrays and the group
  writers each rebuild the unit they address and NULL an unnamed column.
  - `update_time_series_files`: with no existing row there is nothing to keep, so an unnamed
    column is NULL.
  - `upsert_time_series_row` used `INSERT OR REPLACE`, which rebuilt the row and silently nulled
    every column the caller left out. Now an existing row gets an `UPDATE` of the named columns
    only; a missing row is inserted, its unnamed columns taking their DEFAULT. Mechanism, and why
    it is not one `ON CONFLICT DO UPDATE`: `src/AGENTS.md`. **Only the primary key addresses a
    row**, so a second UNIQUE constraint raises instead of replacing, and **a row naming only
    dimension columns** creates the row if absent and otherwise writes nothing.
- **Time-series group NULLs round-trip via a per-cell presence mask.** The columnar C API
  (`read`/`update`/`free_time_series_data`) carries a `uint8_t` mask parallel to the data arrays
  (NULL mask = dense; `mask[c][r] == 0` = SQL NULL, data ignored — so an all-NULL column can be
  FLOAT-tagged against any schema column). FFI bindings (Julia/Python/Dart/JS) read null-padded
  columns and accept null cells on update; their existing equal-length validations stay. Lua is
  mask- and sentinel-free: NULL is plain `nil`, the dimension column(s) are the row-count authority
  (`#ts.<dimension>`), value columns may be short/sparse/empty (missing cells write NULL),
  longer-than-dimension errors, and the named-but-empty anti-silent-clear trap is preserved
  (`{}` clears).
- **Element arrays accept NULL cells.** C++ `Element::set(name, std::vector<Value>)` stores null
  cells directly (a nullable group column, e.g. an optional relation, can have empty cells per
  row); `create_element`/`update_element` bind them as SQL NULL. The C API array setters
  (`quiver_element_set_array_{integer,float,string}`) carry the same trailing `const uint8_t*
  has_value` presence mask as the time-series writers (NULL mask = dense; `has_value[i] == 0` =
  SQL NULL, data slot ignored; a NULL `char*` entry in a string array is also NULL). Dart's
  `Element.set` accepts `List<T?>` with null cells and empty lists (an empty or all-null list is
  tagged integer — the type is irrelevant when no value is read); Julia/Python/JS pass a dense
  (NULL) mask and keep their non-null surfaces.
- **Scalar bulk reads preserve NULLs positionally (one entry per element).** `read_scalar_{integers,
  floats,strings}` return `std::vector<std::optional<T>>` in C++ (mirroring the `_by_id` variants);
  a SQL NULL is `nullopt`, aligned with `read_element_ids` by `ORDER BY rowid` — NULLs are never
  dropped. The C API numeric readers carry a parallel `uint8_t* out_mask` (`mask[i] == 0` = NULL,
  data slot is a 0/0.0 placeholder) freed by `quiver_database_free_mask`; the string reader needs
  no mask — a NULL is a `nullptr` entry in the `char**`. Python/Dart/JS always return the nullable
  element type (`list[T|None]` / `List<T?>` / `(T|null)[]`) — a static surface with no
  type-inference instability to fix. **Julia is nullability-aware**: `read_scalar_{integers,floats,
  strings}` return a concrete `Vector{T}` for `NOT NULL` columns and `Vector{Optional{T}}` for
  nullable ones (decided by `get_scalar_metadata(...).not_null`, schema- not data-driven), so a
  column that can never be NULL gives downstream code a concrete array. An `INTEGER PRIMARY KEY`
  (e.g. `id`) is a rowid alias and is reported `not_null` by the C++ core
  (`scalar_metadata_from_column`, even though SQLite's `PRAGMA table_info` leaves the flag unset),
  so `id` reads are concrete `Vector{Int64}`. Scope of that Julia rule is
  the readers whose optional comes solely from NULL cells — the bulk scalar readers and all twelve
  vector/set readers (via `list_{vector,set}_groups(...)`); scalar `_by_id`/`query_*`
  (optional also from missing-id / unknown result nullability) and the time-series readers stay
  optional — tracked in `bindings/julia/type_stability_followup.md`. Lua uses
  `nil` holes (only `to_lua_table` changed; no C API mask) with `read_element_ids` as the
  count/position authority since `#t` is unreliable across holes. The vector/set readers followed
  the same rule (see the next decision).
- **Bulk reads of one collection are positionally aligned, and cells preserve NULLs.** `read_element_ids`,
  `read_scalar_*` and the six vector/set bulk readers all order by the collection's `rowid`, so entry
  *i* is the same element in every one of them — the convention that makes zipping several attributes
  per element correct. The vector/set readers used to break it by skipping elements with no group
  rows; they now LEFT JOIN the group table onto the collection, so such an element is an empty inner
  vector (no signature changed, so the bindings inherited the fix). Alignment holds *between* calls,
  so a caller reading several attributes alongside a concurrent writer needs a read transaction
  around the whole group. Don't make a reader self-sufficient by calling `read_element_ids` inside
  it: two statements are two snapshots, the same race moved inside the library. **Cell** NULLs used
  to be dropped by the vector/set readers (`[0.10, NULL, 0.30]` → `[0.10, 0.30]`), which made two
  per-column reads of one nullable group mis-pair; they are now preserved positionally
  (`std::optional` / `nothing`/`None`/`null`/`nil`), so zipping per-column reads of a group is
  correct — provided each column name resolves to that group. A per-column reader resolves a name
  to the group named after it when that group holds the column (a group may be named after another
  group's column), else to the group of that kind whose table name sorts first among those holding
  it, so when two vector or two set groups share a column name (legal for FK columns) the name reads
  one of them for both. The `read_{vectors,sets}_by_id` composites read and key by column name, so
  they inherit that; `read_{vector,set}_group_by_id` read the group they are given, in every
  binding. The LEFT JOIN carries a **presence column** (`g.id`)
  to keep "no group row" and "NULL cell" apart: no row at all is an empty inner list, a row whose
  value is NULL is a null cell. The
  C ABI carries the same distinction — a per-cell `uint8_t` mask for the numeric readers (freed by
  `quiver_database_free_masks` in bulk, `quiver_database_free_mask` by id) and a `nullptr` entry
  for the string ones. `read_vector_group_by_id` / `read_set_group_by_id` remain the row-shaped
  readers, but no longer the only NULL-correct ones.
- **A set group's rows come back in `rowid` order, and that order is not a promise.** All the set
  readers (`read_set_*`, `read_set_*_by_id`, `read_set_group_by_id`) `ORDER BY rowid`. The `_by_id`
  readers had no `ORDER BY` at all, so each took the order of whichever index SQLite picked for it:
  a set table with two UNIQUE constraints is legal (`validate_set_table` checks their union), and
  there two per-column reads of one group came back in different orders and paired the wrong values
  together. `rowid` is also the only stable row identity a set table has — SQLite's UNIQUE treats
  each NULL as distinct, so once cells can be NULL no value-based order is total. Document it as
  *consistent across every reader of the group, otherwise unspecified*: it happens to equal write
  order (the group writers delete and re-insert), and that coincidence must not become a contract.
- **`db:read_csv(path, opts)` / `db:read_csv_stream(path, on_row, opts)` are Lua-only, with no
  counterpart anywhere else** — no public C++ header, no C API, no Julia/Dart/Python/JS binding.
  The first `db:` methods with no counterpart in any other layer, and the newest member of the
  documented per-binding omission list alongside JS-datetime, the binary/expression subsystems,
  and the Lua whole-group readers above. The reason is the one the requirements give: every other
  host already has a native CSV library, and Lua needs this precisely because `io` is deliberately
  absent from its sandbox. Both forms are mounted on one internal reader
  (`quiver::csv_read::Reader`, `src/csv/csv_read.h`/`.cpp`, no public header) so they cannot diverge on
  any input; every cell arrives as a string with no numeric or date inference; the options table
  takes two keys — `separator` (a single-character string, defaulting to `,`) and `header_row`
  (1-based, defaulting to `1`; `0` declares the file has no header at all). Both names are
  sandboxed like every other Lua file operation (see the sandbox decision above). Writing is
  exposed too, symmetric in kind but streaming-only: `db:write_csv(path, opts)` returns a handle,
  `w:write_row(row)` appends one row, and `w:close()` finishes it — no whole-file form, since a
  second code path is a second thing that can diverge. Like the reader, the writer is Lua-only
  with no C++ header, no C API, and no FFI binding; it shares the same `resolve_sandbox_path`
  gate, truncates an existing file at open with no overwrite guard, takes the same two options
  (`separator` and `header`) and no more, and formats numbers via `std::to_chars`'s shortest
  round-trip form — a `nil` cell and an empty-string cell are indistinguishable after the round
  trip, since CSV has no null. With a `header`, its length is the row width: `write_row` pads a
  shorter row with empty cells and throws a Pattern 1 error naming the row ordinal and both counts
  for a longer one; omitting `header` disables the check entirely. A writer still open when the
  calling `Sandbox::run` returns is closed at `run()`'s scope exit — covering the throw path too
  — so the file is complete and re-readable even if the script never called `w:close()`, with no
  warning emitted. That close goes through a `weak_ptr` registry of every writer the run handed
  out, **not** through the GC: `collect_garbage()` alone only finalizes writers the script made
  unreachable, so a writer held in a Lua global left a 0-byte file (see `src/AGENTS.md`). A writer
  does not outlive its `run()`.
- **One CSV parser, one CSV emitter.** csv-parser, through `csv_read::Reader`
  (`src/csv/csv_read.cpp`), parses for both `import_csv` and `db:read_csv*`; `csv_write::append_record`
  (`src/csv/csv_write.cpp`) emits for both `export_csv` and `db:write_csv`, so those four share one
  quoting rule (quote a cell iff it holds the separator, `"`, CR or LF). The reader preserves valid
  UTF-8 fields and decodes invalid ones as ISO-8859-1, for headers and cells alike, without rewriting
  input files. This per-field fallback is shared by Lua CSV reads and `import_csv`.
  The binary subsystem's
  `bin_to_csv`/`csv_to_bin` are not on this path: they split and join on `,` and
  never quote, so a label holding a comma does not round-trip. Their numbers do share the stack:
  data cells are written by `utils::append_number` and read by `utils::parse_float`, the same pair
  `export_csv`/`import_csv` use, so a value round-trips exactly in every host locale. rapidcsv,
  which import and export used before, was dropped. Its whole-document reader cannot back `db:read_csv_stream`'s
  bounded memory, and its auto-quote quoted on a space but not on `"`, so `"x"` exported raw and read
  back as `x`. Import's other old bugs came from Quiver's own pre-pass, deleted along with it: every `;` rewritten to `,`, a
  `sep=` line missed after a BOM, and a per-line trailing-comma strip that cut into quoted multi-line
  cells. What import still does itself, in `sniff_csv_file` / `read_csv_file`: it reads the `sep=`
  line (or, with none, a header line holding `;` and no `,`) to choose the separator, and it drops
  Excel's trailing empty columns. It also runs `require_well_formed_quotes` before parsing. **Do not
  remove that check.** csv-parser keeps text after a closing quote as a literal and stays inside the
  quote, so `"a" ,b\n"c",d` parses as one row whose cell count can still match the header, and
  import deletes before it writes (a scalar import every element the CSV omits, a group import the
  whole group table). The check judges import's own read of the file while
  csv-parser re-reads it by name, so that read fails closed: a regular file it cannot read in full
  is rejected rather than judged empty (a byte-range lock fails `ReadFile` but not csv-parser's
  mapped reads). `db:read_csv` is read-only and deliberately stays lenient.

- **JSON reads are Lua-only**, like CSV/XLSX reads: `db:read_json(path)` parses one UTF-8 JSON
  document through the internal `src/json/json_read.h`/`.cpp` helper and nlohmann/json v3.12.0
  (header-only, private build dependency). Objects become string-keyed tables, arrays use 1-based
  indices, strings/booleans keep their types, signed-64-bit integers stay integers and other finite
  numbers become Lua doubles (large integers may round). JSON null is `nil`: object fields vanish,
  array holes keep their original indices, trailing nulls disappear and `#` is not a count
  authority. Empty objects and arrays both become empty Lua tables; the existing return encoder
  therefore emits `[]` for either, and sparse arrays as objects. Input is bounded to 64 MiB and
  depth 32 (root depth 0); file/parse/limit errors carry `Cannot read_json:` and the caller's path.
  The parser's default strict syntax and duplicate-key last-value-wins policy apply. No public
  C++ method, C API or host-binding reader is added.

- **XLSX reads are Lua-only**, like CSV reads: `db:read_xlsx(path, opts)` and
  `db:read_xlsx_stream(path, on_row, opts)` share `xlsx_read::Reader` (internal Pimpl,
  `src/xlsx/xlsx_read.h`/`.cpp`). No public C++ header, C API or host-binding reader. Options
  are `sheet` (exact name or 1-based worksheet index, default 1, chart sheets excluded) and
  `header_row` (physical row, default 1, 0 means no header). Cells are strings; numeric/date
  serials stay their stored text, booleans are "1"/"0", blanks are "", rich text is flattened,
  Excel errors stay text and formulas require saved caches (no evaluation). Blank data rows
  are skipped; width is the last column containing a value/formula, ignoring formatting-only
  extents. The callback uses CSV's exact-false stop and delivered-row count. OpenXLSX v0.5.1
  loads worksheet XML/shared strings in memory; the callback avoids the full Lua rows table,
  not the XML DOM. `CheckedArchive` validates XML before OpenXLSX can silently ignore a parse
  failure. Neither reader saves, extracts ZIP entries to disk or follows external links.

## Do Not "Fix"

Reviewed adversarially and rejected — these are not improvements:

- Collapsing per-method FFI boilerplate in Dart/Python into closure-parameterized helpers — the
  expanded style is the de facto convention; helpers add pointer-type indirection for marginal gain.
- Deleting or "cleaning up" `tests/sandbox` — intentional scratch target.
- "Simplifying" the documented Bun FFI workarounds (`bindings/js/AGENTS.md`) or the binary
  hot-path decisions (`src/AGENTS.md`) — load-bearing.
- Drive-by fixing pre-existing lint debt in untouched JS files.
- Relocating the agent-facing Lua reference (`bindings/js/src/sandbox-api.ts`, `SANDBOX_API_REFERENCE`).
  Moving it into the C++ layer would turn a build-time constant into a runtime FFI call just to
  assemble a system prompt, and would make a one-sentence docs fix a native republish across npm
  libs, PyPI wheels, Julia artifacts, and S3 natives. Moving it to an imported `.md` was implemented,
  verified, and reverted — editing ergonomics only, at the cost of a `files`-allowlist dependency
  and a Bun text-loader floor. Neither fixes drift, which is what actually went wrong; the sync test
  does. Rationale in `bindings/js/AGENTS.md`.

## Build & Test

### Running Python locally
Plain `python` / `python3` / `py` are not on PATH in this environment. Run Python through
`uv` instead — it provisions the interpreter and dependencies on the fly:
```bash
uv run python -c "..."                 # ad-hoc script
uv run --with pyyaml python -c "..."   # with a one-off dependency (e.g. validate a workflow YAML)
```
(CI runners invoke `python3` directly; this `uv` note is for local/agent use only.)

### Build
```bash
cmake --build build --config Debug
```
First-time configure (what `build-all.bat` does):
```bash
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Debug -DQUIVER_BUILD_TESTS=ON -DQUIVER_BUILD_C_API=ON
```

### Build and Test All
```bash
scripts/build-all.bat            # Build everything + run all tests (Debug)
scripts/build-all.bat --release  # Build in Release mode
scripts/test-all.bat             # Run all tests (assumes already built)
```
`test-all.bat` runs the six suites below; `build-all.bat` builds and then calls `test-all.bat`
(breakdown in `tests/AGENTS.md`).

### Individual Tests
```bash
./build/bin/quiver_tests.exe      # C++ core library tests
./build/bin/quiver_c_tests.exe    # C API tests
bindings/julia/test/test.bat      # Julia tests
bindings/dart/test/test.bat       # Dart tests
bindings/js/test/test.bat         # JavaScript (Bun) tests
bindings/python/tests/test.bat    # Python tests
```

### Other Executables
```bash
./build/bin/quiver_cli.exe        # CLI entry point: runs a Lua script against a database (--help)
./build/bin/quiver_benchmark.exe  # Transaction benchmark - run manually, never in CI
```

### Regenerating FFI Bindings
When the C API changes:
```bash
scripts/generator.bat                    # all three generators in sequence, or individually:
bindings/julia/generator/generator.bat   # Julia (Clang.jl -> src/c_api.jl)
bindings/dart/generator/generator.bat    # Dart (ffigen -> lib/src/ffi/bindings.dart)
bindings/python/generator/generator.bat  # Python (prints cdecls as a diff aid for _c_api.py)
```
JS has no generator — update the hand-written symbol table in `bindings/js/src/loader.ts`.

## Build System

- **CMake ≥ 3.26, C++20.** Options: `QUIVER_BUILD_SHARED` (ON), `QUIVER_BUILD_TESTS` (ON),
  `QUIVER_BUILD_C_API` (OFF — the configure line above turns it on), `QUIVER_UNVERSIONED_SHARED`
  (OFF). When scikit-build-core drives the build (Python wheels) it defines the `SKBUILD` CMake
  variable, which forces C API ON and tests OFF.
  Wheel installs set the C API's RPATH to `@loader_path` on macOS and `$ORIGIN` on Linux so
  it resolves the bundled core in the same `_libs` directory.
- **`QUIVER_UNVERSIONED_SHARED` omits VERSION/SOVERSION**, so the shared libraries are built as
  plain `libquiver.dylib` / `libquiver.so` real files instead of a versioned real file plus
  unversioned symlinks. **Only the Dart hook sets it** (`bindings/dart/hook/build.dart`), because
  `findAndAddCodeAssets` walks with `followLinks: false` and matches the unversioned name — so
  with versioning on it registers *nothing* and reports success. Leave it OFF everywhere else:
  Julia hardcodes `libquiver.0.dylib`, and `scripts/ci/native_s3.sh` and `publish-s3.yml` ship
  the versioned names by name. `CMAKE_PLATFORM_NO_VERSIONED_SONAME` is not a substitute — under
  the Xcode generator the hook uses, it drops the symlinks but keeps the versioned file name. Only
  the Linux **Dart Coverage** CI job exercises the ON configuration (through the hook); no macOS or
  Windows job does.
- **macOS builds are floored at deployment target 13.3** (`cmake/Platform.cmake`): libc++ marks
  the floating-point `std::to_chars` used by `database_csv_export.cpp`, `sandbox/return_json.cpp`,
  `sandbox/csv.cpp` and `binary/csv_converter.cpp` (all through `utils::append_number`) unavailable below it, so that is
  the **core's** floor, not one binding's. A higher explicit
  `CMAKE_OSX_DEPLOYMENT_TARGET` is respected; a lower one is raised. Do not remove it: with no
  floor, clang stamps the builder's own OS version into every dylib, which is how the published
  Julia/JS/S3 natives ended up requiring whatever macOS the CI runner image was. The Dart hook
  passes its own `DEPLOYMENT_TARGET` as well, because native_toolchain_cmake's iOS toolchain
  file force-derives `CMAKE_OSX_DEPLOYMENT_TARGET` from it before `Platform.cmake` is read.
- **Presets** (`CMakePresets.json`): `dev` (Debug) and `release` (Release), both Ninja with tests
  and the C API ON, each with a matching build and test preset. They build into
  `build/<presetName>/`; the plain `build/` directory is the manual configure above. No script or
  CI job uses them — they are for IDEs and ad-hoc Release test runs.
- **Dependencies** via FetchContent (`cmake/Dependencies.cmake`): sqlite3 v3.53.4
  (psrenergy/sqlite3-cmake, PSR's fork of the archived sjinks wrapper; built thread-safe,
  serialized — `sqlite3_ENABLE_THREADSAFE` is FORCEd ON so a stale cache cannot keep it at 0),
  tomlplusplus v3.4.0, spdlog v1.17.0, lua v5.4.8 (lua-cmake wrapper —
  its `lua_bin`/`luac_bin` are unconditional `add_executable`s in `all`, so a plain
  `cmake --build build` does build two binaries this project never uses; lua-cmake has **no**
  switch for them, so the `LUA_BUILD_INTERPRETER`/`LUA_BUILD_COMPILER` once set here were
  no-ops, and `EXCLUDE_FROM_ALL` is not a fix either — see the note in `cmake/Dependencies.cmake`),
  sol2 v3.5.0 (its safety checks are on in every build — `SOL_ALL_SAFETIES_ON`, with
  `SOL_PRINT_ERRORS=0` so caught errors are not printed — except the checked getter and the stack
  check, which are off for cost; details in `src/AGENTS.md`), csv-parser v5.3.0 (`csv` target, the
  only CSV library — behind `csv_read::Reader`,
  which serves Lua `db:read_csv*` and `import_csv`; fetched
  `GIT_SHALLOW`, and `CSV_NO_SIMD`/`CSV_ENABLE_THREADS`/`CSV_BUILD_PROGRAMS`/`CSV_BUILD_TESTS` are
  all FORCEd; the `CSV_NO_SIMD` pin is load-bearing — without it a PUBLIC `/arch:AVX2` propagates
  into `quiver` and SIGILLs on pre-AVX2 x86 for every shipped wheel/native), argparse v3.2,
  googletest v1.17.0 (tests only). OpenXLSX v0.5.1 is private and static (miniz 3.0.2,
  pugixml 1.15, nowide 11.3.1 on Windows); its CMake policy-floor override is scoped to the
  dependency for CMake 4. Documentation/examples/tests/benchmarks/LTO are disabled.
  nlohmann/json v3.12.0 is header-only and build-only; its tests and installation are disabled.
- **Apache Arrow C++ 27.0.0 (parquet module) is the one dependency not added by FetchContent.**
  `quiver_add_arrow()` in `cmake/Dependencies.cmake` builds it with `ExternalProject` into
  `build/arrow/` (source `src/arrow_ep`, build `b/`, Arrow's own fetched dependencies `d/`,
  install `<Config>/`) and exposes it as the INTERFACE target `quiver_parquet`, linked PRIVATE and
  static into `quiver`: three imported archives (`parquet`, `arrow`, `arrow_bundled_dependencies`),
  the `ARROW_STATIC`/`PARQUET_STATIC` definitions, and the system libraries Arrow needs. As a
  subdirectory Arrow would share this project's namespaces (its Boost is declared
  `OVERRIDE_FIND_PACKAGE`, it adds ~100 global targets and its own `install()` rules, and it sets
  the build type and flags at directory scope), so it runs as a separate CMake process and the
  toolchain is forwarded by hand: compiler (not under Visual Studio), compiler launcher, build
  type, MSVC runtime, and on macOS architecture, sysroot and the 13.3 deployment floor
  (repeated there because `Platform.cmake` is included later). `CMAKE_<LANG>_FLAGS` are not
  forwarded, so a coverage build does not instrument Arrow. The build is minimal: static only,
  `ARROW_PARQUET` + `ARROW_WITH_ZSTD` (the one codec; `ARROW_WITH_SNAPPY=OFF`),
  `ARROW_DEPENDENCY_SOURCE=BUNDLED` (Arrow downloads and
  builds Thrift, Boost, zlib, zstd 1.6.0, simdjson, xsimd and uriparser itself — no system package is
  used), no mimalloc/re2/utf8proc/tests/utilities/encryption, and **`ARROW_SIMD_LEVEL=NONE` with
  `ARROW_RUNTIME_SIMD_LEVEL=NONE`**, the same pre-AVX2 rule as `CSV_NO_SIMD`. Those two options do
  not reach the bundled dependencies. zstd needs no override (Snappy, used first, did: it compiled
  `crc32` in unconditionally under MSVC): it compiles BMI2 in only under `-mbmi2` / `/arch:AVX2`,
  and otherwise, on GCC and Clang, selects its BMI2 functions by CPUID at run time (read in
  `portability_macros.h`, not disassembled). Checked by disassembly of `zstd_static.lib` on MSVC:
  the Debug one holds nothing above SSE2; the Release one holds 33 SSE4.1/AVX-512 instructions
  (`pmaxud`, `pmovzxdq`, `vpabsq`, `vpmaxuq`, `vpmullq`) at six sites, each behind the
  auto-vectorizer's own `cmp __isa_available` branch, which is MSVC's run-time dispatch. The rest
  of `arrow_bundled_dependencies.lib` was checked on MSVC Debug only, before zstd replaced Snappy in
  it: the only such instructions were in simdjson's `westmere`/`icelake` kernels, which simdjson
  selects by CPUID at run time. Not run on a pre-SSE4.2 machine. Each configuration
  installs into its own directory, so a multi-config generator never links Debug against Release.
  On Linux the target adds `--exclude-libs` for the three archives, because Arrow marks its API
  `visibility("default")` even when static; macOS has no equivalent yet and exports those symbols.
  Costs measured on Windows (MSVC, Ninja, Debug, 14 cores): Arrow alone takes 7 minutes, and a
  clean build went from 4.7 to 7.5 minutes because the two overlap; the build tree grows by 3 GB;
  and once code uses the library `libquiver.dll` grows (a writer plus a reader: 4.6 to 12.3 MB in
  Release, 17.9 to 61.2 MB in Debug) and gains a runtime dependency on `MSVCP140_ATOMIC_WAIT.dll`
  (part of the VC++ 2019 16.8+ redistributable). Boost unpacks files 204 characters below the
  build directory (test sources that are never compiled; the deepest object file is 114), so on a
  Windows machine without long paths enabled the build directory's own path would have to stay
  under about 50 characters. Two consumers choose that directory themselves and exceed it: the
  Dart hook (about 100 characters) and the cibuildwheel wheel build (about 56). Whether
  extraction really fails there is not reproduced: the development machine has
  `LongPathsEnabled=1`. Arrow documents GCC 12 as its floor on Linux, and the published x86_64
  natives are built with GCC 11 (manylinux2014, `scripts/build_native_linux.sh`): 27.0.0 compiles
  there, so test a version bump in that image first. Two arguments exist only for the wheel
  build, where 27.0.0 first failed: `-DHAVE_REALLOCARRAY=OFF` presets the bundled uriparser's
  function check (glibc 2.28 in manylinux_2_28 links `reallocarray` but declares it only under
  `_GNU_SOURCE`, and GCC 14 makes the implicit declaration an error; reproduced and fixed in that
  image), and on Windows `-DPATCH=` names Git's `patch.exe`, because Arrow patches Boost with the
  first `patch` on PATH and under cibuildwheel that is Strawberry Perl's 2.5.9, which asserts on
  the LF patch file (Boost's extraction itself succeeded there). Verified on Windows (Ninja Debug, Visual
  Studio Release, and the Dart hook's Ninja Release build from an empty cache: 25 minutes with
  other suites running, 456 Dart tests passed on the result) and in the manylinux2014 GCC 11
  image; macOS, the Xcode generator, the Dart hook off Windows, the wheel build and Linux aarch64
  have not been built with it, and no CI job has run.
- **Targets**: `quiver` (core), `quiver_c`, `quiver_cli`, `quiver_tests`, `quiver_c_tests`,
  `quiver_benchmark`, `quiver_sandbox`. Outputs: executables/DLLs → `build/bin/`, libs → `build/lib/`.
  There is no `install()`/`find_package(quiver)` package: a C++ consumer adds Quiver with
  `add_subdirectory`/FetchContent and links `quiver` / `quiver_c`. The only `install()` rule is
  the SKBUILD one that puts both libraries into the Python wheel's `quiverdb/_libs`.

## Versioning

`CMakeLists.txt` `project(... VERSION x.y.z)` is the single source of truth.
`scripts/assert_version.py` asserts that `bindings/python/pyproject.toml`,
`bindings/js/package.json`, `bindings/dart/pubspec.yaml`, and `bindings/julia/Project.toml`
all agree — bump all five together. The same script also writes them:
`scripts/assert_version.py bump major|minor|patch` rewrites all five and prints the new version,
refusing to run from a state where they already disagree. Normally you dispatch the **Bump
Version** workflow instead, which runs exactly that and opens the PR. `CHANGELOG.md` carries the
version too (`## [x.y.z] — unreleased` plus its compare link) but is edited by hand — the
release ritual for that file is not settled. Release flow: `.github/AGENTS.md`.

## Code Style Tooling

- `scripts/format.bat` — C++ via the CMake `format` target (clang-format), then each binding's
  own `format.bat` (JuliaFormatter, dart format, ruff, biome).
- **clang-format is pinned to 22.1.8**: CI runs the PyPI wheel through `uvx`, pre-commit uses
  `mirrors-clang-format` at the same rev, and the CMake `format` target prefers `clang-format-22`.
  `.clang-format` uses 22-only keys (the `BreakAfterOpenBracket*`/`BreakBeforeCloseBracket*`
  spelling of BlockIndent), which clang-format 21 rejects as a config error, so bump all three together.
- `scripts/tidy.bat` — `run-clang-tidy` over `build/compile_commands.json` (strips the MinGW-only
  `-fno-keep-inline-dllexport` flag first; skips `src/binary`; finds `run-clang-tidy` on PATH, and
  the header filter lives in `.clang-tidy`).
- `.pre-commit-config.yaml` — trailing-whitespace, end-of-file, yaml/json checks, merge-conflict
  markers, large files (>1 MB), LF line endings, clang-format, cppcheck.
- `.gitattributes` (`* text=auto eol=lf`) forces LF for every text file in the working tree,
  `.bat` included, whatever `core.autocrlf` says (SmartGit and Git for Windows set it to true).
  It marks `tests/fixtures/*.csv` `-text` so their exact bytes (BOM, CRLF) are never normalized —
  `.pre-commit-config.yaml` excludes the same directory from
  `trailing-whitespace`/`end-of-file-fixer`/`mixed-line-ending`, since `-text` only stops git's
  own conversion, not a hook's.

## C++ Error Message Patterns

All `throw std::runtime_error(...)` in the C++ layer use exactly 3 message patterns:

**Pattern 1 -- Precondition failure:** `"Cannot {operation}: {reason}"`
```cpp
throw std::runtime_error("Cannot create_element: element must have at least one scalar attribute");
```
Validators thread the calling operation's name through so the `{operation}` is the public method
the user called (e.g., type mismatches report `"Cannot update_element: ..."`).

**Pattern 2 -- Not found:** `"{Entity} not found: {identifier}"`
```cpp
throw std::runtime_error("Scalar attribute not found: 'value' in collection 'Items'");
```

**Pattern 3 -- Operation failure:** `"Failed to {operation}: {reason}"`
```cpp
throw std::runtime_error("Failed to open database: " + sqlite3_errmsg(db));
```

No ad-hoc formats in the database core. Downstream layers (C API, bindings) can rely on
consistent error structure. Known exception: the binary/expression subsystem's metadata
validation throws descriptive messages (e.g. `"Number of labels must be positive, got 0"`)
that predate the pattern; new code should use the three patterns.

## Schema Conventions

### Configuration Table (Required)
Every schema must have a Configuration table:
```sql
CREATE TABLE Configuration (
    id INTEGER PRIMARY KEY,
    label TEXT UNIQUE NOT NULL
) STRICT;
```

### Collections
```sql
CREATE TABLE MyCollection (
    id INTEGER PRIMARY KEY AUTOINCREMENT,
    label TEXT UNIQUE NOT NULL,
    -- scalar attributes
) STRICT;
```

### Vector Tables
Named `{Collection}_vector_{name}` with composite PK:
```sql
CREATE TABLE Items_vector_values (
    id INTEGER NOT NULL REFERENCES Items(id) ON DELETE CASCADE ON UPDATE CASCADE,
    vector_index INTEGER NOT NULL,
    value REAL NOT NULL,
    PRIMARY KEY (id, vector_index)
) STRICT;
```

### Set Tables
Named `{Collection}_set_{name}` with UNIQUE constraint:
```sql
CREATE TABLE Items_set_tags (
    id INTEGER NOT NULL REFERENCES Items(id) ON DELETE CASCADE ON UPDATE CASCADE,
    value TEXT NOT NULL,
    UNIQUE (id, value)
) STRICT;
```

### Time Series Tables
Named `{Collection}_time_series_{name}` with a dimension (ordering) column: the first primary-key column after `id` whose name starts with `date_` (e.g., `date_time`), stored as ISO 8601 text (`YYYY-MM-DDTHH:MM:SS`). Any other `date_` column is an ordinary value column:
```sql
CREATE TABLE Items_time_series_data (
    id INTEGER NOT NULL REFERENCES Items(id) ON DELETE CASCADE ON UPDATE CASCADE,
    date_time TEXT NOT NULL,
    value REAL NOT NULL,
    PRIMARY KEY (id, date_time)
) STRICT;
```

### Time Series Files Tables
Named `{Collection}_time_series_files`, singleton table for file path references:
```sql
CREATE TABLE Items_time_series_files (
    data_file TEXT,
    metadata_file TEXT
) STRICT;
```

### Foreign Keys
Always use `ON DELETE CASCADE ON UPDATE CASCADE` for parent references. `validate_schema` enforces
it for every vector, set and time-series table: the table's prefix must name an existing
collection, and its `id` must reference that collection with both actions. Every other foreign
key, in any table, must use `ON UPDATE CASCADE` with `ON DELETE CASCADE` or `ON DELETE SET NULL`
(a `SET NULL` column must be nullable).

## Core API

### Naming Convention
Public Database methods follow `verb_[category_]type[_by_id]`:
- **Verbs:** create, read, update, upsert, delete, get, list, has, query, describe, export, import
- **`_by_id` suffix:** Only for reads where both "all elements" and "single element" variants exist
- **`_by_label` suffix:** Label-addressed counterpart of an id-addressed write. Spelled out in
  **every** layer including the ones that could overload (C++, Julia, Lua) — one name everywhere,
  no type dispatch. The label form resolves and delegates to the id form; it never re-implements it.
- **Singular vs plural:** Type name matches return cardinality (`read_scalar_integers` returns vector, `read_scalar_integer_by_id` returns optional)
- **Examples:** `create_element`, `read_vector_floats_by_id`, `get_scalar_metadata`, `list_time_series_groups`

### Database Class
- Factory methods: `from_schema()`, `from_migrations()` — `DatabaseOptions` (`read_only`, `console_level`, `log_path`) exposed as optional parameters in every binding.
  `from_migrations` with `read_only` applies no migrations and creates no database: it loads the `ui/`
  sidecar for a database with no pending migrations, and throws Pattern 1
  (`... a read-only open cannot apply them`) for one behind them; `from_schema` refuses
  `read_only`. A read-only open creates no default log, but an explicit `log_path` enables one.
  A Sandbox over it cannot write files through Lua file operations; the host's own `export_csv`
  on that handle still writes, as the host asked.
- `validate_migrations(migrations_path)` — validates a migrations directory (up then down) against a
  throwaway in-memory database; no out-parameter, returns nothing. Bound in every layer, including
  Lua (`db:validate_migrations`, db-scoped and sandboxed — see the design decision above). A directory
  with no numbered migration subdirectories is an error here, and so is a round trip that ends with
  tables still standing.
- Transaction control: `begin_transaction()`, `commit()`, `rollback()`, `in_transaction()`
- Dry runs: `begin_dry_run()`, `end_dry_run()`, `in_dry_run()` — one transaction that is always rolled back; while active the three transaction methods above are absorbed (no-ops) so nested callers compose. See the design decision below.
- CRUD: `create_element(collection, element)`, `update_element`, `delete_element`,
  `update_element_by_label(collection, label, element)`,
  `delete_element_by_label(collection, label)`. An empty array clears its group on
  `update_element` / `update_element_by_label` and is skipped by `create_element` (pinned in the
  core by `Database.UpdateElementEmptyArrayClearsRows` and
  `Database.CreateElementWithEmptyArraySkipsSilently`); Lua passes an empty array through as well
  since 0.13.0 (it used to skip it).
- Label-addressed writes: each `_by_label` form resolves the label within the collection
  (`Impl::resolve_label`) and delegates to its id counterpart, so everything past the lookup —
  CASCADE, the attribute writes, the validation — is the id form's. A label is unique per
  collection, not per database. Errors name the step that raised them: the lookup owns the
  Pattern 2 miss (`Element not found: label 'x' in collection 'C'`), while the delegated write
  names the id form (`Cannot update_element: ...`). Passing `label` among the attributes to
  `update_element_by_label` renames the element; the lookup has already run, so the write lands
  on the resolved id.
- Relation updates: `update_relation(collection_from, collection_to, relation_type, id,
  target_label)` and `update_relation_by_label(..., label, target_label)` derive the relation
  column as `lowercase(collection_to) + "_" + relation_type`, verify that it is a foreign key to
  `collection_to`, and write the target label; `std::nullopt` clears the relation. The write
  delegates to `update_element`, so the FK-label resolution and the Pattern 2 missing-id check are
  that method's. This is the scalar-relation writer: a relation that lives in a vector, set, or
  time-series group is a list of targets, so it is written by the group writer that owns it.
  Bound in **every layer**: C++, the C API (a NULL `target_label` clears), Julia, Dart, Python, JS,
  and Lua — where a missing argument also clears, and a non-string one throws.
- Element count: `number_of_elements(collection)` returns the current row count from the
  collection's main table (`COUNT(*)`), not its maximum ID or group-row count. Any table in the
  schema is accepted, so naming a group table reports that table's own row count.
- Scalar/vector/set readers: `read_{scalar,vector,set}_{integers,floats,strings}(collection, attribute)` (+ `_by_id` variants). All the bulk readers return one entry per element, aligned with `read_element_ids` — an element with no group rows is an empty inner vector, never skipped. Every one of them preserves SQL NULLs positionally (`std::optional` / `nothing`/`None`/`null`/`nil`): the scalar readers per element, the vector/set readers per cell. See the two NULL design decisions.
- Whole-group readers: `read_vector_group_by_id()` / `read_set_group_by_id()` — row-shaped
  `vector<map<string, Value>>` over all of a group's value columns, positionally aligned with SQL
  NULL cells preserved (`Value{nullptr}`). One call for a whole group, where zipping the
  per-column `_by_id` readers takes N; both are NULL-correct now that the per-column readers
  preserve cells. C API mirrors `read_time_series_group`'s columnar+mask shape (freed by
  `free_time_series_data`). Julia, Dart, Python and JS all call it and return rows, read from the
  named group's own table in one statement — so, unlike zipping per-column reads, a column name
  another group of the same kind shares cannot pull that group's rows in (see the bulk-reads
  decision). A SQL NULL is `nothing`/`null`/`None`/`null`, a DATE_TIME column is parsed except in
  JS (string datetime surface), and Python adds a synthetic 0-based `vector_index`. Lua does not
  bind them (design decision).
- Whole-group writers: `update_vector_group()` / `update_set_group()` — replace all of an element's
  rows in one **named** group; an empty row list clears it. The write counterpart of the readers
  above, and the unambiguous alternative to passing arrays through `update_element` /
  `create_element`: those route an array **by column name**, so when two groups of a collection
  share a column name (legal — `validate_no_duplicate_attributes` exempts FK columns) the array is
  written to *every* matching table, silently rewriting groups the caller never named. That
  fan-out is pinned by `UpdateElementSharedColumnNameWritesEveryMatchingGroup` and now logs a
  warning (`tests/schemas/valid/relations.sql` shares `parent_ref` across a vector and a set group).
  Prefer the group writers whenever one group is meant. Bound in **every layer**: C++, the C API
  (columnar + per-cell mask, same shape as `update_time_series_group`), Julia, Dart, Python, JS,
  and Lua; `update_vector_group_by_label` / `update_set_group_by_label` are their label-addressed
  forms. Validation lives in the C++ core and is shared by all of them: the caller's columns are
  checked against the group (the **union** of every row's keys, so a column named only in a later
  row is written and an unknown one still throws), `id` / `vector_index` are rejected as
  caller-supplied columns (they are derived, and emitting one would duplicate it in the INSERT
  where SQLite keeps the first occurrence — silently discarding the caller's value), the element id
  must exist (Pattern 2 `Element not found`), and validation precedes the DELETE so a rejected
  write cannot leave a cleared group even when `TransactionGuard` owns no transaction (inside a dry
  run or a caller-owned transaction). A **named column with no rows is an error, not a clear** —
  clearing is "no columns" — so a typo'd column name cannot destroy data; that guard sits in the C
  API decoder (the last layer where column names still exist) and in Lua, and covers
  `update_time_series_group` too.
  *Not yet fixed:* the deep fix for the array fan-out — rejecting `matches.size() > 1` when
  `delete_existing` — is still open. Only `bindings/julia/test/test_helper_maps.jl` depends on the
  fan-out, and via `create_element!` (the non-destructive half), so nothing blocks it; it is a
  breaking behaviour change rather than a bug fix.
- Time series: `read_time_series_group()`, `update_time_series_group()`, `update_time_series_group_by_label()`, `upsert_time_series_row()`, `upsert_time_series_row_by_label()` — group read/update use N typed value columns per group; `upsert_time_series_row` inserts or *patches* a single row by its dimension key (see the patch-semantics decision above). All bindings expose group data **column-oriented** (`{column: [values]}`); updating with no data clears the group. Integer values are accepted for REAL columns (converted on insert). NULL cells round-trip through every layer: the C API carries a per-cell presence mask, the FFI bindings surface null-padded columns (`nothing`/`None`/`null`), and Lua uses plain `nil` holes with the row count taken from the dimension column(s) — see the design decision below.
- Time series row: `read_time_series_row(collection, group, attribute, date_time)` — one value per element using "last non-null value at or before date_time" semantics; null Value for elements with no matching data (bindings surface `nothing`/`null`/`None`/`nil`). Single-dimension groups only: a group with more than one dimension column (every PK column but `id`, e.g. `date_time` + `block`) holds several rows per date, so it throws Pattern 1 `Cannot read_time_series_row: group '<g>' of collection '<c>' has more than one dimension column` even on an empty collection — such a group is read with `read_time_series_group`. The query also filters NULL in its outer join, not only in the latest-date subquery. The C API carries that null as a presence mask (`out_mask`, one entry per element for every data type, freed by `quiver_database_free_mask`), and Julia returns `Vector{Optional{T}}` for every column type.
- Time series files: `has_time_series_files()`, `list_time_series_files_columns()`, `read_time_series_files()`, `update_time_series_files()` — the writer **patches**: only the named columns are written, a named column takes the caller's value (explicit NULL included), an unnamed one keeps its current value (see the design decision above). An empty `update_time_series_files` map still validates the collection and its files table (an unknown collection, or one with no `_time_series_files` table, throws) and then changes nothing — in every layer: the FFI bindings forward it as `count == 0` with NULL or zero-length arrays and never return early.
- Metadata: `get_{scalar,vector,set,time_series}_metadata()` — group metadata is a unified `GroupMetadata` with `dimension_column` (populated for time series, empty for vectors/sets)
- List groups: `list_scalar_attributes()`, `list_vector_groups()`, `list_set_groups()`, `list_time_series_groups()` —
  all four throw Pattern 1 `Cannot <op>: collection not found: <c>` for a name that is not a table (an existing
  collection with no groups of that kind is an empty list), and the `read_vectors_by_id` / `read_sets_by_id`
  composites inherit that throw.
- Query: `query_string/integer/float(sql, parameters = {})` - parameterized, read-only SQL with
  positional `?` placeholders (anything but a read throws `Cannot query: SQL must be read-only; ...`,
  see the design decision). **`Row::get_float` widens an INTEGER value** (the same int64-for-REAL rule as the
  scalar typing policy), so it applies to every float read — `query_float`, `read_scalar_floats`,
  `read_scalar_float_by_id`, `read_vector_floats_by_id`, `read_set_floats_by_id` — not just queries.
  Otherwise `SELECT COUNT(*)` / `SUM(int_col)`, which SQLite answers as INTEGER, and an integer
  stored in a REAL column, all read back as "no value". `query_integer` does **not** narrow a REAL;
  that direction is lossy.
- Schema inspection — **text reports for agents** (both return `std::string`):
  `describe_collection(c)` combines structure, UI metadata (including tooltips), scalar
  null/non-null counts and low-cardinality integer distributions, per-group coverage, and
  foreign keys in both directions. Declarations and statistics share each line, with `; label`,
  `; enum {code: "label"}` and `; tooltip` clauses between them. A scalar FK column reads
  `(INTEGER) references Plant, on delete set null`, with the declared target spelling and a
  clause for each constraint. The referenced collection gets one
  `  Referenced by: Market.plant_id (on delete set null), ...` line right under its header.
  It lists references from `PRAGMA foreign_key_list`, including generated columns and
  group-table references by table name. Only a group's structural `id` link to its owner is
  omitted. The line shows the direct effects of `delete_element`. For each cascade-deleted
  collection, its own `Referenced by` applies next. Enum meanings appear only in `enum {...}`; histograms contain
  numeric codes and counts. `describe()` returns its database/version header followed by the
  exact complete report for every collection, querying statistics for each one. Every sidecar
  clause is present **only when the database was opened via `from_migrations`** (the sole path
  that loads the sidecar) and only for main-table scalars — group columns render bare.
  CSV: `export_csv()`, `import_csv()` with optional enum/date formatting via `CSVOptions`.
  **Export and import are symmetric on foreign keys**: a FK column is written as the referenced
  element's `label` and read back by label (self-references are excluded on both sides, since the
  target rows are the ones being rewritten). Export used to emit the raw integer id, which import
  then rejected — so any table with a relation could not round-trip. Floats are written with
  `std::to_chars` (shortest exact round-trip); `%g` was used first and silently truncated to 6
  significant digits.
  **A scalar `import_csv` makes the collection match the CSV by label, with foreign keys on**: an
  element whose label is in the file is updated in place (its id, group rows and inbound relations
  survive), a new label is inserted, and an element the file omits is deleted exactly as
  `delete_element` would delete it — its group rows cascade away and every relation to it follows
  its `ON DELETE` action (`SET NULL` clears it, `CASCADE` deletes the referencing row, which can be
  an element of another collection). A label may appear only once, and an import whose deletions
  would cascade into an element the CSV keeps (a CASCADE cycle through another collection) is
  refused and rolled back. Import used to switch foreign keys off and delete-then-reinsert every
  row, which orphaned the omitted elements' group rows and left relations pointing at deleted ids.
  Mechanism and ordering: `src/AGENTS.md`.

### Element Class
Builder for element creation with fluent API:
```cpp
Element().set("label", "Item 1").set("value", 42).set("tags", {"a", "b"})
```

### Binary & Expression Subsystems (Julia + Lua)
Binary file I/O (`BinaryFile`, `bin_to_csv`/`csv_to_bin`, `BinaryMetadata`) and lazy arithmetic
expressions over the files (`Expression` DAGs with broadcast, aggregation, and label projection,
materialized via `save()`). A binary file is one `path` + `.parquet` (paths are extensionless in
every layer) that carries its metadata in the footer; a `.toml` exists only beside the `.csv` text
form (`bin_to_csv` writes the pair, `csv_to_bin` reads it) — see the Parquet design decision and
`docs/binary_files.md`. Exposed in Julia
(FFI) and Lua (sol2). `BinaryFile` and `Expression` share the `AbstractExpression` base, so a file
takes every expression operation and method in C++, Lua and Julia; the C API converts a file with
`quiver_expression_from_file()`. Full reference: `src/AGENTS.md`.

### Sandbox Class

`print()` writes one INFO entry to the database's current logger and flushes it immediately.
Arguments use Lua's `tostring` and tab separators; the logger supplies its usual prefix/newline.
Writable databases default to `quiver_database.log`; read-only/in-memory databases default to
console only. A host-provided `log_path` selects the file in every mode. `console_level` filters
only the console. There is no separate sandbox log or output API. The CLI accepts `--log-path`
and uses the same policy (`--log-level info` shows prints on stderr); stdout holds JSON results.
Executes Lua scripts against a database; the `db` userdata exposes the same API surface
(see cross-layer tables below). `run(script, timeout_ms = 0)` returns the script's return value
encoded as **JSON** (empty string if it returned nothing) — every binding passes that string
through verbatim. `timeout_ms > 0` is a soft wall-clock limit (design decision above). The binding
lives in `src/sandbox/`, one file per core file it binds (`database.cpp` and `database_*.cpp`,
named after `src/database*.cpp`), plus `csv.cpp`, `json.cpp`, `xlsx.cpp`, `binary.cpp` and
`expression.cpp`; the layout and its rules are in `src/AGENTS.md`, along with the implementation
notes.

## Cross-Layer Naming Conventions

### Transformation Rules

- **C++ to C API:** Prefix `quiver_database_` to the C++ method name. Example: `create_element` -> `quiver_database_create_element`
- **C++ to Julia:** Same name. Add `!` suffix for mutating operations (create, update, delete). Example: `create_element` -> `create_element!`
- **C++ to Dart:** Convert `snake_case` to `camelCase`. Factory methods use named constructors: `from_schema` -> `Database.fromSchema()`
- **C++ to Python:** Same `snake_case` name. Factory methods are `@staticmethod`. Properties are regular methods (not `@property`). Create/update use `**kwargs`: `create_element("Collection", label="x")`.
- **C++ to JS:** Same camelCase rule as Dart, with `Csv` cased as `exportCsv`/`importCsv`.
- **C++ to Lua:** Same name exactly (1:1 match). Lua has no lifecycle methods (open/close) -- database is provided as `db` userdata by Sandbox.

The rules are mechanical: given any C++ method name, you can derive the equivalent in any layer.

### Representative Cross-Layer Examples

| Category | C++ | C API | Julia | Dart | Lua |
|----------|-----|-------|-------|------|-----|
| Factory | `Database::from_schema()` | `quiver_database_from_schema()` | `from_schema()` | `Database.fromSchema()` | N/A |
| Open existing | `Database(path, options)` | `quiver_database_open()` | `open()` | `Database.open()` | N/A |
| Validate migrations | `Database::validate_migrations()` | `quiver_database_validate_migrations()` | `validate_migrations()` | `Database.validateMigrations()` | `db:validate_migrations()` |
| Transaction | `begin_transaction()` | `quiver_database_begin_transaction()` | `begin_transaction!()` | `beginTransaction()` | `begin_transaction()` |
| Transaction | `commit()` | `quiver_database_commit()` | `commit!()` | `commit()` | `commit()` |
| Transaction | `rollback()` | `quiver_database_rollback()` | `rollback!()` | `rollback()` | `rollback()` |
| Transaction | `in_transaction()` | `quiver_database_in_transaction()` | `in_transaction()` | `inTransaction()` | `in_transaction()` |
| Dry run | `begin_dry_run()` | `quiver_database_begin_dry_run()` | `begin_dry_run!()` | `beginDryRun()` | `begin_dry_run()` |
| Dry run | `end_dry_run()` | `quiver_database_end_dry_run()` | `end_dry_run!()` | `endDryRun()` | `end_dry_run()` |
| Dry run | `in_dry_run()` | `quiver_database_in_dry_run()` | `in_dry_run()` | `inDryRun()` | `in_dry_run()` |
| Create | `create_element()` | `quiver_database_create_element()` | `create_element!()` | `createElement()` | `create_element()` |
| Read scalar | `read_scalar_integers()` | `quiver_database_read_scalar_integers()` | `read_scalar_integers()` | `readScalarIntegers()` | `read_scalar_integers()` |
| Read by Id | `read_scalar_integer_by_id()` | `quiver_database_read_scalar_integer_by_id()` | `read_scalar_integer_by_id()` | `readScalarIntegerById()` | N/A (use composites) |
| Update | `update_element()` | `quiver_database_update_element()` | `update_element!()` | `updateElement()` | `update_element()` |
| Update by label | `update_element_by_label()` | `quiver_database_update_element_by_label()` | `update_element_by_label!()` | `updateElementByLabel()` | `update_element_by_label()` |
| Delete | `delete_element()` | `quiver_database_delete_element()` | `delete_element!()` | `deleteElement()` | `delete_element()` |
| Delete by label | `delete_element_by_label()` | `quiver_database_delete_element_by_label()` | `delete_element_by_label!()` | `deleteElementByLabel()` | `delete_element_by_label()` |
| Update relation | `update_relation()` | `quiver_database_update_relation()` | `update_relation!()` | `updateRelation()` | `update_relation()` |
| Update relation by label | `update_relation_by_label()` | `quiver_database_update_relation_by_label()` | `update_relation_by_label!()` | `updateRelationByLabel()` | `update_relation_by_label()` |
| Element count | `number_of_elements()` | `quiver_database_number_of_elements()` | `number_of_elements()` | `numberOfElements()` | `number_of_elements()` |
| Metadata | `get_scalar_metadata()` | `quiver_database_get_scalar_metadata()` | `get_scalar_metadata()` | `getScalarMetadata()` | `get_scalar_metadata()` |
| List groups | `list_vector_groups()` | `quiver_database_list_vector_groups()` | `list_vector_groups()` | `listVectorGroups()` | `list_vector_groups()` |
| Time series read | `read_time_series_group()` | `quiver_database_read_time_series_group()` | `read_time_series_group()` | `readTimeSeriesGroup()` | `read_time_series_group()` |
| Time series row | `read_time_series_row()` | `quiver_database_read_time_series_row()` | `read_time_series_row()` | `readTimeSeriesRow()` | `read_time_series_row()` |
| Time series upsert row | `upsert_time_series_row()` | `quiver_database_upsert_time_series_row()` | `upsert_time_series_row!()` | `upsertTimeSeriesRow()` | `upsert_time_series_row()` |
| Time series upsert row by label | `upsert_time_series_row_by_label()` | `quiver_database_upsert_time_series_row_by_label()` | `upsert_time_series_row_by_label!()` | `upsertTimeSeriesRowByLabel()` | `upsert_time_series_row_by_label()` |
| Time series update | `update_time_series_group()` | `quiver_database_update_time_series_group()` | `update_time_series_group!()` | `updateTimeSeriesGroup()` | `update_time_series_group()` |
| Time series group update by label | `update_time_series_group_by_label()` | `quiver_database_update_time_series_group_by_label()` | `update_time_series_group_by_label!()` | `updateTimeSeriesGroupByLabel()` | `update_time_series_group_by_label()` |
| Vector group update | `update_vector_group()` | `quiver_database_update_vector_group()` | `update_vector_group!()` | `updateVectorGroup()` | `update_vector_group()` |
| Vector group update by label | `update_vector_group_by_label()` | `quiver_database_update_vector_group_by_label()` | `update_vector_group_by_label!()` | `updateVectorGroupByLabel()` | `update_vector_group_by_label()` |
| Set group update | `update_set_group()` | `quiver_database_update_set_group()` | `update_set_group!()` | `updateSetGroup()` | `update_set_group()` |
| Set group update by label | `update_set_group_by_label()` | `quiver_database_update_set_group_by_label()` | `update_set_group_by_label!()` | `updateSetGroupByLabel()` | `update_set_group_by_label()` |
| Vector group read | `read_vector_group_by_id()` | `quiver_database_read_vector_group_by_id()` | `read_vector_group_by_id()` | `readVectorGroupById()` | N/A (not bound — design decision) |
| Set group read | `read_set_group_by_id()` | `quiver_database_read_set_group_by_id()` | `read_set_group_by_id()` | `readSetGroupById()` | N/A (not bound — design decision) |
| Query | `query_string()` | `quiver_database_query_string()` | `query_string()` | `queryString()` | `query_string()` |
| CSV | `export_csv()` | `quiver_database_export_csv()` | `export_csv()` | `exportCSV()` | `export_csv()` |
| Describe (text) | `describe()` | `quiver_database_describe()` | `describe()` | `describe()` | `describe()` |
| Describe collection | `describe_collection()` | `quiver_database_describe_collection()` | `describe_collection()` | `describeCollection()` | `describe_collection()` |
| CSV file read | N/A | N/A | N/A | N/A | `db:read_csv()` / `db:read_csv_stream()` |
| XLSX file read | N/A | N/A | N/A | N/A | `db:read_xlsx()` / `db:read_xlsx_stream()` |
| JSON file read | N/A | N/A | N/A | N/A | `db:read_json()` |
| CSV file write | N/A | N/A | N/A | N/A | `db:write_csv()` / `w:write_row()` / `w:close()` |

**Binary cross-layer examples (Julia + Lua subsystem):**

| Category | C++ | C API | Julia | Lua |
|----------|-----|-------|-------|-----|
| Open file | `BinaryFile::open_file(path, mode, md?)` | `quiver_binary_file_open_file()` | `open_file(path; mode, metadata=nothing)` | `db:open_file(path, mode, md?)` |
| Close | (destructor) | `quiver_binary_file_close()` | `close!(file)` | `file:close()` |
| Read | `binary_file.read(dims)` | `quiver_binary_file_read()` | `read(file; dims...)` | `file:read(dims, allow_nulls?)` |
| Write | `binary_file.write(data, dims)` | `quiver_binary_file_write()` | `write!(file; data=data, dims...)` | `file:write(data, dims)` |
| Get metadata | `x.get_metadata()` | `quiver_binary_file_get_metadata()` / `quiver_expression_get_metadata()` | `get_metadata(x)` | `x:get_metadata()` |
| Is an expression | `class BinaryFile : public AbstractExpression` | `quiver_expression_from_file()` (copies the path) | `Binary.File <: AbstractExpression` | every operator, `quiver.*` expression function and method takes a file |
| Save | `x.save(path)` | `quiver_expression_save()` | `save(x, path)` | `x:save(path)` |
| Aggregate | `x.aggregate(dim, op, p?)`, `x.aggregate_agents(op, p?)` | `quiver_expression_aggregate()`, `quiver_expression_aggregate_agents()` | `aggregate(x, dim, op, p?)`, `aggregate_agents(x, op, p?)` | `x:aggregate(dim, op, p?)`, `x:aggregate_agents(op, p?)` |
| Select / rename agents | `x.select_agents(labels)`, `x.rename_agents(mapping)` | `quiver_expression_select_agents()`, `quiver_expression_rename_agents()` | `select_agents(x, labels)`, `rename_agents(x, mapping)` | `x:select_agents(labels)`, `x:rename_agents({old=new})` |
| Get file path | `binary_file.get_file_path()` | `quiver_binary_file_get_file_path()` | `get_file_path(file)` | `file:get_file_path()` |
| Bin to CSV | `bin_to_csv()` | `quiver_csv_converter_bin_to_csv()` | `bin_to_csv()` | `db:bin_to_csv(path, aggregate?)` |
| CSV to bin | `csv_to_bin()` | `quiver_csv_converter_csv_to_bin()` | `csv_to_bin()` | `db:csv_to_bin(path)` |
| Metadata from keywords | `BinaryMetadata::from_element()` | `quiver_binary_metadata_from_element()` | `Metadata(; kwargs...)` | `quiver.metadata{kwargs}` |
| Metadata from TOML | `BinaryMetadata::from_toml_content()` | `quiver_binary_metadata_from_toml()` | `from_toml_content()` | `quiver.metadata_from_toml()` |
| Metadata from Element | `BinaryMetadata::from_element()` | `quiver_binary_metadata_from_element()` | `from_element()` | `quiver.metadata_from_element()` |

`x` is a file or an expression; the C API's expression functions take a `quiver_expression_t*`, so
a file goes through `quiver_expression_from_file()` first.

The Lua **expression** surface mirrors Julia's: a binary file is an expression, so a file handle
takes every operator, `quiver.*` expression function and method directly, and
`quiver.expression(f)` still converts one explicitly. Compose with the `+ - * /` operators and unary `-` (metamethods, with
scalar-on-either-side and `file_a + file_b` both supported), unary math via `quiver.abs/sqrt/log/exp`,
element-wise comparisons via `quiver.gt/lt/gte/lte/eq/neq` (free functions — Lua comparison
metamethods can't return an `Expression`; produce `1.0`/`0.0`, NaN operand → NaN), boolean logic
via the `&` / `|` / `~` operators (bitwise metamethods, since `and`/`or`/`not` are Lua keywords;
nonzero is true, unitless result, NaN propagates), `quiver.ifelse(cond, then, else)`, and the
methods, on `x` a file or an expression: `x:aggregate(dim, op[, p])` /
`x:aggregate_agents(op[, p])` / `x:select_agents(labels)` / `x:rename_agents({old=new})` /
`x:save(path)` / `x:get_metadata()` (a file's is its handle's metadata; saving from a file reads it
by path and leaves the handle open). A wrong operand raises `Cannot <op>: operand must be an
expression or a binary file, got <type>`; extra arguments to a `quiver.*` expression function or a
directly called operator metamethod raise `Cannot <op>: too many arguments (expected N, got M)`,
and the methods ignore extra arguments like every other method. Aggregation `op` is a **string**
(`"sum"/"mean"/"min"/"max"/"percentile"`) — Lua has no enums, mirroring JS's string-based surface.
Lua file I/O is db-scoped (`db:open_file`, `db:bin_to_csv`, `db:csv_to_bin`) and `save` paths, on
a file or an expression, are sandboxed to the database directory (see Design Decisions).

### Binding-Only Convenience Methods

The bindings provide additional convenience methods that compose core operations. These have no direct C++ or C API counterpart. (JS deliberately keeps a string-based datetime surface — no DateTime wrappers.)

**DateTime wrappers (Julia, Dart, and Python):**

|             Julia              |           Dart            |             Python             |                 Wraps                  |
| ------------------------------ | ------------------------- | ------------------------------ | -------------------------------------- |
| `read_scalar_date_times`       | `readScalarDateTimes`     | `read_scalar_date_times`       | string scalar bulk read + date parsing |
| `read_scalar_date_time_by_id`  | `readScalarDateTimeById`  | `read_scalar_date_time_by_id`  | string read + date parsing             |
| `read_vector_date_times`       | `readVectorDateTimes`     | `read_vector_date_times`       | string vector bulk read + date parsing |
| `read_vector_date_times_by_id` | `readVectorDateTimesById` | `read_vector_date_times_by_id` | string vector read + date parsing      |
| `read_set_date_times`          | `readSetDateTimes`        | `read_set_date_times`          | string set bulk read + date parsing    |
| `read_set_date_times_by_id`    | `readSetDateTimesById`    | `read_set_date_times_by_id`    | string set read + date parsing         |
| `query_date_time`              | `queryDateTime`           | `query_date_time`              | string query + date parsing            |

The three parsers (`string_to_date_time`, `stringToDateTime`, `_parse_datetime`) each gate their
input to the core's DATE_TIME grammar — `YYYY-MM-DD` optionally plus `THH:MM:SS` or ` HH:MM:SS`,
fixed-width, year `0001`-`9999`, a real calendar day — and reject anything else with a locally
crafted message naming `collection.attribute`, the boolean-wrapper rule. **They must accept exactly
the same set**: that intersection is what the core's write gate exists to guarantee, and each host
parser is wider than it in a different direction (Julia fills missing trailing components, Python's
`fromisoformat` and Dart's `DateTime.parse` take `Z`/offset forms, and Dart additionally rolls an
out-of-range field over rather than rejecting it). The write gate only fires on `date_`-prefixed
columns, so a plain `TEXT` column is the path by which a non-conforming value reaches a reader.
Like the boolean family, all of them return one entry per element, aligned with
`read_element_ids`, and all preserve NULLs positionally — the scalar readers per element, the
vector/set readers per cell.

**Boolean wrappers (Julia, Dart, Python, and JS):**

| Julia | Dart | Python | JS | Wraps |
|-------|------|--------|----|-------|
| `read_scalar_booleans` | `readScalarBooleans` | `read_scalar_booleans` | `readScalarBooleans` | integer scalar bulk read + strict 0/1 conversion |
| `read_scalar_boolean_by_id` | `readScalarBooleanById` | `read_scalar_boolean_by_id` | `readScalarBooleanById` | integer scalar by-id read + strict 0/1 conversion |
| `read_vector_booleans` | `readVectorBooleans` | `read_vector_booleans` | `readVectorBooleans` | integer vector bulk read + strict 0/1 conversion |
| `read_vector_booleans_by_id` | `readVectorBooleansById` | `read_vector_booleans_by_id` | `readVectorBooleansById` | integer vector by-id read + strict 0/1 conversion |
| `read_set_booleans` | `readSetBooleans` | `read_set_booleans` | `readSetBooleans` | integer set bulk read + strict 0/1 conversion |
| `read_set_booleans_by_id` | `readSetBooleansById` | `read_set_booleans_by_id` | `readSetBooleansById` | integer set by-id read + strict 0/1 conversion |
| `query_boolean` | `queryBoolean` | `query_boolean` | `queryBoolean` | integer query + strict 0/1 conversion |

**Composite read helpers (all five bindings):**

|        Julia         |       Dart        |        Python        |         Lua          |        JS         |                 Wraps                  |
| -------------------- | ----------------- | -------------------- | -------------------- | ----------------- | -------------------------------------- |
| `read_scalars_by_id` | `readScalarsById` | `read_scalars_by_id` | `read_scalars_by_id` | `readScalarsById` | `list_scalar_attributes` + typed reads |
| `read_vectors_by_id` | `readVectorsById` | `read_vectors_by_id` | `read_vectors_by_id` | `readVectorsById` | `list_vector_groups` + typed reads     |
| `read_sets_by_id`    | `readSetsById`    | `read_sets_by_id`    | `read_sets_by_id`    | `readSetsById`    | `list_set_groups` + typed reads        |
| `read_element_by_id` | `readElementById` | `read_element_by_id` | `read_element_by_id` | N/A               | scalars + vectors + sets merged        |

**Relation map helpers (Julia only):** `bindings/julia/src/helper_maps.jl` provides
`scalar_relation_map` / `set_relation_map`, which derive the FK column name from the naming
convention (`lowercase(collection_to) * "_" * relation_type`) and map each element to the
positional index of its related element. A documented Julia-only convenience for PSR's
modeling tooling — a deliberate exception to the thin-bindings rule, kept in the binding
because only Julia consumers use it.

**Transaction block wrappers (Julia, Dart, Python, JS, and Lua):**

| Julia | Dart | Python | JS | Lua | Wraps |
|-------|------|--------|----|-----|-------|
| `transaction(db) do db...end` | `db.transaction((db) {...})` | `with db.transaction():` | `db.transaction((db) => ...)` | `db:transaction(function(db)...end)` | begin + fn + commit/rollback |
| `dry_run(db) do db...end` | `db.dryRun((db) {...})` | `with db.dry_run():` | `db.dryRun((db) => ...)` | `db:dry_run(function(db)...end)` | begin_dry_run + fn + end_dry_run |

The JS pair is synchronous only (every FFI call is): a Promise-returning `fn` would commit or end
the dry run before its awaited work ran.

**Scoped resource factories (Julia and Python — no Dart/JS equivalent):** the four bindings sit in
three shapes and the divergence is not yet resolved. Julia has callback-first overloads for `do`
syntax on `Database` (`open`, `from_schema`, `from_migrations`) and `Binary.File` (`open_file`);
Python has `with` on `Database` and `Sandbox`; Dart and JS have neither. All of them wrap
`open + fn + close`. Two caveats hold wherever a scoped form exists: a `Sandbox` borrows its
`Database` (raw `Database&` in `src/sandbox/sandbox.cpp`) and must not outlive the block, and an
uncommitted transaction still open at the block's exit is rolled back by the close.
