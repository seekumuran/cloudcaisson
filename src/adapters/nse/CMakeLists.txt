# blackbox::nse - NSE bhavcopy loading and governed questions over the CloudCaisson stack
# (the bhavcopy parser itself is part of blackbox::adapters).

add_library(blackbox_nse STATIC
  platform.cpp)
add_library(blackbox::nse ALIAS blackbox_nse)

set_target_properties(blackbox_nse PROPERTIES OUTPUT_NAME bb-nse)

target_include_directories(blackbox_nse
  PUBLIC
    "$<BUILD_INTERFACE:${PROJECT_SOURCE_DIR}/include>")

target_compile_features(blackbox_nse PUBLIC cxx_std_20)
target_link_libraries(blackbox_nse
  PUBLIC  blackbox::adapters blackbox::policy blackbox::storage
  PRIVATE blackbox::contracts blackbox::hitl blackbox::ledger blackbox::nl2sql blackbox::saga blackbox::warnings)
