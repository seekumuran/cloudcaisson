# Third-party dependencies. Only test/benchmark tooling lives here; the CloudCaisson
# library itself has no runtime dependencies (see docs/ARCHITECTURE.md, "No wrappers").

include_guard(GLOBAL)
include(FetchContent)

if(BLACKBOX_BUILD_TESTS)
  set(INSTALL_GTEST          OFF CACHE BOOL "" FORCE)
  set(BUILD_GMOCK            ON  CACHE BOOL "" FORCE)
  set(gtest_force_shared_crt ON  CACHE BOOL "" FORCE)

  FetchContent_Declare(googletest
    URL      https://github.com/google/googletest/archive/refs/tags/v1.17.0.tar.gz
    URL_HASH SHA256=65fab701d9829d38cb77c14acdc431d2108bfdbf8979e40eb8ae567edf10b27c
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

  FetchContent_Declare(benchmark
    URL      https://github.com/google/benchmark/archive/refs/tags/v1.9.4.tar.gz
    URL_HASH SHA256=b334658edd35efcf06a99d9be21e4e93e092bd5f95074c1673d5c8705d95c104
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
