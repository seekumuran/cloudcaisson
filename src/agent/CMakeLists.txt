# bb-agent: the Governed Agentic Runtime Bridge. A bb-lm model on bb-runtime proposes tool
# calls in the chat grammar; every call is mediated (identity, schema, agent and user policy via
# bb-policy, assessment against the system of record, spend caps, bb-hitl approval) and runs in
# a bb-policy-guarded bb-storage session; NL questions go through bb-nl2sql. Includes the C++
# twin of the bb-lm tokenizer and chat template (Unicode tables generated from Python's
# unicodedata by python/tools/gen_unicode_tables.py).

add_library(blackbox_agent STATIC
  bridge.cpp
  chat.cpp
  enterprise.cpp
  model.cpp
  tokenizer.cpp
  tools.cpp
  unicode.cpp)
add_library(blackbox::agent ALIAS blackbox_agent)

set_target_properties(blackbox_agent PROPERTIES OUTPUT_NAME bb-agent)

target_include_directories(blackbox_agent
  PUBLIC
    "$<BUILD_INTERFACE:${PROJECT_SOURCE_DIR}/include>"
  PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}")

target_compile_features(blackbox_agent PUBLIC cxx_std_20)
target_link_libraries(blackbox_agent
  PUBLIC  blackbox::runtime blackbox::policy blackbox::storage blackbox::nl2sql blackbox::hitl blackbox::saga
          blackbox::contracts
  PRIVATE blackbox::meter blackbox::warnings)
