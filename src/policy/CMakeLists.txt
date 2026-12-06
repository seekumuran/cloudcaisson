# bb-policy: the centralized RBAC + ABAC policy engine. Signed credentials, a compiled policy
# (role hierarchy, grants, deny/permit rules with conditions, approval limits, dual control),
# a tamper-evident audit chain, and the enforcement points for every RPC (RpcGuard) and every
# database statement, row read and row write (PolicyAccessController).

add_library(blackbox_policy STATIC
  attributes.cpp
  condition.cpp
  credentials.cpp
  policy.cpp
  rpc_guard.cpp
  sql_guard.cpp)
add_library(blackbox::policy ALIAS blackbox_policy)

if(BLACKBOX_WIRE_HAS_REACTOR)
  target_sources(blackbox_policy PRIVATE rpc_attach.cpp)
endif()

set_target_properties(blackbox_policy PROPERTIES OUTPUT_NAME bb-policy)

target_include_directories(blackbox_policy
  PUBLIC
    "$<BUILD_INTERFACE:${PROJECT_SOURCE_DIR}/include>"
  PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}")

target_compile_features(blackbox_policy PUBLIC cxx_std_20)
target_link_libraries(blackbox_policy
  PUBLIC  blackbox::storage
  PRIVATE blackbox::contracts blackbox::meter blackbox::saga blackbox::wire blackbox::warnings)
