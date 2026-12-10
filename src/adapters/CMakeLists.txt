# bb-adapters: a strongly typed Canonical Enterprise Data Model (CDM) and bi-directional
# anti-corruption adapters for SAP S/4HANA (OData, IDoc), Oracle Fusion (REST, FBDI), Workday
# (Get_Workers SOAP) and Salesforce (sObject REST, Change Data Capture), emitting unified
# CloudCaisson events.

add_library(blackbox_adapters STATIC
  cdm.cpp
  formats.cpp
  gateway.cpp
  identity.cpp
  nse/bhavcopy.cpp
  nse_source.cpp
  oracle.cpp
  read.cpp
  salesforce.cpp
  sap.cpp
  sensor.cpp
  source.cpp
  types.cpp
  workday.cpp)
add_library(blackbox::adapters ALIAS blackbox_adapters)

set_target_properties(blackbox_adapters PROPERTIES OUTPUT_NAME bb-adapters)

target_include_directories(blackbox_adapters
  PUBLIC
    "$<BUILD_INTERFACE:${PROJECT_SOURCE_DIR}/include>"
  PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}")

target_compile_features(blackbox_adapters PUBLIC cxx_std_20)
target_link_libraries(blackbox_adapters
  PUBLIC  blackbox::contracts
  PRIVATE blackbox::saga blackbox::wire blackbox::warnings)

# NSE end-of-day data on the full stack (SQL storage, CDC, audit ledger, nl2sql policy, HITL).
add_subdirectory(nse)
