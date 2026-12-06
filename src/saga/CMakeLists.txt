# bb-saga: event-sourced durable saga workflow engine. Multi-step state machines with
# exponential-backoff retries and compensating transactions, persisted as CRC-32C-framed event
# records and checkpoints on a bb-storage FileSystem.

add_library(blackbox_saga STATIC
  engine.cpp
  idempotency.cpp
  replay.cpp
  saga.cpp
  saga_log.cpp)
add_library(blackbox::saga ALIAS blackbox_saga)

set_target_properties(blackbox_saga PROPERTIES OUTPUT_NAME bb-saga)

target_include_directories(blackbox_saga
  PUBLIC
    "$<BUILD_INTERFACE:${PROJECT_SOURCE_DIR}/include>"
  PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}")

target_compile_features(blackbox_saga PUBLIC cxx_std_20)
target_link_libraries(blackbox_saga
  PUBLIC  blackbox::failpoints blackbox::storage blackbox::wire
  PRIVATE blackbox::warnings)
