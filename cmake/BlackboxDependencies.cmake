# Third-party dependencies. Only test/benchmark tooling lives here; the CloudCaisson
# library itself has no runtime dependencies (see docs/ARCHITECTURE.md, "No wrappers").
#
# BLACKBOX_DEPS_CACHE (optional, cache path or environment variable): a directory holding the
# dependency source archives. Each archive is downloaded there once, verified against its
# SHA-256, and FetchContent then extracts from the local copy (re-verifying the same hash).
# CI caches this directory; it holds only compiler-independent tarballs, never build output.

include_guard(GLOBAL)
include(FetchContent)

if(NOT DEFINED BLACKBOX_DEPS_CACHE AND DEFINED ENV{BLACKBOX_DEPS_CACHE})
  # Windows hands over backslash paths (D:\a\...); the value is joined with '/' and passed to
  # FetchContent as a URL, so normalise it to CMake's forward-slash form.
  file(TO_CMAKE_PATH "$ENV{BLACKBOX_DEPS_CACHE}" BLACKBOX_DEPS_CACHE)
endif()
set(BLACKBOX_DEPS_CACHE "${BLACKBOX_DEPS_CACHE}" CACHE PATH
    "Directory caching verified dependency archives (empty: download into the build tree)")

# _bb_dependency_url(<out-var> <url> <sha256> <archive-name>)
# Sets <out-var> to the URL FetchContent should use: the cached archive when a cache directory
# is configured (populating it on a miss), otherwise the upstream URL.
function(_bb_dependency_url out_var url sha256 archive)
  if(NOT BLACKBOX_DEPS_CACHE)
    set(${out_var} "${url}" PARENT_SCOPE)
    return()
  endif()
  file(MAKE_DIRECTORY "${BLACKBOX_DEPS_CACHE}")
  set(_local "${BLACKBOX_DEPS_CACHE}/${archive}")
  if(EXISTS "${_local}")
    file(SHA256 "${_local}" _have)
    if(NOT _have STREQUAL sha256)
      message(STATUS "bb-deps: ${archive} in cache has the wrong hash; downloading again")
      file(REMOVE "${_local}")
    endif()
  endif()
  if(NOT EXISTS "${_local}")
    # Download to a temporary name and rename, so an interrupted download never leaves a
    # truncated archive under the final name.
    file(DOWNLOAD "${url}" "${_local}.part" EXPECTED_HASH SHA256=${sha256} STATUS _status TLS_VERIFY ON)
    list(GET _status 0 _code)
    if(NOT _code EQUAL 0)
      file(REMOVE "${_local}.part")
      list(GET _status 1 _message)
      message(FATAL_ERROR "bb-deps: downloading ${url} failed: ${_message}")
    endif()
    file(RENAME "${_local}.part" "${_local}")
  endif()
  set(${out_var} "${_local}" PARENT_SCOPE)
endfunction()

if(BLACKBOX_BUILD_TESTS)
  set(INSTALL_GTEST          OFF CACHE BOOL "" FORCE)
  set(BUILD_GMOCK            ON  CACHE BOOL "" FORCE)
  set(gtest_force_shared_crt ON  CACHE BOOL "" FORCE)

  set(_bb_gtest_sha256 65fab701d9829d38cb77c14acdc431d2108bfdbf8979e40eb8ae567edf10b27c)
  _bb_dependency_url(_bb_gtest_url
    https://github.com/google/googletest/archive/refs/tags/v1.17.0.tar.gz
    ${_bb_gtest_sha256} googletest-v1.17.0.tar.gz)
  FetchContent_Declare(googletest
    URL      ${_bb_gtest_url}
    URL_HASH SHA256=${_bb_gtest_sha256}
    DOWNLOAD_EXTRACT_TIMESTAMP ON
    SYSTEM)
  FetchContent_MakeAvailable(googletest)
endif()

if(BLACKBOX_BUILD_BENCHMARKS)
  set(BENCHMARK_ENABLE_TESTING      OFF CACHE BOOL "" FORCE)
  set(BENCHMARK_ENABLE_GTEST_TESTS  OFF CACHE BOOL "" FORCE)
  set(BENCHMARK_ENABLE_INSTALL      OFF CACHE BOOL "" FORCE)
  set(BENCHMARK_INSTALL_DOCS        OFF CACHE BOOL "" FORCE)
  set(BENCHMARK_ENABLE_WERROR       OFF CACHE BOOL "" FORCE)

  set(_bb_benchmark_sha256 b334658edd35efcf06a99d9be21e4e93e092bd5f95074c1673d5c8705d95c104)
  _bb_dependency_url(_bb_benchmark_url
    https://github.com/google/benchmark/archive/refs/tags/v1.9.4.tar.gz
    ${_bb_benchmark_sha256} benchmark-v1.9.4.tar.gz)
  FetchContent_Declare(benchmark
    URL      ${_bb_benchmark_url}
    URL_HASH SHA256=${_bb_benchmark_sha256}
    DOWNLOAD_EXTRACT_TIMESTAMP ON
    SYSTEM)
  FetchContent_MakeAvailable(benchmark)

  # benchmark builds itself with -pedantic-errors; Clang >= 22 classifies its use of
  # __COUNTER__ as a C2y extension, which turns into a hard error. Silence only that
  # diagnostic, only on benchmark's own targets.
  include(CheckCXXCompilerFlag)
  check_cxx_compiler_flag(-Wno-c2y-extensions BLACKBOX_HAS_WNO_C2Y_EXTENSIONS)
  if(BLACKBOX_HAS_WNO_C2Y_EXTENSIONS)
    foreach(_bb_target IN ITEMS benchmark benchmark_main)
      target_compile_options(${_bb_target} PRIVATE -Wno-c2y-extensions)
    endforeach()
  endif()
endif()
