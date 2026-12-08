cmake_minimum_required(VERSION 3.25)

project(cloudcaisson
  VERSION 0.1.0
  DESCRIPTION "CloudCaisson: governed enterprise AI and data platform"
  LANGUAGES CXX)

# 64-bit only: file offsets, log indexes and tensor sizes are std::uint64_t and are used as
# std::size_t without narrowing checks (they are the same width on every supported target).
if(NOT CMAKE_SIZEOF_VOID_P EQUAL 8)
  message(FATAL_ERROR "CloudCaisson requires a 64-bit target (CMAKE_SIZEOF_VOID_P is ${CMAKE_SIZEOF_VOID_P})")
endif()

if(PROJECT_SOURCE_DIR STREQUAL PROJECT_BINARY_DIR)
  message(FATAL_ERROR "In-source builds are not allowed. Use: cmake -S . -B build")
endif()

# ---------------------------------------------------------------------------
# Language standard
# ---------------------------------------------------------------------------
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)          # -std=c++20, not gnu++20 (required for -pedantic)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
  set(CMAKE_BUILD_TYPE Debug CACHE STRING "Build type" FORCE)
endif()

# ---------------------------------------------------------------------------
# Options
# ---------------------------------------------------------------------------
option(BLACKBOX_BUILD_TESTS           "Build GoogleTest unit tests"          ON)
option(BLACKBOX_BUILD_BENCHMARKS      "Build Google Benchmark targets"       ON)
option(BLACKBOX_WARNINGS_AS_ERRORS    "Treat compiler warnings as errors"    ON)
option(BLACKBOX_ENABLE_ASAN           "Enable AddressSanitizer"              ON)
option(BLACKBOX_ENABLE_UBSAN          "Enable UndefinedBehaviorSanitizer"    ON)
option(BLACKBOX_ENABLE_TSAN           "Enable ThreadSanitizer (excludes ASan)" OFF)

list(APPEND CMAKE_MODULE_PATH "${PROJECT_SOURCE_DIR}/cmake")

include(BlackboxSanitizers)   # global: must precede dependencies so they are instrumented too
include(BlackboxWarnings)     # per-target: blackbox::warnings interface library
include(BlackboxDependencies) # GoogleTest / Google Benchmark via FetchContent

# ---------------------------------------------------------------------------
# Targets
# ---------------------------------------------------------------------------
add_subdirectory(src)

if(BLACKBOX_BUILD_TESTS)
  enable_testing()
  add_subdirectory(tests)
endif()

if(BLACKBOX_BUILD_BENCHMARKS)
  add_subdirectory(bench)
endif()

message(STATUS "CloudCaisson ${PROJECT_VERSION} | ${CMAKE_CXX_COMPILER_ID} ${CMAKE_CXX_COMPILER_VERSION} | "
               "${CMAKE_BUILD_TYPE} | sanitizers: ${BLACKBOX_SANITIZERS_ENABLED}")
