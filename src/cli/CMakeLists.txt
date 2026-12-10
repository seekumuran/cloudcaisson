# bb-cli: the `blackbox` command-line control client.

add_library(blackbox_cli STATIC
  cli.cpp
  inspect.cpp
  json_writer.cpp
  metrics.cpp
  nse.cpp
  plan.cpp
  render.cpp
  validate.cpp)
add_library(blackbox::cli ALIAS blackbox_cli)

set_target_properties(blackbox_cli PROPERTIES OUTPUT_NAME bb-cli)

target_include_directories(blackbox_cli
  PUBLIC
    "$<BUILD_INTERFACE:${PROJECT_SOURCE_DIR}/include>"
  PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}")

target_compile_features(blackbox_cli PUBLIC cxx_std_20)
target_link_libraries(blackbox_cli
  PUBLIC  blackbox::contracts
  PRIVATE blackbox::blackbox blackbox::warnings)

# The executable target is not named `blackbox` because that is the library target;
# OUTPUT_NAME gives the binary its user-facing name.
add_executable(blackbox_cli_main main.cpp)
set_target_properties(blackbox_cli_main PROPERTIES OUTPUT_NAME blackbox)
target_link_libraries(blackbox_cli_main PRIVATE blackbox::cli blackbox::warnings)
