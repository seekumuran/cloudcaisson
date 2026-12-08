# bb-wire: CloudCaisson-RPC binary wire framing, async TCP reactor and multiplexed connections.

add_library(blackbox_wire STATIC
  buffer_slice.cpp
  crc32c.cpp
  frame.cpp
  frame_decoder.cpp)
add_library(blackbox::wire ALIAS blackbox_wire)

# The reactor needs a platform backend: IOCP on Windows, epoll (Linux) or kqueue (macOS/BSD)
# elsewhere. The connection layer (connection.cpp) is portable and sits on the backend's async
# TcpSocket/TcpListener/Reactor interface.
if(WIN32)
  target_sources(blackbox_wire PRIVATE
    connection.cpp
    net_common.cpp
    net_iocp.cpp)
  target_link_libraries(blackbox_wire PUBLIC ws2_32)
  set(BLACKBOX_WIRE_HAS_REACTOR ON CACHE INTERNAL "bb-wire has a TCP reactor backend for this platform")
elseif(UNIX)
  target_sources(blackbox_wire PRIVATE
    connection.cpp
    net_common.cpp
    net_posix.cpp)
  set(BLACKBOX_WIRE_HAS_REACTOR ON CACHE INTERNAL "bb-wire has a TCP reactor backend for this platform")
else()
  set(BLACKBOX_WIRE_HAS_REACTOR OFF CACHE INTERNAL "bb-wire has a TCP reactor backend for this platform")
  message(STATUS "bb-wire: no TCP reactor backend for ${CMAKE_SYSTEM_NAME}; building framing only")
endif()

set_target_properties(blackbox_wire PROPERTIES OUTPUT_NAME bb-wire)

target_include_directories(blackbox_wire
  PUBLIC
    "$<BUILD_INTERFACE:${PROJECT_SOURCE_DIR}/include>"
  PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}")

target_compile_features(blackbox_wire PUBLIC cxx_std_20)
target_link_libraries(blackbox_wire PRIVATE blackbox::warnings)
