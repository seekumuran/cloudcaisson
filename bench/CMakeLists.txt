# blackbox_add_benchmark(<name> SOURCES <files...> [LIBS <targets...>])
#
# Creates a Google Benchmark executable linked against blackbox and
# benchmark_main. Benchmarks are not registered with CTest; run them directly,
# from the `release` preset (sanitizers off) for meaningful numbers.
function(blackbox_add_benchmark name)
  cmake_parse_arguments(PARSE_ARGV 1 ARG "" "" "SOURCES;LIBS")
  if(NOT ARG_SOURCES)
    message(FATAL_ERROR "blackbox_add_benchmark(${name}): SOURCES is required")
  endif()
  add_executable(${name} ${ARG_SOURCES})
  target_link_libraries(${name} PRIVATE
    blackbox::blackbox
    blackbox::warnings
    benchmark::benchmark_main
    ${ARG_LIBS})
endfunction()

if(BLACKBOX_SANITIZERS_ENABLED AND NOT BLACKBOX_SANITIZERS_ENABLED STREQUAL "none")
  message(STATUS "Benchmarks are built with sanitizers (${BLACKBOX_SANITIZERS_ENABLED}); "
                 "use the 'release' preset for representative timings.")
endif()

blackbox_add_benchmark(blackbox_contracts_bench
  SOURCES contracts_bench.cpp
  LIBS    blackbox::contracts)
blackbox_add_benchmark(blackbox_wire_bench
  SOURCES wire_bench.cpp
  LIBS    blackbox::wire)

if(BLACKBOX_WIRE_HAS_REACTOR)
  blackbox_add_benchmark(blackbox_rpc_vs_tcp_bench
    SOURCES rpc_vs_tcp_bench.cpp
    LIBS    blackbox::wire)
endif()

# Reuses the contract documents from the test fixtures.
target_include_directories(blackbox_contracts_bench PRIVATE "${PROJECT_SOURCE_DIR}/tests")

blackbox_add_benchmark(blackbox_cdc_bench
  SOURCES cdc_bench.cpp
  LIBS    blackbox::storage)

blackbox_add_benchmark(blackbox_parquet_bench
  SOURCES parquet_bench.cpp
  LIBS    blackbox::storage)

# Inference benchmark: its own main (it spawns itself per mode to measure each mode's peak memory
# in isolation), so it does not use Google Benchmark.
add_executable(blackbox_inference_bench runtime_inference_bench.cpp)
target_link_libraries(blackbox_inference_bench PRIVATE blackbox::runtime blackbox::warnings)
if(WIN32)
  # SetProcessInformation(ProcessPowerThrottling) needs the Windows 10 API surface.
  target_compile_definitions(blackbox_inference_bench PRIVATE _WIN32_WINNT=0x0A00)
endif()

# bb-finops metering overhead (primitives and metered decode on a thread pool).
blackbox_add_benchmark(blackbox_finops_bench
  SOURCES finops_bench.cpp
  LIBS    blackbox::finops blackbox::runtime)

# Proof-of-value driver for `make pov-benchmark` (python/pov): Raft scaling and failover
# RTO/RPO on real loopback clusters, SWIM scheduler failover.
add_executable(blackbox_pov_bench pov_bench.cpp)
target_link_libraries(blackbox_pov_bench PRIVATE blackbox::control blackbox::sched blackbox::storage blackbox::warnings)
if(WIN32)
  target_compile_definitions(blackbox_pov_bench PRIVATE _WIN32_WINNT=0x0A00)
endif()
