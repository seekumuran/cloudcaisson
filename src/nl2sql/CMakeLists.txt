# bb-nl2sql: the deterministic natural-language-to-SQL compiler. English questions and
# structured intent JSON lower to a catalog-checked IR, then to a SELECT AST into which
# row-level security and dynamic data masking are injected; mutations are refused at every
# entry and the final SQL is re-parsed and bound against the live catalog.

add_library(blackbox_nl2sql STATIC
  compiler.cpp
  intent.cpp
  lower.cpp
  question.cpp
  security.cpp
  semantic.cpp
  text.cpp)
add_library(blackbox::nl2sql ALIAS blackbox_nl2sql)

set_target_properties(blackbox_nl2sql PROPERTIES OUTPUT_NAME bb-nl2sql)

target_include_directories(blackbox_nl2sql
  PUBLIC
    "$<BUILD_INTERFACE:${PROJECT_SOURCE_DIR}/include>"
  PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}")

target_compile_features(blackbox_nl2sql PUBLIC cxx_std_20)
target_link_libraries(blackbox_nl2sql
  PUBLIC  blackbox::storage
  PRIVATE blackbox::contracts blackbox::saga blackbox::warnings)
