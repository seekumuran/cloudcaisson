# bb-workflow: generic, source-agnostic ingest -> validate -> compute -> store (+ audit) saga,
# built on bb-saga and the bb-adapters Adapter interface. Not specific to any one data source.

add_library(blackbox_workflow STATIC
  computed_metric.cpp
  metrics.cpp)
add_library(blackbox::workflow ALIAS blackbox_workflow)

set_target_properties(blackbox_workflow PROPERTIES OUTPUT_NAME bb-workflow)

target_include_directories(blackbox_workflow
  PUBLIC
    "$<BUILD_INTERFACE:${PROJECT_SOURCE_DIR}/include>")

target_compile_features(blackbox_workflow PUBLIC cxx_std_20)
target_link_libraries(blackbox_workflow
  PUBLIC  blackbox::adapters blackbox::ledger blackbox::saga
  PRIVATE blackbox::warnings)
