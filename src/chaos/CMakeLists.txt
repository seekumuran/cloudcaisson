# bb-chaos: deterministic network-partition and fault-injection harness.
#
# blackbox_failpoints is the tiny hook library compiled into production modules (bb-control's
# RaftWal, bb-saga's SagaLog and SagaEngine): named fail points that cost one thread-local load
# when nothing is armed. blackbox_chaos is the simulator that drives the real Raft and saga code
# through a fault plan (SimDisk power-loss model, simulated network, replicated bank, saga
# worker), and bb-chaos is its command-line front end for python/chaos.

add_library(blackbox_failpoints STATIC
  fail_point.cpp)
add_library(blackbox::failpoints ALIAS blackbox_failpoints)
set_target_properties(blackbox_failpoints PROPERTIES OUTPUT_NAME bb-failpoints)
target_include_directories(blackbox_failpoints
  PUBLIC "$<BUILD_INTERFACE:${PROJECT_SOURCE_DIR}/include>")
target_compile_features(blackbox_failpoints PUBLIC cxx_std_20)
target_link_libraries(blackbox_failpoints PRIVATE blackbox::warnings)

add_library(blackbox_chaos STATIC
  plan.cpp
  sim.cpp
  sim_disk.cpp)
add_library(blackbox::chaos ALIAS blackbox_chaos)
set_target_properties(blackbox_chaos PROPERTIES OUTPUT_NAME bb-chaos-lib)
target_include_directories(blackbox_chaos
  PUBLIC "$<BUILD_INTERFACE:${PROJECT_SOURCE_DIR}/include>"
  PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}")
target_compile_features(blackbox_chaos PUBLIC cxx_std_20)
target_link_libraries(blackbox_chaos
  PUBLIC  blackbox::failpoints blackbox::storage blackbox::control blackbox::saga blackbox::contracts
  PRIVATE blackbox::warnings)

add_executable(blackbox_chaos_cli chaos_main.cpp)
set_target_properties(blackbox_chaos_cli PROPERTIES OUTPUT_NAME bb-chaos)
target_link_libraries(blackbox_chaos_cli PRIVATE blackbox::chaos blackbox::warnings)
