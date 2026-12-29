# CI & Release Pipeline (`.github/`)

Versioning rule (CMakeLists.txt is the source of truth, `scripts/assert_version.py` checks the
five manifests) lives in the root `AGENTS.md`.

## Workflow Inventory

The `bun-test` matrix runs `bun run typecheck` unconditionally after dependency installation,
before either platform's native tests. The strict check compiles the actual JS binding source.

| Workflow | Trigger | Purpose |
|---|---|---|
| `ci.yml` | push/PR to master | Build matrix (ubuntu/ubuntu-arm/windows/macos × Release/Debug) + ctest + artifact upload; four coverage jobs uploading to Codecov (through the `codecov` composite action) with flags `cpp`, `julia`, `dart`, `python`; plus `clang-format` check (22.1.8 wheel via `uvx`), `actionlint`, and a `bun-test` matrix (ubuntu+ubuntu-arm+windows) whose `ubuntu-24.04` leg uploads flag `js` |
| `bump-version.yml` | `workflow_dispatch` / `workflow_call` (`part`: major/minor/patch) | Runs `scripts/assert_version.py bump <part>` and opens a PR with the five manifests rewritten (see below) |
| `publish.yml` | `workflow_dispatch` (`bump`: patch/minor/major; default patch) | Release orchestrator with reusable Bump Version (see below) |
| `publish-s3.yml` | `workflow_dispatch` (usually from publish.yml) | Builds native libs for `linux-x86_64`, `linux-aarch64`, `macos-aarch64`, `windows-x86_64` and stages them on S3 (via `scripts/ci/native_s3.sh upload`) |
| `publish-julia.yml` | `workflow_dispatch` | Mirrors `bindings/julia` into psrenergy/Quiver.jl (see below) |
| `publish-python.yml` | push/PR to master + `workflow_dispatch` | cibuildwheel on a ubuntu+ubuntu-arm+windows+macos matrix (targets in `bindings/python/AGENTS.md`); validates wheel contents and tests bundled loading before pytest; the PyPI publish job runs only on `workflow_dispatch` and requires all four platform wheels (trusted publishing, `skip-existing: true`, `environment: pypi`) |
| `publish-js.yml` | `workflow_dispatch` | npm publish with bundled native libs (see below) |

**The `build` job cross-checks the binary files with pyarrow and DuckDB.** On its two
`ubuntu-24.04` legs (Release and Debug), right after `ctest`, one step runs
`pip install --quiet pyarrow duckdb` and `python3 tests/fixtures/check_parquet.py`: `quiver_cli`
writes three files and pyarrow and DuckDB read every row back (dimension columns, labels,
bit-exact values, row groups, a filter on a rewritten cell). Quiver's own reader takes offsets from
the footer and reads raw doubles, so the C++ suites pass whatever the other columns hold; this step
is the only check of them. The script finds `build/bin/quiver_cli` itself, and system `pip` works
for the reason given under the Codecov note below. pyarrow and duckdb are unpinned. pyarrow is the
same Arrow parquet code Quiver writes through, so DuckDB is the only reader here that shares none
with the writer. The step runs on Linux only: the files the Windows and macOS builds of Arrow
write are checked by no CI job (locally:
`uv run --with pyarrow --with duckdb python tests/fixtures/check_parquet.py`, last run on Windows
Debug).

The Python publish gate quotes its required glob patterns and counts matching files in an
array under `nullglob`. Do not use `ls` to detect missing matches: an unmatched glob disappears,
so `ls` would list the current directory and report success.

**Codecov uploads send exactly the one file they name.** Every upload goes through
`.github/actions/codecov`, which sets `disable_search: true` (and `fail_ci_if_error: true`); the C++
one also passes `plugins: noop`. With the defaults, the CLI runs
its gcov plugin over every `.gcno` in `build/` and adds whatever else its search finds, which put
all of `tests/*.cpp` into the report behind lcov's `--remove` filter (62% of the measured lines,
reading 96.7% where the source was at 93.6%). Two related traps: in `codecov.yml`, `dir/**/*`
compiles to a regex that needs a subdirectory and never matches `dir`'s own files, so write `dir/`
(check with `curl -X POST --data-binary @codecov.yml https://codecov.io/validate`). And Bun 1.3
reports test files in coverage despite its docs, so `bindings/js/bunfig.toml` sets
`coverageSkipTestFiles` explicitly.

**Codecov uploads install the CLI from PyPI** (`use_pypi: true` on every step). By default the
action downloads the binary from `cli.codecov.io`. When that host started failing TLS handshakes
(October 2026), every coverage job went red even though all its tests passed. `use_pypi` makes the
action `pip install codecov-cli` and skip the GPG check of the downloaded binary, so integrity now
rests on PyPI's TLS. No setup step is needed: GitHub's Ubuntu 24.04 image sets
`break-system-packages = true` in `/etc/pip.conf`.

**`ci.yml` pins `ubuntu-24.04`.** `ubuntu-latest` becomes Ubuntu 26.04 (actions/runner-images#14748),
whose GCC 15 fails the test build on standard headers we only got transitively; fix those before
unpinning. The publish workflows keep `ubuntu-latest`: their Linux libs build in pinned manylinux images.

Composite actions in `.github/actions/`:
- `build-cpp` — configure/build the core + C API with a FetchContent source cache. The cache key
  includes a **toolchain fingerprint** (default CMake generator): FetchContent subbuilds pin the
  generator in their CMakeCache, so restoring a `_deps` cache built under a different default
  generator (e.g. windows-latest moving VS 17 → 18) fails configure. Every key also carries
  `runner.arch`: `ubuntu-24.04` and `ubuntu-24.04-arm` both report `runner.os == Linux`, and a
  restored cache of the other arch's `_deps` sub-builds / sccache objects breaks the build.
  **Used by macOS/Windows only in `publish-s3.yml`** (`if: runner.os != 'Linux'`); `ci.yml` still
  uses it for all three OSes, in every job that loads the native library except `dart-coverage`,
  whose `dart test` builds the library through the Dart hook (`bindings/dart/hook/build.dart`) and
  never reads `build/`. Do not add it back.
  **Apache Arrow is outside that cache.** It is built by `ExternalProject` into `build/arrow/`
  (root `AGENTS.md`, "Build System"), not `build/_deps`, so every job that builds the core
  downloads Arrow and its bundled dependencies (Boost's tarball is the large one) and compiles
  them — 7 minutes of Arrow alone on a 14-core Windows machine, more on a 4-core runner. The sccache
  launcher is forwarded to Arrow, so a warm sccache covers the compile but not the downloads or
  Arrow's configure. Do not add `build/arrow` to the cache path: a Debug tree is about 3 GB.
  No CI job has run with it yet, so the real cost per job is not measured. About 21 jobs per pull
  request build the core (`ci.yml`: 8 `build` legs, the coverage jobs, 3 `bun-test`, the Dart hook;
  `publish-python.yml`: 4 wheel builds), and the Windows legs (Visual Studio generator), the Dart
  hook and cibuildwheel have no compiler launcher. Open: caching only the install prefix
  (`build/arrow/<Config>`, about 650 MB for MSVC Debug) would need `quiver_add_arrow()` to accept a
  prebuilt prefix, keyed on everything that changes the build (the function's arguments, not just
  the version), or a stale Arrow links silently.
  **The Arrow pin is tied to GCC 11 compiling it.** Arrow documents GCC 12 as its Linux floor, and
  `scripts/build_native_linux.sh` builds the published x86_64 natives with devtoolset-11 in
  manylinux2014 (the newest GCC that image offers; a newer image breaks the script's glibc 2.17
  gate). 27.0.0 compiled there in a manual run of the same image and flags; the script itself,
  with its patchelf and portability-gate steps, has not been run with Arrow. Run `publish-s3`'s
  Linux legs before merging an Arrow bump.
- `codecov` — the one `codecov/codecov-action` step every coverage job uploads through: inputs
  `files`, `flags`, `plugins` (empty = the CLI's default set) and `token` (a composite action
  cannot read `secrets`, so the caller passes `secrets.CODECOV_TOKEN`).

**glibc floor for the published Linux native libs (`publish-s3.yml`):** the `linux-x86_64` native
libs are NOT built via `build-cpp` on a bare `ubuntu-latest` runner — that binds `GLIBC_2.28`..`2.34`
symbols (libm math, `stat`, the pthread/dlopen libc merge) and fails on old systems like Amazon
Linux 1 = glibc 2.17 (Julia's own floor). Instead they are built inside the **manylinux2014** image
(CentOS 7 → **glibc 2.17**, **GCC 11** → `GLIBCXX_3.4.29`) — the same image family the Python wheels
build in — by **`scripts/build_native_linux.sh`**, a single script the CI job and a developer run
identically (`bash scripts/build_native_linux.sh`; it only needs Docker, so it also works on a Windows
dev box via Docker Desktop). It uses **`docker run`, not a job-level `container:`**: the runner's
Node20 actions (`checkout`, `upload-artifact`) and the `docker` CLI run on the host, and Node20 can't
start inside a glibc-2.17 image (`actions/checkout#1590`). The image is **pinned by digest** so the
toolchain/cmake/glibc floor can't drift. **GCC 11 (devtoolset-11) is required**: the core uses C++20
`<chrono>` calendar types (`year_month_day`/`hh_mm_ss`/`sys_days`) that GCC 10 lacks — and CentOS 7's
SCL caps at GCC 11, which keeps GLIBCXX ≤ the **3.4.30** ceiling Julia's bundled libstdc++ provides
(this is a plain S3 artifact — no `CompilerSupportLibraries_jll` at load time, so libstdc++ is whatever
Julia bundles; GCC 13 → `3.4.32` would fail to load). The script builds into `build/manylinux-<arch>/`, runs `patchelf --set-rpath '$ORIGIN'`
on `libquiver_c.so` so it finds `libquiver.so.0` as a sibling in the flat ship layout, dereferences the
version symlinks into real files (matching the old `cp -L`), and runs the portability gate
in-container (fails unless glibc ≤ 2.17, GLIBCXX ≤ 3.4.30, both libs dynamically linked to
`libstdc++.so.6`, and `libquiver_c.so` carries an `$ORIGIN` rpath). libstdc++ stays **dynamic** — never
static-link (the C API catches C++-core exceptions by type across the `libquiver.so` →
`libquiver_c.so` boundary, and two static copies under `-fvisibility=hidden` would break that; this
also rules out zig/libc++ static toolchains). The three files land in `build/manylinux-<arch>/lib/` exactly as
the downstream `upload-s3` job + `scripts/ci/native_s3.sh` expect. Feeds both the Julia and JS/npm
native libs (shared S3 staging). macOS/Windows still use `build-cpp` (gated `if: runner.os !=
'Linux'`) — only Linux needs the old-glibc image.

**Portability checks consume all `objdump` output.** Use `grep ... >/dev/null`, not `grep -q`:
the script enables `pipefail`, and an early-exiting grep can give `objdump` SIGPIPE (exit 141),
falsely reporting a missing dependency or rpath. Keep `pipefail` so real producer errors still fail.

**`linux-aarch64` (e.g. DGX Spark) has a glibc 2.28 floor, not 2.17:** `bash
scripts/build_native_linux.sh aarch64` runs on the `ubuntu-24.04-arm` hosted runner inside
**manylinux_2_28_aarch64** (AlmaLinux 8, also pinned by digest). manylinux2014 cannot serve it: CentOS 7's
aarch64 SCL stops at devtoolset-10, and GCC 10 lacks the `<chrono>` calendar. The gcc-toolset there
links newer libstdc++ symbols statically (`libstdc++_nonshared`), so GLIBCXX stays at the system's 3.4.25
and the same gate passes with the glibc check at 2.28 — the floor the Python wheels already ship with.

> **Why not the alternatives** (settled 2026-07-24): BinaryBuilder.jl also reaches 2.17 without Docker,
> but pulls the whole Julia + compiler-shard stack and can't run on a Windows dev box (local
> reproducibility was a requirement). A symbol-versioning `-include` CMake flag *cannot* reach 2.17 on
> current runners: `stat`@2.33 and `__libc_single_threaded`@2.32 have no older symbol version to
> redirect to, and the glibc-2.31 (ubuntu-20.04) hosted runners that used to dodge them are retired. A
> self-built crosstool-NG toolchain just reimplements the cross-toolchain with more maintenance.
> manylinux is the simplest robust option that also reproduces locally.


The publish workflows read the version by inlining `python3 scripts/assert_version.py` directly, and
`bump-version.yml` writes it with `scripts/assert_version.py bump <part>`. Only `main()` in that
script prints to stdout, so both the no-arg and the `bump` form emit the bare version and nothing
else — everything the callers `$( )` depend on.
The child publish workflows take no `version` input: each resolves it from its checkout via
`scripts/assert_version.py`; `ref` is their only override.

## Release Pipeline

Publish releases its triggering commit while preparing a version-bump PR for a future release:

- `bump-version.yml` (`workflow_dispatch` or reusable `workflow_call`, `part` =
  `major`/`minor`/`patch`; patch is the hotfix case) runs
  `python3 scripts/assert_version.py bump <part>` on master and opens a
  `bump-version/<version>` PR via `peter-evans/create-pull-request` on the default `GITHUB_TOKEN`.
  It rewrites only the five manifests `assert_version.py` owns — `CHANGELOG.md`'s
  `## [x.y.z] — unreleased` heading and compare link stay manual. It guards on the resolved
  version's shape and refuses a version whose tag already exists (the same collision `publish.yml`
  would otherwise reject at release time). Deliberately does **not** dispatch `publish.yml`.
  Two prerequisites that live in repo settings, not YAML: *Allow GitHub Actions to create and
  approve pull requests* must be enabled (Settings → Actions → General) or the PR step 403s, and a
  `GITHUB_TOKEN`-authored PR cannot trigger `ci.yml`'s `pull_request` run, so the bump PR arrives
  with no checks (fine for a five-string diff; a PAT in `token:` is the only fix if master ever
  requires status checks).
- `publish.yml` has a `bump` dropdown (`patch`/`minor`/`major`, default `patch`). Every run calls
  `bump-version.yml` directly as a reusable workflow with the selected `part`; it still checks
  out `master`. The calling job grants `contents: write` and `pull-requests: write`, and the
  reusable workflow receives `github.token` automatically. The bump job and version-resolution
  job run independently: the PR does not change the version or commit being published, and a
  bump failure does not block the release jobs. Merge the PR before a future Publish run to
  release its version.
  Every release checkout pins `github.sha`, and there is no explicit version input: the tag
  must equal what the source declares. The release path resolves the version via
  `scripts/assert_version.py` + assert tag `v<version>` is absent or already at the release sha →
  dispatch `publish-s3.yml` and wait → create tag + GitHub release (`ncipollo/release-action`,
  `skipIfReleaseExists`) → dispatch `publish-julia.yml` / `publish-python.yml` / `publish-js.yml`
  **in parallel on the new tag** and wait for all three (one `publish-bindings` matrix job,
  `fail-fast: false` so one failing publish does not cancel the other two).
- The four child publish workflows are dispatched as top-level `workflow_dispatch` runs via
  `scripts/ci/dispatch_workflow.sh`
  (dispatch → correlate run id by workflow+ref+created-after → poll to completion), NOT as
  `workflow_call` reusable workflows: npm and PyPI trusted publishing validate the **top-level
  workflow filename** from the OIDC claims, so `publish-js.yml`/`publish-python.yml` must stay
  top-level. `gh workflow run` with `GITHUB_TOKEN` works (`workflow_dispatch` is an explicit
  exception to "GITHUB_TOKEN events don't trigger workflows"; needs `actions: write`).
- Dispatching the bindings on the tag pins them to the release commit and gives `publish-python`
  a per-release concurrency group (its `cancel-in-progress: true` can't be tripped by a master
  push mid-publish). The `npm`/`pypi` environments must keep deployment branch policy
  "No restriction" (or allow `v*` tags) or tag-dispatched publishes get rejected.
- The release steps are idempotent when rerunning the same commit: tag assert passes (same
  sha), S3 overwrites the same keys, release creation is skipped, the Julia PR branch is
  force-updated, PyPI uses `skip-existing: true`, npm hits the `npm view` guard.

## Julia Publishing (Quiver.jl mirror)

- `bindings/julia/` is the **canonical** Julia package and the *single source of truth*; the
  published `psrenergy/Quiver.jl` is a **full generated mirror** (never hand-edit it — develop
  only in `bindings/julia`). It is a plain S3-artifact package in General (no `Quiver_jll`, no
  Yggdrasil). The `publish-julia.yml` workflow downloads the native libs from S3 (staged by
  `publish-s3.yml`), runs `scripts/julia/generate_artifacts.jl` (tar → S3 upload →
  `Artifacts.toml`), then **wipes the mirror (keeping only its `.git/`) and copies the entire
  `bindings/julia` tree into it** — `src/`, `test/`, `.github/` (the mirror's `CI.yml`/`TagBot.yml`
  live here, dormant in the monorepo since nested workflows don't run), `README.md`, `.gitignore`,
  `.gitattributes`, `LICENSE`, and the verbatim `Project.toml` (the
  binding shares Quiver.jl's UUID). It then copies the real test schemas from repo-root
  `tests/schemas/` into the mirror's `test/schemas/` (no schemas live in `bindings/julia`;
  `test/fixture.jl` resolves the schema dir at runtime), overlays the generated
  `Artifacts.toml`, and opens a PR to `Quiver.jl`. Only `Manifest.toml` is excluded (gitignored).
  Because it's a full mirror, the PR surfaces a **delete** for anything in Quiver.jl not present
  in `bindings/julia`, so any file the mirror needs (extra workflows, docs) must live in
  `bindings/julia`. The job runs on a `[self-hosted, linux]` runner whose ambient IAM role grants
  S3 write (no AWS key secrets); it requires the `QUIVER_JL_TOKEN` secret for the cross-repo PR.
- **Windows artifact gotcha:** `generate_artifacts.jl` `chmod 0o755`s the staged libs before
  tarring — Windows DLLs **must be executable in the artifact**, or Pkg's Windows extraction
  yields an NTFS ACL without execute and `LoadLibrary` fails with "Access is denied" (Linux `.so`
  load ignores the bit, so the symptom is Windows-only).
- **macOS artifact gotchas** (Apple-Silicon-only, `macos-aarch64`): (1) dyld resolves dependent
  dylibs **filesystem-first** — no Linux-style SONAME matching against already-loaded images — so
  the artifact ships libquiver ONLY under its install name `libquiver.0.dylib` (the `.0` tracks
  SOVERSION = major version); a second `libquiver.dylib` copy in the same dir could be loaded as
  a duplicate image (duplicated static state, e.g. the binary write registry). `libquiver_c.dylib`
  gets an `@loader_path` rpath via `install_name_tool` in `publish-s3.yml`. (2) `install_name_tool`
  invalidates the ad-hoc linker signature and arm64 macOS SIGKILLs `dlopen` of unsigned code, so
  the workflow re-signs with `codesign --force --sign -` — that step is load-bearing. (3) The
  mirror's `CI.yml` passes no `arch` to setup-julia (runner-native: x64 on ubuntu-latest/windows,
  aarch64 on ubuntu-24.04-arm/macos-latest); x64 Julia on an arm64 mac runs under Rosetta and would not match the
  `arch = "aarch64"` Artifacts.toml entry.

## npm Publishing (JS)

`publish-js.yml` downloads native libs from S3 into
`libs/{linux-x86_64,linux-aarch64,macos-aarch64,windows-x86_64}/` (the download fails on any missing
file), asserts every downloaded file is in a throwaway `npm pack` tarball via `tar -tzf`
(format-independent; npm roots entries under `package/`) — the workflow keeps no list of its own, so
`native_s3.sh`'s `files_for` is the only one — then
publishes with **`npm publish --loglevel verbose` via `actions/setup-node`** using **npm
Trusted Publishing (OIDC)** — `permissions: id-token: write`, no stored token; npm packs inline
so the published artifact carries the deterministic, asserted file set. setup-node uses
`package-manager-cache: false` (it caches by default; the Bun project has no
`package-lock.json`). Verbose logging is load-bearing: npm logs the OIDC exchange result only at
that level — a failed exchange silently falls back to token auth (setup-node's `NODE_AUTH_TOKEN`
placeholder) and dies with a misleading E404 on the PUT. Requires a trusted publisher configured
on npmjs.com (GitHub Actions · `psrenergy/quiver` · workflow `publish-js.yml` · environment
`npm`) and npm ≥ 11.5.1 (ensured via `npm install -g npm@latest` on Node 24). Bun can't do OIDC
trusted publishing yet (bun#24855→#15601), so the publish job uses npm; the binding + tests
remain 100% Bun. A standalone re-dispatch of an already-published version is skipped via an
`npm view` guard.
