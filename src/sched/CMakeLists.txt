# bb-sched: multi-dimensional bin-packing and affinity scheduler for Service Contracts, with
# failover driven by SWIM membership (bb-control).

add_library(blackbox_sched STATIC
  orchestrator.cpp
  scheduler.cpp)
add_library(blackbox::sched ALIAS blackbox_sched)

set_target_properties(blackbox_sched PROPERTIES OUTPUT_NAME bb-sched)

target_include_directories(blackbox_sched
  PUBLIC
    "$<BUILD_INTERFACE:${PROJECT_SOURCE_DIR}/include>"
  PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}")

target_compile_features(blackbox_sched PUBLIC cxx_std_20)
target_link_libraries(blackbox_sched
  PUBLIC  blackbox::contracts blackbox::control
  PRIVATE blackbox::warnings)
