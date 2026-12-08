// ThreadSanitizer defaults compiled into every gtest binary of a TSan build (tests/CMakeLists.txt).
//
// The runtime calls these hooks at startup, so the settings hold however the binary is launched:
// from ctest (where older CMake releases split a multi-variable ENVIRONMENT property in
// gtest_discover_tests and silently drop TSAN_OPTIONS), from a debugger, or by hand. A
// TSAN_OPTIONS variable, when present, still overrides these defaults.

extern "C" {

const char* __tsan_default_options();
const char* __tsan_default_suppressions();

// Stop at the first report and keep the lock-order (potential deadlock) checker on, with both
// acquisition stacks in every report.
__attribute__((visibility("default"), used)) const char* __tsan_default_options() {
    return "halt_on_error=1:detect_deadlocks=1:second_deadlock_stack=1";
}

// Buffer-pool frame latches. TSan's lock-order checker keys mutexes by address, but a frame's
// latch protects whichever page the frame holds at the moment. B+tree latch coupling always
// latches a page before its right sibling (and only try-latches the other way), yet once frames
// are recycled for other pages the same two latch addresses are seen in both orders - even in a
// single-threaded test - and reported as a potential deadlock. Address order says nothing about
// page order here. Deadlock freedom of the latch protocol is tested directly by the buffer-pool
// stress tests and tests/stress/deadlock_test.cpp, which would hang (and hit their timeouts) on
// a real cycle. Data races on these frames are still reported: this suppresses only lock-order
// ("deadlock") reports whose stack goes through BufferPoolManager::fetch, where every blocking
// frame-latch acquisition happens.
__attribute__((visibility("default"), used)) const char* __tsan_default_suppressions() {
    return "deadlock:blackbox::storage::BufferPoolManager::fetch\n";
}

}  // extern "C"
