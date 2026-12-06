# bb-contracts: declarative Service Contract parsing and validation.

add_library(blackbox_contracts STATIC
  contract.cpp
  dependency_graph.cpp
  diagnostic.cpp
  document.cpp
  json_parser.cpp
  network_address.cpp
  quantities.cpp
  resolution.cpp
  schema_support.cpp
  source_file.cpp
  text.cpp
  topology.cpp
  yaml_parser.cpp)
add_library(blackbox::contracts ALIAS blackbox_contracts)

set_target_properties(blackbox_contracts PROPERTIES OUTPUT_NAME bb-contracts)

target_include_directories(blackbox_contracts
  PUBLIC
    "$<BUILD_INTERFACE:${PROJECT_SOURCE_DIR}/include>"
  PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}")

target_compile_features(blackbox_contracts PUBLIC cxx_std_20)
target_link_libraries(blackbox_contracts PRIVATE blackbox::warnings)
