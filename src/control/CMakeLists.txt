# bb-control: control-plane consensus. A decoupled Raft state machine (no I/O, no threads),
# its wire codec and write-ahead log, and (with a reactor backend) RaftServer, which hosts it
# on CloudCaisson-RPC.

add_library(blackbox_control STATIC
  codec.cpp
  raft.cpp
  raft_codec.cpp
  raft_log.cpp
  raft_wal.cpp
  swim.cpp)
add_library(blackbox::control ALIAS blackbox_control)

# RaftServer runs on the bb-wire reactor, which has a backend only where the wire module built one.
if(BLACKBOX_WIRE_HAS_REACTOR)
  target_sources(blackbox_control PRIVATE raft_server.cpp swim_server.cpp)
endif()

if(WIN32)
  # SystemTelemetrySampler: CPU/RAM from Win32, VRAM totals from DXGI, VRAM usage from PDH.
  target_sources(blackbox_control PRIVATE telemetry_win32.cpp)
  target_link_libraries(blackbox_control PUBLIC dxgi pdh)
elseif(CMAKE_SYSTEM_NAME STREQUAL "Linux" OR APPLE)
  # SystemTelemetrySampler: /proc (Linux) or Mach host statistics (macOS). NVML is dlopen()ed at
  # run time, so only the dynamic loader is linked (part of libc on glibc >= 2.34).
  target_sources(blackbox_control PRIVATE telemetry_posix.cpp)
  target_link_libraries(blackbox_control PRIVATE ${CMAKE_DL_LIBS})
endif()

set_target_properties(blackbox_control PROPERTIES OUTPUT_NAME bb-control)

target_include_directories(blackbox_control
  PUBLIC
    "$<BUILD_INTERFACE:${PROJECT_SOURCE_DIR}/include>"
  PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}")

target_compile_features(blackbox_control PUBLIC cxx_std_20)
target_link_libraries(blackbox_control
  PUBLIC  blackbox::failpoints blackbox::storage blackbox::wire
  PRIVATE blackbox::warnings)
