# bb-ledger: an append-only SHA-256 Merkle-tree audit ledger (RFC 9162 trees, inclusion and
# consistency proofs, Ed25519-signed tree heads, a tamper-evident log, a consistency-checking
# monitor) and the sinks that record every request, policy decision, SQL statement, workflow
# transition and approval into it.

add_library(blackbox_ledger STATIC
  ledger.cpp
  merkle.cpp
  sinks.cpp)
add_library(blackbox::ledger ALIAS blackbox_ledger)

set_target_properties(blackbox_ledger PROPERTIES OUTPUT_NAME bb-ledger)

target_include_directories(blackbox_ledger
  PUBLIC
    "$<BUILD_INTERFACE:${PROJECT_SOURCE_DIR}/include>"
  PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}")

target_compile_features(blackbox_ledger PUBLIC cxx_std_20)
target_link_libraries(blackbox_ledger
  PUBLIC  blackbox::hitl blackbox::policy blackbox::saga blackbox::storage
  PRIVATE blackbox::wire blackbox::warnings)
