include(GoogleTest)

# LeakSanitizer is unavailable on Windows and on Apple platforms (Apple clang's ASan runtime has
# no LSan on arm64); requesting it there aborts every instrumented process at startup.
set(_bb_asan_options "strict_string_checks=1:check_initialization_order=1:detect_stack_use_after_return=1")
if(NOT WIN32 AND NOT APPLE)
  string(PREPEND _bb_asan_options "detect_leaks=1:")
endif()
set(BLACKBOX_TEST_ENVIRONMENT
  "ASAN_OPTIONS=${_bb_asan_options}"
  "UBSAN_OPTIONS=print_stacktrace=1:halt_on_error=1"
  # Only read by TSan builds (tsan preset): fail on the first race and keep the lock-order
  # (potential deadlock) checker on, with both stacks for every report. gtest binaries also
  # carry these settings (and the suppressions) built in: support/tsan_defaults.cpp.
  "TSAN_OPTIONS=halt_on_error=1:detect_deadlocks=1:second_deadlock_stack=1")
unset(_bb_asan_options)

# Tests that assert wall-clock throughput skip themselves under ThreadSanitizer's slowdown.
if(BLACKBOX_ENABLE_TSAN)
  add_compile_definitions(BLACKBOX_UNDER_TSAN=1)
endif()

# blackbox_add_test(<name> SOURCES <files...> [LIBS <targets...>] [TIMEOUT <seconds>] [SERIAL])
#
# Creates a GoogleTest executable linked against blackbox, gtest_main and the
# strict warning set, and registers each TEST() with CTest. Discovery runs at
# test time (PRE_TEST) so sanitizer runtimes are only required when tests run.
# TIMEOUT bounds each test, so a deadlock regression fails fast instead of
# stalling for CTest's default 1500 s.
# SERIAL is for tests that assert wall-clock deadlines (labelled `realtime`): CTest runs them
# with nothing else in parallel, so `ctest -j` CPU contention cannot eat their time budget.
function(blackbox_add_test name)
  cmake_parse_arguments(PARSE_ARGV 1 ARG "SERIAL" "TIMEOUT" "SOURCES;LIBS")
  if(NOT ARG_SOURCES)
    message(FATAL_ERROR "blackbox_add_test(${name}): SOURCES is required")
  endif()
  add_executable(${name} ${ARG_SOURCES})
  if(BLACKBOX_ENABLE_TSAN)
    target_sources(${name} PRIVATE "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/support/tsan_defaults.cpp")
  endif()
  target_link_libraries(${name} PRIVATE
    blackbox::blackbox
    blackbox::warnings
    GTest::gtest_main
    GTest::gmock
    ${ARG_LIBS})
  # ENVIRONMENT takes a list; escape its separators so the whole list stays one property value
  # (unescaped, gtest_discover_tests would read the second variable as a property name).
  string(REPLACE ";" "\;" _bb_environment "${BLACKBOX_TEST_ENVIRONMENT}")
  set(_bb_properties ENVIRONMENT "${_bb_environment}")
  if(ARG_TIMEOUT)
    list(APPEND _bb_properties TIMEOUT ${ARG_TIMEOUT})
  endif()
  if(ARG_SERIAL)
    list(APPEND _bb_properties RUN_SERIAL TRUE LABELS realtime)
  endif()
  gtest_discover_tests(${name}
    DISCOVERY_MODE PRE_TEST
    PROPERTIES ${_bb_properties})
endfunction()

blackbox_add_test(blackbox_version_test SOURCES version_test.cpp)

blackbox_add_test(blackbox_contracts_test
  SOURCES
    contracts/contract_test.cpp
    contracts/dependency_graph_test.cpp
    contracts/json_parser_test.cpp
    contracts/network_address_test.cpp
    contracts/quantities_test.cpp
    contracts/resolution_test.cpp
    contracts/robustness_test.cpp
    contracts/topology_test.cpp
    contracts/yaml_parser_test.cpp
  LIBS
    blackbox::contracts)

blackbox_add_test(blackbox_control_test
  SOURCES
    control/raft_membership_test.cpp
    control/raft_test.cpp
    control/raft_wal_test.cpp
    control/swim_test.cpp
  LIBS
    blackbox::control)

if(BLACKBOX_WIRE_HAS_REACTOR)
  # RaftServer over real loopback CloudCaisson-RPC connections: split-brain, restart, membership.
  blackbox_add_test(blackbox_raft_server_test
    SOURCES
      control/raft_server_test.cpp
      control/swim_server_test.cpp
    LIBS
      blackbox::control)
endif()

blackbox_add_test(blackbox_sched_test
  SOURCES
    sched/scheduler_test.cpp
  LIBS
    blackbox::sched)
if(BLACKBOX_WIRE_HAS_REACTOR)
  # End-to-end failover RTO: SWIM over loopback CloudCaisson-RPC drives the orchestrator.
  # It asserts a sub-second wall-clock recovery, so it runs serially (see SERIAL above).
  blackbox_add_test(blackbox_rto_test
    SOURCES
      sched/rto_test.cpp
    LIBS
      blackbox::sched
    SERIAL)
endif()

blackbox_add_test(blackbox_saga_test
  SOURCES
    saga/saga_core_test.cpp
    saga/saga_engine_test.cpp
    saga/saga_exactly_once_test.cpp
    saga/saga_idempotency_test.cpp
    saga/saga_log_test.cpp
    saga/saga_replay_test.cpp
  LIBS
    blackbox::saga)
target_include_directories(blackbox_saga_test PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}")
if(BLACKBOX_STORAGE_HAS_DISK_MANAGER)
  target_compile_definitions(blackbox_saga_test PRIVATE BLACKBOX_SAGA_TEST_DIRECTORY_FS=1)
endif()

blackbox_add_test(blackbox_adapters_test
  SOURCES
    adapters/adapters_cdm_test.cpp
    adapters/adapters_formats_test.cpp
    adapters/adapters_roundtrip_test.cpp
    adapters/adapters_types_test.cpp
    adapters/adapters_vendor_test.cpp
    adapters/nse_test.cpp
    adapters/sensor_test.cpp
    adapters/source_test.cpp
  LIBS
    blackbox::adapters
    blackbox::nse)
target_compile_definitions(blackbox_adapters_test PRIVATE
  BLACKBOX_NSE_FIXTURES="${CMAKE_CURRENT_SOURCE_DIR}/adapters/fixtures/nse")

blackbox_add_test(blackbox_workflow_test
  SOURCES
    workflow/computed_metric_test.cpp
    workflow/metrics_test.cpp
  LIBS
    blackbox::adapters
    blackbox::ledger
    blackbox::nse
    blackbox::saga
    blackbox::workflow)

blackbox_add_test(blackbox_policy_test
  SOURCES
    policy/policy_engine_test.cpp
    policy/policy_primitives_test.cpp
    policy/policy_rpc_test.cpp
    policy/policy_sql_test.cpp
  LIBS
    blackbox::policy)
if(BLACKBOX_WIRE_HAS_REACTOR)
  # The RpcGuard on a live loopback CloudCaisson-RPC connection.
  target_compile_definitions(blackbox_policy_test PRIVATE BLACKBOX_POLICY_TEST_WIRE=1)
endif()

blackbox_add_test(blackbox_nl2sql_test
  SOURCES
    nl2sql/nl2sql_compile_test.cpp
    nl2sql/nl2sql_question_test.cpp
  LIBS
    blackbox::nl2sql)

blackbox_add_test(blackbox_hitl_test
  SOURCES
    hitl/hitl_crypto_test.cpp
    hitl/hitl_gate_test.cpp
    hitl/hitl_integration_test.cpp
  LIBS
    blackbox::hitl)

blackbox_add_test(blackbox_ledger_test
  SOURCES
    ledger/ledger_merkle_test.cpp
    ledger/ledger_sinks_test.cpp
    ledger/ledger_test.cpp
  LIBS
    blackbox::ledger)

blackbox_add_test(blackbox_runtime_test
  SOURCES
    runtime/runtime_async_reader_test.cpp
    runtime/runtime_device_test.cpp
    runtime/runtime_dtype_test.cpp
    runtime/runtime_kernels_test.cpp
    runtime/runtime_kv_cache_test.cpp
    runtime/runtime_mapped_file_test.cpp
    runtime/runtime_memory_manager_test.cpp
    runtime/runtime_range_allocator_test.cpp
    runtime/runtime_safetensors_fuzz_test.cpp
    runtime/runtime_safetensors_test.cpp
    runtime/runtime_transformer_test.cpp
    runtime/runtime_weight_streamer_test.cpp
  LIBS
    blackbox::runtime
  # Multi-threaded streaming: a pipeline bug shows up as a deadlock.
  TIMEOUT 120)

# Command-line probe over bb-runtime for the Python bb_lm suite (PyTorch export -> C++ loader,
# writer and engine parity). Not a CTest test itself; the Python tests invoke it.
add_executable(blackbox_lm_probe runtime/lm_probe_main.cpp)
target_link_libraries(blackbox_lm_probe PRIVATE blackbox::runtime blackbox::warnings)

# bb-agent: the governed agentic runtime bridge (tokenizer, chat grammar, tool contracts,
# mediation pipeline over bb-policy / bb-storage / bb-nl2sql / bb-hitl, bb-runtime model).
blackbox_add_test(blackbox_agent_test
  SOURCES
    agent/agent_bridge_test.cpp
    agent/agent_runtime_test.cpp
    agent/agent_tokenizer_test.cpp
  LIBS
    blackbox::agent
  TIMEOUT 300)

# bb-chaos: fail points, the SimDisk power-loss model, crash recovery of the hooked
# production code (RaftWal, SagaLog/SagaEngine, Raft snapshot handling) and the simulator.
blackbox_add_test(blackbox_chaos_test
  SOURCES
    chaos/crash_recovery_test.cpp
    chaos/fail_point_test.cpp
    chaos/sim_disk_test.cpp
    chaos/sim_test.cpp
  LIBS
    blackbox::chaos
  TIMEOUT 300)

# bb-finops: metering core, exact pricing, unit economics, exporters, metered I/O, and the
# instrumented agent bridge / runtime thread pool / RpcGuard.
blackbox_add_test(blackbox_finops_test
  SOURCES
    finops/finops_meter_test.cpp
    finops/finops_integration_test.cpp
  LIBS
    blackbox::finops
    blackbox::agent
  TIMEOUT 300)

# bb-redteam: the adversarial corpus (redteam/corpus) against the hardened arena, oracle and
# sensitivity tests (each weakened defense must be noticed), and corpus-format strictness.
blackbox_add_test(blackbox_redteam_test
  SOURCES
    redteam/redteam_test.cpp
  LIBS
    blackbox::redteam
  TIMEOUT 900)
target_compile_definitions(blackbox_redteam_test PRIVATE
  BLACKBOX_REDTEAM_CORPUS="${PROJECT_SOURCE_DIR}/redteam/corpus")

# The CLI over the shipped corpus: three full runs (corpus order, then two seeded shuffles) on
# four threads; exit 0 only for 100% rejection, every control permitted, identical fingerprints.
add_test(NAME redteam.corpus
  COMMAND blackbox_redteam_cli run --repeats 3 --jobs 4 "${PROJECT_SOURCE_DIR}/redteam/corpus")
set_tests_properties(redteam.corpus PROPERTIES
  ENVIRONMENT "${BLACKBOX_TEST_ENVIRONMENT}"
  LABELS "redteam"
  TIMEOUT 1200)

# Tokenizer / chat parity probe for python/tests/test_agent_parity.py.
add_executable(blackbox_agent_probe agent/agent_probe_main.cpp)
target_link_libraries(blackbox_agent_probe PRIVATE blackbox::agent blackbox::warnings)

# Allocation accounting needs a replaced global operator new, so it gets its own executable: the
# memory manager must not touch the heap after construction. ThreadSanitizer links its own
# strong definitions of every global operator new/delete (libclang_rt.tsan_cxx), so a second
# replacement is a duplicate-symbol link error there; the ASan jobs run this test.
if(NOT BLACKBOX_ENABLE_TSAN)
  blackbox_add_test(blackbox_runtime_alloc_test
    SOURCES
      runtime/runtime_zero_alloc_test.cpp
    LIBS
      blackbox::runtime
    TIMEOUT 120)
endif()

blackbox_add_test(blackbox_wire_test
  SOURCES
    wire/buffer_slice_test.cpp
    wire/crc32c_test.cpp
    wire/frame_codec_test.cpp
    wire/frame_decoder_test.cpp
    wire/ring_buffer_test.cpp
    wire/wire_fuzz_test.cpp
  LIBS
    blackbox::wire)

if(BLACKBOX_WIRE_HAS_REACTOR)
  blackbox_add_test(blackbox_net_test
    SOURCES
      wire/connection_test.cpp
      wire/flow_control_test.cpp
      wire/net_test.cpp
      wire/upgrade_test.cpp
    LIBS
      blackbox::wire)
endif()

blackbox_add_test(blackbox_cli_test
  SOURCES
    cli/cli_process_test.cpp
    cli/cli_test.cpp
    cli/metrics_test.cpp
  LIBS
    blackbox::cli)
target_include_directories(blackbox_cli_test PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}")
target_compile_definitions(blackbox_cli_test PRIVATE
  BLACKBOX_CLI_EXECUTABLE="$<TARGET_FILE:blackbox_cli_main>"
  BLACKBOX_EXAMPLES_DIR="${PROJECT_SOURCE_DIR}/examples")
# The process tests run the real executable.
add_dependencies(blackbox_cli_test blackbox_cli_main)

set(_bb_storage_tests
  storage/page_buffer_test.cpp
  storage/fault_injector_test.cpp
  storage/slotted_page_test.cpp
  storage/lru_k_replacer_test.cpp
  storage/buffer_pool_test.cpp
  storage/buffer_pool_stress_test.cpp
  storage/log_record_test.cpp
  storage/log_manager_test.cpp
  storage/recovery_test.cpp
  storage/b_plus_tree_test.cpp
  storage/b_plus_tree_concurrency_test.cpp
  storage/cdc_test.cpp
  storage/cdc_parquet_test.cpp
  storage/parquet_test.cpp
  storage/iceberg_test.cpp
  storage/lsm/lsm_components_test.cpp
  storage/lsm/lsm_tree_test.cpp
  storage/mvcc_test.cpp
  storage/sql/sql_binder_test.cpp
  storage/sql/sql_catalog_test.cpp
  storage/sql/sql_engine_test.cpp
  storage/sql/sql_lexer_test.cpp
  storage/sql/sql_optimizer_test.cpp
  storage/sql/sql_parser_test.cpp
  storage/sql/sql_roundtrip_test.cpp
  storage/sql/sql_types_test.cpp)
if(BLACKBOX_STORAGE_HAS_DISK_MANAGER)
  list(APPEND _bb_storage_tests
    storage/disk_manager_test.cpp
    storage/torn_write_test.cpp
    storage/buffer_pool_disk_test.cpp
    storage/wal_crash_test.cpp
    storage/lsm/lsm_directory_test.cpp)
endif()
blackbox_add_test(blackbox_storage_test
  SOURCES ${_bb_storage_tests}
  LIBS    blackbox::storage)
unset(_bb_storage_tests)
# parquet_test.cpp unit-tests the internal Parquet codecs (src/storage/parquet/*.hpp).
target_include_directories(blackbox_storage_test PRIVATE "${PROJECT_SOURCE_DIR}/src/storage")

if(BLACKBOX_STORAGE_HAS_DISK_MANAGER)
  # Child process for the WAL crash test: runs a workload until it kills itself.
  add_executable(blackbox_wal_crash_child storage/wal_crash_child.cpp)
  target_link_libraries(blackbox_wal_crash_child PRIVATE blackbox::storage blackbox::warnings)
  target_compile_definitions(blackbox_storage_test PRIVATE
    BLACKBOX_WAL_CRASH_CHILD="$<TARGET_FILE:blackbox_wal_crash_child>")
  add_dependencies(blackbox_storage_test blackbox_wal_crash_child)
endif()

# Multi-threaded ACID / MVCC stress suite: anomaly matrix, history checkers, deadlock watchdogs,
# crash images taken under concurrency. Portable, so it also runs under the tsan preset.
# BLACKBOX_STRESS_SCALE=<n> multiplies the iteration counts for soak runs.
add_executable(blackbox_stress_test
  stress/crash_recovery_test.cpp
  stress/deadlock_test.cpp
  stress/mvcc_anomaly_test.cpp
  stress/mvcc_history_test.cpp)
target_link_libraries(blackbox_stress_test PRIVATE
  blackbox::blackbox
  blackbox::storage
  blackbox::warnings
  GTest::gtest_main)
gtest_discover_tests(blackbox_stress_test
  DISCOVERY_MODE PRE_TEST
  PROPERTIES
    ENVIRONMENT "${BLACKBOX_TEST_ENVIRONMENT}"
    LABELS stress
    TIMEOUT 900)

# bb_lm (python/): stdlib-only Python packages, tested with unittest. One CTest
# entry per test module so failures are attributed. Skipped (with a warning)
# when no Python >= 3.10 interpreter is available.
# Prefer the interpreter first on PATH (the one `python -m bb_lm...` runs, with its installed
# packages) over the newest one in the Windows registry. Override with -DPython3_EXECUTABLE=.
set(Python3_FIND_STRATEGY LOCATION)
set(Python3_FIND_REGISTRY LAST)
find_package(Python3 3.10 COMPONENTS Interpreter)
if(Python3_Interpreter_FOUND)
  set(_bb_lm_tests
    test_normalization_pretokenize
    test_trainer
    test_tokenizer
    test_serialization
    test_chat
    test_cli
    test_vocab_32k)
  foreach(_mod IN LISTS _bb_lm_tests)
    add_test(NAME bb_lm.${_mod}
      COMMAND "${Python3_EXECUTABLE}" -B -m unittest -v ${_mod}
      WORKING_DIRECTORY "${PROJECT_SOURCE_DIR}/python/tests")
    set_tests_properties(bb_lm.${_mod} PROPERTIES
      ENVIRONMENT "PYTHONPATH=${PROJECT_SOURCE_DIR}/python;PYTHONIOENCODING=utf-8;PYTHONDONTWRITEBYTECODE=1"
      LABELS python
      TIMEOUT 300)
  endforeach()
  unset(_bb_lm_tests)

  # C++ bb-agent tokenizer / chat template vs Python bb_lm.tokenizer (stdlib only).
  add_test(NAME bb_lm.test_agent_parity
    COMMAND "${CMAKE_COMMAND}" -E env "BB_AGENT_PROBE=$<TARGET_FILE:blackbox_agent_probe>"
            "${Python3_EXECUTABLE}" -B -m unittest -v test_agent_parity
    WORKING_DIRECTORY "${PROJECT_SOURCE_DIR}/python/tests")
  set_tests_properties(bb_lm.test_agent_parity PROPERTIES
    ENVIRONMENT "PYTHONPATH=${PROJECT_SOURCE_DIR}/python;PYTHONIOENCODING=utf-8;PYTHONDONTWRITEBYTECODE=1;${BLACKBOX_TEST_ENVIRONMENT}"
    LABELS "python;agent"
    TIMEOUT 600)

  # python/chaos: plan generation, independent checkers, sweeps and shrinking around the C++
  # simulator bb-chaos (passed in BB_CHAOS).
  foreach(_mod IN ITEMS test_chaos_core test_chaos_harness test_chaos_bugs)
    add_test(NAME chaos.${_mod}
      COMMAND "${CMAKE_COMMAND}" -E env "BB_CHAOS=$<TARGET_FILE:blackbox_chaos_cli>"
              "${Python3_EXECUTABLE}" -B -m unittest -v ${_mod}
      WORKING_DIRECTORY "${PROJECT_SOURCE_DIR}/python/tests")
    set_tests_properties(chaos.${_mod} PROPERTIES
      ENVIRONMENT "PYTHONPATH=${PROJECT_SOURCE_DIR}/python;PYTHONIOENCODING=utf-8;PYTHONDONTWRITEBYTECODE=1;${BLACKBOX_TEST_ENVIRONMENT}"
      LABELS "python;chaos"
      TIMEOUT 900)
  endforeach()

  # python/pov: the proof-of-value orchestrator (make pov-benchmark): parsing, acceptance
  # criteria, deterministic report rendering, and a quick-profile run of the real drivers.
  if(BLACKBOX_BUILD_BENCHMARKS)
    add_test(NAME pov.test_pov
      COMMAND "${CMAKE_COMMAND}" -E env "BB_CHAOS=$<TARGET_FILE:blackbox_chaos_cli>"
              "BB_POV_BENCH=$<TARGET_FILE:blackbox_pov_bench>"
              "BB_INFERENCE_BENCH=$<TARGET_FILE:blackbox_inference_bench>"
              "${Python3_EXECUTABLE}" -B -m unittest -v test_pov
      WORKING_DIRECTORY "${PROJECT_SOURCE_DIR}/python/tests")
    set_tests_properties(pov.test_pov PROPERTIES
      ENVIRONMENT "PYTHONPATH=${PROJECT_SOURCE_DIR}/python;PYTHONIOENCODING=utf-8;PYTHONDONTWRITEBYTECODE=1;${BLACKBOX_TEST_ENVIRONMENT}"
      LABELS "python;pov"
      TIMEOUT 900)
  endif()

  # bb_lm.model / bb_lm.train need PyTorch. The runtime-parity and pipeline suites drive the
  # C++ engine through blackbox_lm_probe, passed in BB_LM_PROBE.
  execute_process(
    COMMAND "${Python3_EXECUTABLE}" -c "import torch, numpy"
    RESULT_VARIABLE _bb_torch_missing
    OUTPUT_QUIET ERROR_QUIET)
  if(_bb_torch_missing EQUAL 0)
    set(_bb_lm_torch_tests
      test_lm_model
      test_lm_optim
      test_lm_train
      test_lm_runtime_parity
      test_lm_pipeline)
    foreach(_mod IN LISTS _bb_lm_torch_tests)
      add_test(NAME bb_lm.${_mod}
        COMMAND "${CMAKE_COMMAND}" -E env "BB_LM_PROBE=$<TARGET_FILE:blackbox_lm_probe>"
                "${Python3_EXECUTABLE}" -B -m unittest -v ${_mod}
        WORKING_DIRECTORY "${PROJECT_SOURCE_DIR}/python/tests")
      set_tests_properties(bb_lm.${_mod} PROPERTIES
        ENVIRONMENT "PYTHONPATH=${PROJECT_SOURCE_DIR}/python;PYTHONIOENCODING=utf-8;PYTHONDONTWRITEBYTECODE=1;${BLACKBOX_TEST_ENVIRONMENT}"
        LABELS "python;torch"
        TIMEOUT 600)
    endforeach()
    unset(_bb_lm_torch_tests)
  else()
    message(WARNING "PyTorch/numpy not importable: bb_lm model/training tests are not registered")
  endif()
  unset(_bb_torch_missing)
else()
  message(WARNING "Python >= 3.10 not found: bb_lm Python tests are not registered")
endif()
