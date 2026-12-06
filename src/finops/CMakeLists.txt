# bb-finops: real-time FinOps & unit-economics telemetry.
#
# blackbox_meter is the dependency-free metering core (thread CPU clocks, per-thread
# attribution switching, transaction scopes, the collector). It is linked privately by the
# instrumented modules: bb-runtime (ThreadPool workers charge the caller's transaction),
# bb-policy (RpcGuard: one transaction per RPC) and bb-agent (agent turns, tool calls, tokens).
# blackbox_finops adds exact pricing, unit-economics reports, exporters and metered I/O
# decorators for bb-storage and bb-runtime; bb-finops is the command-line front end.

add_library(blackbox_meter STATIC
  meter.cpp)
add_library(blackbox::meter ALIAS blackbox_meter)
set_target_properties(blackbox_meter PROPERTIES OUTPUT_NAME bb-meter)
target_include_directories(blackbox_meter
  PUBLIC "$<BUILD_INTERFACE:${PROJECT_SOURCE_DIR}/include>")
target_compile_features(blackbox_meter PUBLIC cxx_std_20)
target_link_libraries(blackbox_meter PRIVATE blackbox::warnings)

add_library(blackbox_finops STATIC
  finops.cpp)
add_library(blackbox::finops ALIAS blackbox_finops)
set_target_properties(blackbox_finops PROPERTIES OUTPUT_NAME bb-finops-lib)
target_include_directories(blackbox_finops
  PUBLIC "$<BUILD_INTERFACE:${PROJECT_SOURCE_DIR}/include>")
target_compile_features(blackbox_finops PUBLIC cxx_std_20)
target_link_libraries(blackbox_finops
  PUBLIC  blackbox::meter blackbox::storage blackbox::runtime
  PRIVATE blackbox::contracts blackbox::warnings)

add_executable(blackbox_finops_cli finops_main.cpp)
set_target_properties(blackbox_finops_cli PROPERTIES OUTPUT_NAME bb-finops)
target_link_libraries(blackbox_finops_cli PRIVATE blackbox::finops blackbox::agent blackbox::warnings)
