# Sanitizer configuration.
#
# Flags are applied globally (add_compile_options / add_link_options) rather than
# per-target so that third-party code (GoogleTest, Google Benchmark) is built with
# the same instrumentation. Mixing instrumented and uninstrumented code produces
# false positives (e.g. ASan container-overflow annotations).

include_guard(GLOBAL)

set(BLACKBOX_SANITIZERS_ENABLED "none")

if(BLACKBOX_ENABLE_TSAN AND BLACKBOX_ENABLE_ASAN)
  message(FATAL_ERROR "ThreadSanitizer cannot be combined with AddressSanitizer. "
                      "Configure with -DBLACKBOX_ENABLE_ASAN=OFF -DBLACKBOX_ENABLE_TSAN=ON.")
endif()

if(BLACKBOX_ENABLE_TSAN AND WIN32)
  message(FATAL_ERROR "ThreadSanitizer is not supported on Windows targets. Run TSan builds on Linux or macOS.")
endif()

set(_bb_sanitizers "")
if(BLACKBOX_ENABLE_ASAN)
  list(APPEND _bb_sanitizers address)
endif()
if(BLACKBOX_ENABLE_UBSAN)
  list(APPEND _bb_sanitizers undefined)
endif()
if(BLACKBOX_ENABLE_TSAN)
  list(APPEND _bb_sanitizers thread)
endif()

if(_bb_sanitizers)
  if(MSVC)
    if(BLACKBOX_ENABLE_UBSAN OR BLACKBOX_ENABLE_TSAN)
      message(FATAL_ERROR "MSVC supports only AddressSanitizer. Disable UBSan/TSan or use clang.")
    endif()
    add_compile_options(/fsanitize=address /Zi)
    add_link_options(/INCREMENTAL:NO)
  else()
    list(JOIN _bb_sanitizers "," _bb_sanitizer_list)
    add_compile_options(
      -fsanitize=${_bb_sanitizer_list}
      -fno-omit-frame-pointer
      -fno-sanitize-recover=all   # any UB report fails the test instead of continuing
      -g)
    add_link_options(-fsanitize=${_bb_sanitizer_list})
  endif()
  list(JOIN _bb_sanitizers "+" BLACKBOX_SANITIZERS_ENABLED)
endif()

unset(_bb_sanitizers)
unset(_bb_sanitizer_list)
