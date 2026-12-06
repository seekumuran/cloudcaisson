# bb-hitl: Human-in-the-Loop cryptographic approval gates. Ed25519 (RFC 8032) and SHA-512
# implemented directly; a durable, hash-chained approval log; quorum / role / tenant /
# separation-of-duties requirements; suspension of bb-saga workflow steps and of AI tool calls
# until signed off.

add_library(blackbox_hitl STATIC
  ed25519.cpp
  gate.cpp
  integrations.cpp
  sha512.cpp)
add_library(blackbox::hitl ALIAS blackbox_hitl)

set_target_properties(blackbox_hitl PROPERTIES OUTPUT_NAME bb-hitl)

target_include_directories(blackbox_hitl
  PUBLIC
    "$<BUILD_INTERFACE:${PROJECT_SOURCE_DIR}/include>"
  PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}")

target_compile_features(blackbox_hitl PUBLIC cxx_std_20)
target_link_libraries(blackbox_hitl
  PUBLIC  blackbox::saga blackbox::storage
  PRIVATE blackbox::contracts blackbox::policy blackbox::warnings)
