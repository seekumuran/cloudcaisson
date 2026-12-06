# Strict warning set, exposed as the interface target `blackbox::warnings`.
# Link it PRIVATE into every first-party target. It is deliberately NOT applied
# globally so third-party sources are not held to our warning policy.

include_guard(GLOBAL)

add_library(blackbox_warnings INTERFACE)
add_library(blackbox::warnings ALIAS blackbox_warnings)

set(_bb_gnu_like "$<OR:$<CXX_COMPILER_ID:GNU>,$<CXX_COMPILER_ID:Clang>,$<CXX_COMPILER_ID:AppleClang>>")
set(_bb_gcc      "$<CXX_COMPILER_ID:GNU>")
set(_bb_clang    "$<OR:$<CXX_COMPILER_ID:Clang>,$<CXX_COMPILER_ID:AppleClang>>")
set(_bb_msvc     "$<CXX_COMPILER_ID:MSVC>")

target_compile_options(blackbox_warnings INTERFACE
  # GCC + Clang
  $<${_bb_gnu_like}:
    -Wall
    -Wextra
    -Wpedantic
    -pedantic-errors
    -Wshadow
    -Wconversion
    -Wsign-conversion
    -Wold-style-cast
    -Wcast-align
    -Wcast-qual
    -Wnon-virtual-dtor
    -Woverloaded-virtual
    -Wnull-dereference
    -Wdouble-promotion
    -Wformat=2
    -Wimplicit-fallthrough
    -Wundef
    -Wmissing-declarations
    -Wunused
    -Wextra-semi>
  # GCC only
  $<${_bb_gcc}:
    -Wduplicated-cond
    -Wduplicated-branches
    -Wlogical-op
    -Wuseless-cast>
  # Clang only
  $<${_bb_clang}:
    -Wshorten-64-to-32
    -Wcomma
    -Wunreachable-code>
  # MSVC
  $<${_bb_msvc}:
    /W4
    /permissive-
    /Zc:__cplusplus
    /utf-8>)

if(BLACKBOX_WARNINGS_AS_ERRORS)
  target_compile_options(blackbox_warnings INTERFACE
    $<${_bb_gnu_like}:-Werror>
    $<${_bb_msvc}:/WX>)
endif()

unset(_bb_gnu_like)
unset(_bb_gcc)
unset(_bb_clang)
unset(_bb_msvc)
