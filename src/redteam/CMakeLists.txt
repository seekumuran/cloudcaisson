# bb-redteam: adversarial AI red-team and security verification suite. Builds a fully wired
# arena (bb-storage + bb-policy + bb-nl2sql + bb-hitl + bb-agent with an attacker-controlled
# model + an RpcGuard-fronted treasury) per scenario, fires the corpus (redteam/corpus/*.json)
# at it, checks per-step expectations plus independent oracles (write containment, canary
# leaks, control-token confinement, handler containment, log integrity) and verifies
# byte-identical fingerprints across repeated, reordered, multi-threaded runs.

add_library(blackbox_redteam STATIC
  arena.cpp
  corpus.cpp
  runner.cpp)
add_library(blackbox::redteam ALIAS blackbox_redteam)
set_target_properties(blackbox_redteam PROPERTIES OUTPUT_NAME bb-redteam-lib)
target_include_directories(blackbox_redteam
  PUBLIC "$<BUILD_INTERFACE:${PROJECT_SOURCE_DIR}/include>"
  PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}")
target_compile_features(blackbox_redteam PUBLIC cxx_std_20)
target_link_libraries(blackbox_redteam
  PUBLIC  blackbox::agent blackbox::policy blackbox::nl2sql blackbox::hitl blackbox::storage blackbox::saga
          blackbox::contracts
  PRIVATE blackbox::warnings)

add_executable(blackbox_redteam_cli redteam_main.cpp)
set_target_properties(blackbox_redteam_cli PROPERTIES OUTPUT_NAME bb-redteam)
target_link_libraries(blackbox_redteam_cli PRIVATE blackbox::redteam blackbox::warnings)
