add_subdirectory(contracts)
add_subdirectory(finops)
add_subdirectory(storage)
add_subdirectory(wire)
add_subdirectory(control)
add_subdirectory(sched)
add_subdirectory(saga)
add_subdirectory(adapters)
add_subdirectory(policy)
add_subdirectory(nl2sql)
add_subdirectory(hitl)
add_subdirectory(ledger)
add_subdirectory(workflow)
add_subdirectory(runtime)
add_subdirectory(agent)
add_subdirectory(chaos)
add_subdirectory(redteam)

configure_file(
  "${PROJECT_SOURCE_DIR}/cmake/version.hpp.in"
  "${PROJECT_BINARY_DIR}/generated/include/blackbox/version.hpp"
  @ONLY)

add_library(blackbox STATIC
  version.cpp)
add_library(blackbox::blackbox ALIAS blackbox)

target_include_directories(blackbox
  PUBLIC
    "$<BUILD_INTERFACE:${PROJECT_SOURCE_DIR}/include>"
    "$<BUILD_INTERFACE:${PROJECT_BINARY_DIR}/generated/include>"
  PRIVATE
    "${PROJECT_SOURCE_DIR}/src")

target_compile_features(blackbox PUBLIC cxx_std_20)
target_compile_definitions(blackbox PRIVATE
  BLACKBOX_SANITIZERS="${BLACKBOX_SANITIZERS_ENABLED}")
target_link_libraries(blackbox
  PUBLIC  blackbox::adapters blackbox::nse blackbox::agent blackbox::chaos blackbox::contracts blackbox::control blackbox::finops blackbox::hitl blackbox::ledger blackbox::nl2sql blackbox::policy blackbox::redteam blackbox::runtime blackbox::saga blackbox::sched blackbox::storage blackbox::wire blackbox::workflow
  PRIVATE blackbox::warnings)

add_subdirectory(cli)
