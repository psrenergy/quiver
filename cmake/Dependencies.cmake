include(FetchContent)

# SQLite via FetchContent (PSR's maintained fork of the archived sjinks/sqlite3-cmake)
# Built thread-safe (serialized). FORCEd because option() will not override a stale cache entry,
# and builds configured before the fork flipped its default would silently stay at 0.
set(sqlite3_ENABLE_THREADSAFE ON CACHE BOOL "" FORCE)
FetchContent_Declare(sqlite3
    GIT_REPOSITORY https://github.com/psrenergy/sqlite3-cmake.git
    GIT_TAG v3.53.4
)
FetchContent_MakeAvailable(sqlite3)

# toml++ for TOML parsing
FetchContent_Declare(tomlplusplus
    GIT_REPOSITORY https://github.com/marzer/tomlplusplus.git
    GIT_TAG v3.4.0
)
FetchContent_MakeAvailable(tomlplusplus)

# JSON reads in Sandbox. Header-only and build-only: no new runtime libraries or installed headers.
set(JSON_BuildTests OFF CACHE BOOL "" FORCE)
set(JSON_Install OFF CACHE BOOL "" FORCE)
set(JSON_SystemInclude ON CACHE BOOL "" FORCE)
FetchContent_Declare(nlohmann_json
    URL https://github.com/nlohmann/json/releases/download/v3.12.0/json.tar.xz
    URL_HASH SHA256=42f6e95cad6ec532fd372391373363b62a14af6d771056dbfc86160e6dfff7aa
)
FetchContent_MakeAvailable(nlohmann_json)

# spdlog for logging
if(WIN32)
    set(SPDLOG_WCHAR_FILENAMES ON CACHE BOOL "" FORCE)
endif()
FetchContent_Declare(spdlog
    GIT_REPOSITORY https://github.com/gabime/spdlog.git
    GIT_TAG v1.17.0
)
FetchContent_MakeAvailable(spdlog)

# Lua 5.4.8 via lua-cmake wrapper
# NOTE: lua-cmake v5.4.8.0 has no switch to skip the lua/luac binaries. The
# LUA_BUILD_INTERPRETER and LUA_BUILD_COMPILER options previously set here do not exist
# upstream and were silently doing nothing. Its lua_bin/luac_bin are unconditional
# add_executable()s in the `all` target, so a plain `cmake --build build` DOES build two
# binaries this project never uses (~550 KB) -- only the Dart hook escapes that, by asking for
# the `quiver`/`quiver_c` targets explicitly. Do not "fix" that with
# `set_target_properties(lua_bin luac_bin PROPERTIES EXCLUDE_FROM_ALL YES)`: lua-cmake installs
# both unconditionally, so `cmake --install` then dies with "file INSTALL cannot find .../lua"
# and takes the scikit-build-core wheel build with it (which is also why pyproject.toml's
# `wheel.exclude = ["bin", "lib", "include", "share"]` is load-bearing -- those are the four
# directories lua-cmake writes into). Excluding them properly needs
# `FetchContent_Declare(... EXCLUDE_FROM_ALL)`, which is CMake >= 3.28; the project floor is 3.26.
set(LUA_TESTS "None" CACHE STRING "" FORCE)
# Skips the find_package(Readline)/find_package(Editline) probes, which exist only to give
# lua_bin a line editor. Unlike the LUA_BUILD_* options named above, this one does exist upstream.
set(LUA_LINE_EDITOR "None" CACHE STRING "" FORCE)
FetchContent_Declare(lua
    GIT_REPOSITORY https://gitlab.com/codelibre/lua/lua-cmake.git
    GIT_TAG lua-cmake/v5.4.8.0
)
FetchContent_MakeAvailable(lua)

# sol2 for Lua C++ bindings
FetchContent_Declare(sol2
    GIT_REPOSITORY https://github.com/ThePhD/sol2.git
    GIT_TAG v3.5.0
)
FetchContent_MakeAvailable(sol2)

# csv-parser for streaming, quoting-correct CSV reads: the only CSV library in the repo, behind
# src/csv/csv_read.cpp (Lua db:read_csv / db:read_csv_stream, and Database::import_csv).
# Upstream defaults are ON/OFF/ON/ON respectively; all four are FORCEd the other way, before
# FetchContent_MakeAvailable:
#   CSV_ENABLE_THREADS=OFF -- with threads off, the read window is a single unmultiplied chunk
#     (src/csv/csv_read.cpp never calls format.chunk_size(...)), which is what keeps the memory
#     window from scaling with the host's CPU count. If this is ever turned back on,
#     format.threading(false) must be added in src/csv/csv_read.cpp to preserve that guarantee.
#   CSV_NO_SIMD=ON -- with SIMD on, csv-parser adds a PUBLIC /arch:AVX2 (or -mavx2) compile
#     option that would propagate into `quiver` itself and SIGILL on pre-AVX2 x86 for every
#     shipped PyPI wheel, npm native, Julia artifact and S3 binary. Do not turn this back on.
#   CSV_BUILD_PROGRAMS=OFF / CSV_BUILD_TESTS=OFF -- this project only needs the library target.
# GIT_SHALLOW (used by no other dependency here) because this checkout is by far the largest:
# 230 MB, of which 69 MB is history nothing reads. GIT_TAG is a tag, so the shallow fetch resolves.
FetchContent_Declare(csv_parser
    GIT_REPOSITORY https://github.com/vincentlaucsb/csv-parser.git
    GIT_TAG 5.3.0
    GIT_SHALLOW TRUE
)
set(CSV_ENABLE_THREADS OFF CACHE BOOL "" FORCE)
set(CSV_NO_SIMD ON CACHE BOOL "" FORCE)
set(CSV_BUILD_PROGRAMS OFF CACHE BOOL "" FORCE)
set(CSV_BUILD_TESTS OFF CACHE BOOL "" FORCE)
FetchContent_MakeAvailable(csv_parser)
# `csv_no_simd` duplicates all nine of `csv`'s sources; nothing links it, and csv-parser declares
# no install()/export() rules for it, so excluding it from `all` is safe here. This is NOT the
# same situation as the lua-cmake EXCLUDE_FROM_ALL warning above -- that one is about lua-cmake's
# own install() rules -- so do not delete this line by analogy with that comment.
set_target_properties(csv_no_simd PROPERTIES EXCLUDE_FROM_ALL YES)

# XLSX reads in Sandbox. Scope BUILD_SHARED_LIBS so the workbook reader and its
# pinned miniz/pugixml/nowide dependencies add no runtime DLLs to shipped bindings.
function(quiver_fetch_openxlsx)
    set(BUILD_SHARED_LIBS OFF)
    # miniz 3.0.2 declares an old policy floor; CMake 4 needs this compatibility override.
    set(CMAKE_POLICY_VERSION_MINIMUM 3.5)
    set(FORCE_FETCH_ALL ON)
    set(OPENXLSX_CREATE_DOCS OFF CACHE BOOL "" FORCE)
    set(OPENXLSX_BUILD_SAMPLES OFF CACHE BOOL "" FORCE)
    set(OPENXLSX_BUILD_TESTS OFF CACHE BOOL "" FORCE)
    set(OPENXLSX_BUILD_BENCHMARKS OFF CACHE BOOL "" FORCE)
    set(OPENXLSX_ENABLE_LIBZIP OFF CACHE BOOL "" FORCE)
    set(OPENXLSX_ENABLE_LIBZIP_EXAMPLE OFF CACHE BOOL "" FORCE)
    set(OPENXLSX_ENABLE_LTO OFF CACHE BOOL "" FORCE)
    set(OPENXLSX_LIBRARY_TYPE STATIC CACHE STRING "" FORCE)
    FetchContent_Declare(openxlsx
        GIT_REPOSITORY https://github.com/troldal/OpenXLSX.git
        GIT_TAG v0.5.1
        GIT_SHALLOW TRUE
    )
    FetchContent_MakeAvailable(openxlsx)
endfunction()
quiver_fetch_openxlsx()

# Apache Arrow C++, for its parquet module only: quiver::ParquetFile (src/parquet/parquet_file.cpp).
# Linked into `quiver` as the PRIVATE target `quiver_parquet`, and into quiver_tests, whose
# ParquetFile tests read the files back through Arrow's own reader.
#
# Built by ExternalProject into ${CMAKE_BINARY_DIR}/arrow and consumed through imported static
# libraries -- NOT FetchContent/add_subdirectory like everything else in this file. Arrow as a
# subdirectory would share this project's namespaces: its bundled Boost and xsimd are declared
# FetchContent ... OVERRIDE_FIND_PACKAGE (which redirects every later find_package(Boost) in this
# build), it defines ~100 global targets and its own install() rules (the wheel build runs
# `cmake --install`), and it sets CMAKE_BUILD_TYPE and compiler flags at directory scope. A separate
# CMake process shares nothing; the price is that the toolchain is forwarded by hand, below.
function(quiver_add_arrow)
    include(ExternalProject)
    include(ProcessorCount)
    find_package(Threads REQUIRED)

    set(arrow_version 27.0.0)
    # Kept short on purpose, like the two directory names below: Arrow's bundled Boost unpacks files
    # up to 200 characters below this one, and Windows stops at 260 unless long paths are enabled.
    set(arrow_root "${CMAKE_BINARY_DIR}/arrow")

    # One install tree per configuration, so a multi-config generator (Visual Studio on the Windows
    # CI runners, Xcode in the Dart hook) never links a Debug quiver against Release Arrow: on MSVC
    # the two use different CRTs and do not link.
    get_property(multi_config GLOBAL PROPERTY GENERATOR_IS_MULTI_CONFIG)
    if(multi_config)
        set(configs ${CMAKE_CONFIGURATION_TYPES})
        set(config "$<CONFIG>")
    else()
        # Arrow defaults an empty build type to Release; say so here, so the paths below agree.
        set(config "${CMAKE_BUILD_TYPE}")
        if(NOT config)
            set(config Release)
        endif()
        set(configs ${config})
    endif()
    set(install_dir "${arrow_root}/${config}")

    set(args
        -DCMAKE_BUILD_TYPE=${config}
        # With BINARY_DIR below, 24 characters off every path of the dependencies Arrow fetches.
        -DFETCHCONTENT_BASE_DIR=${arrow_root}/d
        -DCMAKE_INSTALL_PREFIX=${install_dir}
        # Not GNUInstallDirs' lib64 (RHEL-family images, i.e. manylinux): the paths below say lib.
        -DCMAKE_INSTALL_LIBDIR=lib
        -DARROW_BUILD_STATIC=ON
        -DARROW_BUILD_SHARED=OFF
        # Linked into the shared libquiver.
        -DARROW_POSITION_INDEPENDENT_CODE=ON
        -DARROW_PARQUET=ON
        # Every column is Zstandard-compressed: Snappy, the parquet module's default companion,
        # stays out of the build.
        -DARROW_WITH_ZSTD=ON
        -DARROW_WITH_SNAPPY=OFF
        # Never a system package: CI runners and wheel builders have none of them. Arrow downloads
        # and builds what parquet needs (Thrift, Boost, zlib, zstd, simdjson, xsimd, uriparser) and merges
        # the static ones into arrow_bundled_dependencies.
        -DARROW_DEPENDENCY_SOURCE=BUNDLED
        # No instruction set above the compiler's baseline, compiled in or dispatched at run time:
        # the shipped natives must run on pre-AVX2 x86 (same rule as CSV_NO_SIMD above). The
        # defaults are SSE4.2 at compile time and up to AVX-512 kernels chosen at run time.
        -DARROW_SIMD_LEVEL=NONE
        -DARROW_RUNTIME_SIMD_LEVEL=NONE
        # Those two do not reach the bundled zstd, and it needs nothing: it compiles BMI2 in only
        # under -mbmi2 or /arch:AVX2 and otherwise picks its BMI2 functions by CPUID (GCC, Clang).
        # Disassembled on MSVC: the only instructions above SSE2 in zstd_static.lib are the
        # Release auto-vectorizer's, each behind its own __isa_available check.
        # On by default, and each one is another bundled library to download and build.
        -DARROW_MIMALLOC=OFF
        -DARROW_WITH_RE2=OFF
        -DARROW_WITH_UTF8PROC=OFF
        -DARROW_WITH_BACKTRACE=OFF
        -DARROW_BUILD_TESTS=OFF
        -DARROW_BUILD_UTILITIES=OFF
        -DPARQUET_REQUIRE_ENCRYPTION=OFF
        # Arrow picks up a ccache/sccache it finds on PATH; only the launcher forwarded below counts.
        -DARROW_USE_CCACHE=OFF
        -DARROW_USE_SCCACHE=OFF
        # Presets the bundled uriparser's check_function_exists(reallocarray), so it uses its own
        # overflow-checked fallback. glibc 2.26 to 2.28 (manylinux_2_28) links the function but
        # declares it only under _GNU_SOURCE, which uriparser does not define, and GCC 14 makes
        # the implicit declaration an error.
        -DHAVE_REALLOCARRAY=OFF
    )
    if(WIN32)
        # Arrow patches its bundled Boost with the first `patch` on PATH. On the GitHub runners,
        # outside a bash step, that is Strawberry Perl's 2.5.9, which asserts on a patch file with
        # LF line endings. Git for Windows ships one that works.
        find_package(Git QUIET)
        if(Git_FOUND)
            get_filename_component(git_dir "${GIT_EXECUTABLE}" DIRECTORY)
            find_program(QUIVER_GIT_PATCH patch
                HINTS "${git_dir}/../usr/bin" "${git_dir}/../../usr/bin" NO_DEFAULT_PATH)
            if(QUIVER_GIT_PATCH)
                list(APPEND args "-DPATCH=${QUIVER_GIT_PATCH}")
            endif()
        endif()
    endif()
    # What a child CMake cannot see. CMAKE_<LANG>_FLAGS are deliberately not forwarded: the
    # coverage job's --coverage would instrument all of Arrow.
    if(NOT CMAKE_GENERATOR MATCHES "Visual Studio")
        list(APPEND args -DCMAKE_C_COMPILER=${CMAKE_C_COMPILER} -DCMAKE_CXX_COMPILER=${CMAKE_CXX_COMPILER})
    endif()
    foreach(var CMAKE_C_COMPILER_LAUNCHER CMAKE_CXX_COMPILER_LAUNCHER CMAKE_MSVC_RUNTIME_LIBRARY
                CMAKE_OSX_ARCHITECTURES CMAKE_OSX_SYSROOT)
        if(${var})
            list(APPEND args "-D${var}=${${var}}")
        endif()
    endforeach()

    set(build_env)
    set(generator)
    if(CMAKE_SYSTEM_NAME STREQUAL "Darwin")
        # Platform.cmake's deployment floor, repeated because that file is included after this one.
        # Keep the two in step.
        set(osx_target "${CMAKE_OSX_DEPLOYMENT_TARGET}")
        if(NOT osx_target OR osx_target VERSION_LESS 13.3)
            set(osx_target 13.3)
        endif()
        list(APPEND args -DCMAKE_OSX_DEPLOYMENT_TARGET=${osx_target})
        # Arrow does not hand the deployment target to the dependencies it builds as external
        # projects (zstd, zlib); the environment variable reaches them.
        set(build_env ${CMAKE_COMMAND} -E env MACOSX_DEPLOYMENT_TARGET=${osx_target})
        # A toolchain file is not forwarded here: the Dart hook's is an iOS toolchain driving a
        # host macOS build, and it takes its PLATFORM from the command line, which Arrow's own
        # external projects would not repeat. The compiler, architecture, sysroot and deployment
        # target above describe a macOS build completely.
        if(CMAKE_GENERATOR STREQUAL "Xcode")
            # Arrow is not built with Xcode upstream; Makefiles ship with the same toolchain.
            set(generator CMAKE_GENERATOR "Unix Makefiles")
        endif()
    elseif(CMAKE_TOOLCHAIN_FILE)
        list(APPEND args "-DCMAKE_TOOLCHAIN_FILE=${CMAKE_TOOLCHAIN_FILE}")
    endif()

    if(WIN32)
        set(names arrow_static parquet_static arrow_bundled_dependencies)
    else()
        set(names arrow parquet arrow_bundled_dependencies)
    endif()
    set(byproducts)
    foreach(name ${names})
        list(APPEND byproducts
            "${install_dir}/lib/${CMAKE_STATIC_LIBRARY_PREFIX}${name}${CMAKE_STATIC_LIBRARY_SUFFIX}")
    endforeach()

    # An explicit job count: the default build command of a Makefile child is a serial make
    # unless the parent is make -jN too, and the CI build step passes no -j.
    ProcessorCount(jobs)
    if(jobs EQUAL 0)
        set(jobs 2)
    endif()

    ExternalProject_Add(arrow_ep
        PREFIX "${arrow_root}"
        BINARY_DIR "${arrow_root}/b"
        URL "https://github.com/apache/arrow/releases/download/apache-arrow-${arrow_version}/apache-arrow-${arrow_version}.tar.gz"
            "https://archive.apache.org/dist/arrow/arrow-${arrow_version}/apache-arrow-${arrow_version}.tar.gz"
        URL_HASH SHA256=ba2fa116c48f99f16566729bdf9f97da38b639916ba1c6988abbb51915f4f33e
        DOWNLOAD_EXTRACT_TIMESTAMP FALSE
        SOURCE_SUBDIR cpp
        ${generator}
        CMAKE_ARGS ${args}
        BUILD_COMMAND ${build_env} ${CMAKE_COMMAND} --build <BINARY_DIR> --config ${config} --parallel ${jobs}
        BUILD_BYPRODUCTS ${byproducts}
        # Arrow's own output is ~1000 lines of compile progress; keep it for a failure.
        LOG_CONFIGURE TRUE
        LOG_BUILD TRUE
        LOG_INSTALL TRUE
        LOG_OUTPUT_ON_FAILURE TRUE
    )

    # parquet first, the bundled dependencies last: a static link resolves left to right.
    set(imported)
    foreach(name ${names})
        add_library(arrow_ep_${name} STATIC IMPORTED GLOBAL)
        set(file "lib/${CMAKE_STATIC_LIBRARY_PREFIX}${name}${CMAKE_STATIC_LIBRARY_SUFFIX}")
        if(multi_config)
            foreach(cfg ${configs})
                string(TOUPPER "${cfg}" cfg_upper)
                set_property(TARGET arrow_ep_${name} PROPERTY
                    IMPORTED_LOCATION_${cfg_upper} "${arrow_root}/${cfg}/${file}")
            endforeach()
        else()
            set_property(TARGET arrow_ep_${name} PROPERTY IMPORTED_LOCATION "${install_dir}/${file}")
        endif()
        list(APPEND imported arrow_ep_${name})
    endforeach()
    list(GET imported 0 arrow)
    list(GET imported 1 parquet)
    list(GET imported 2 bundled)

    add_library(quiver_parquet INTERFACE)
    add_dependencies(quiver_parquet arrow_ep)
    # SYSTEM: Arrow's headers are not held to this project's warning level.
    target_include_directories(quiver_parquet SYSTEM INTERFACE "${install_dir}/include")
    # Without these two, Arrow's headers declare everything __declspec(dllimport) on Windows.
    target_compile_definitions(quiver_parquet INTERFACE ARROW_STATIC PARQUET_STATIC)
    target_link_libraries(quiver_parquet INTERFACE
        ${parquet} ${arrow} ${bundled} Threads::Threads ${CMAKE_DL_LIBS})
    if(WIN32)
        target_link_libraries(quiver_parquet INTERFACE ws2_32)
    elseif(CMAKE_SYSTEM_NAME STREQUAL "Linux")
        target_link_libraries(quiver_parquet INTERFACE rt)
        # Arrow marks its API visibility("default") even in a static build, so without this
        # libquiver.so would export all of Arrow, and a process that also loads another Arrow
        # (pyarrow) could bind one's calls to the other's code. Windows exports only what is
        # declared dllexport, which ARROW_STATIC turns off. macOS is NOT covered: the symbols are
        # exported there, kept apart from another Arrow only by the two-level namespace.
        target_link_options(quiver_parquet INTERFACE
            "LINKER:--exclude-libs,libparquet.a:libarrow.a:libarrow_bundled_dependencies.a")
    endif()
endfunction()
quiver_add_arrow()

# argparse for CLI argument parsing (header-only)
FetchContent_Declare(argparse
    GIT_REPOSITORY https://github.com/p-ranav/argparse.git
    GIT_TAG v3.2
)
FetchContent_MakeAvailable(argparse)

# GoogleTest for testing
if(QUIVER_BUILD_TESTS)
    FetchContent_Declare(googletest
        GIT_REPOSITORY https://github.com/google/googletest.git
        GIT_TAG v1.17.0
    )
    # Prevent overriding parent project's compiler/linker settings on Windows
    set(gtest_force_shared_crt ON CACHE BOOL "" FORCE)
    FetchContent_MakeAvailable(googletest)
endif()
