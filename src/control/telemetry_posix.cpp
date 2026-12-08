// SystemTelemetrySampler for Linux and macOS.
//
// Linux:
//   * CPU:  /proc/stat aggregate "cpu" line, delta between samples. Busy = everything but idle
//           and iowait; guest/guest_nice are skipped because the kernel already counts them in
//           user/nice. The first sample covers the time since boot.
//   * RAM:  /proc/meminfo — MemTotal, and MemTotal - MemAvailable as used (MemAvailable is the
//           kernel's estimate of memory obtainable without swapping; page cache is not "used").
//   * VRAM: NVML (libnvidia-ml.so.1) when the NVIDIA driver is installed, opened with dlopen at
//           run time — there is no link-time dependency, and machines without the driver simply
//           report zero GPUs. Totals and usage come from nvmlDeviceGetMemoryInfo per device.
// macOS:
//   * CPU:  host_statistics(HOST_CPU_LOAD_INFO) tick deltas.
//   * RAM:  hw.memsize, and (active + wired + compressor) pages as used — the figure Activity
//           Monitor calls "Memory Used".
//   * VRAM: Apple GPUs share system memory (unified memory), so no separate VRAM is reported.

#include "blackbox/control/telemetry.hpp"

#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <cinttypes>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>

#if defined(__linux__)
#include <dlfcn.h>

#include <fstream>
#include <sstream>
#elif defined(__APPLE__)
#include <mach/mach.h>
#include <sys/sysctl.h>
#include <sys/types.h>
#else
#error "telemetry_posix.cpp supports Linux and macOS"
#endif

namespace blackbox::control {

namespace {

std::int64_t now_ms() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch())
        .count();
}

std::uint32_t busy_basis_points(std::uint64_t busy, std::uint64_t total) noexcept {
    return total == 0 ? 0u : static_cast<std::uint32_t>((std::min(busy, total) * 10'000u) / total);
}

#if defined(__linux__)

/// The NVML entry points used here, resolved with dlsym. Types mirror nvml.h (stable ABI).
struct Nvml {
    using Device = void*;
    struct Memory {
        unsigned long long total;
        unsigned long long free;
        unsigned long long used;
    };
    using InitFn = int (*)();
    using ShutdownFn = int (*)();
    using CountFn = int (*)(unsigned int*);
    using HandleFn = int (*)(unsigned int, Device*);
    using MemoryFn = int (*)(Device, Memory*);

    void* library{nullptr};
    ShutdownFn shutdown{nullptr};
    CountFn count{nullptr};
    HandleFn handle{nullptr};
    MemoryFn memory{nullptr};

    template <typename Fn>
    bool resolve(Fn& out, const char* name) {
        // dlsym returns an object pointer; POSIX guarantees it converts to a function pointer.
        void* symbol = ::dlsym(library, name);
        std::memcpy(&out, &symbol, sizeof(out));
        return symbol != nullptr;
    }

    /// Loads the driver library and initialises NVML; false (and fully unloaded) if absent.
    bool open() {
        library = ::dlopen("libnvidia-ml.so.1", RTLD_NOW | RTLD_LOCAL);
        if (library == nullptr) {
            return false;
        }
        InitFn init = nullptr;
        if (resolve(init, "nvmlInit_v2") && resolve(shutdown, "nvmlShutdown") &&
            resolve(count, "nvmlDeviceGetCount_v2") && resolve(handle, "nvmlDeviceGetHandleByIndex_v2") &&
            resolve(memory, "nvmlDeviceGetMemoryInfo") && init() == 0) {
            return true;
        }
        ::dlclose(library);
        library = nullptr;
        return false;
    }

    void close() noexcept {
        if (library != nullptr) {
            shutdown();
            ::dlclose(library);
            library = nullptr;
        }
    }
};

#endif

}  // namespace

struct SystemTelemetrySampler::State {
    std::uint64_t busy{0};
    std::uint64_t total{0};
#if defined(__linux__)
    Nvml nvml;
    bool nvml_ok{false};
#endif
};

SystemTelemetrySampler::SystemTelemetrySampler() : state_(std::make_unique<State>()) {
#if defined(__linux__)
    state_->nvml_ok = state_->nvml.open();
#endif
}

SystemTelemetrySampler::~SystemTelemetrySampler() {
#if defined(__linux__)
    state_->nvml.close();
#endif
}

bool SystemTelemetrySampler::vram_usage_available() const noexcept {
#if defined(__linux__)
    return state_->nvml_ok;
#else
    return false;
#endif
}

#if defined(__linux__)

std::error_code SystemTelemetrySampler::sample(Telemetry& out) {
    State& s = *state_;

    std::ifstream stat("/proc/stat");
    std::string line;
    if (!stat || !std::getline(stat, line) || line.rfind("cpu ", 0) != 0) {
        return std::make_error_code(std::errc::io_error);
    }
    // cpu  user nice system idle iowait irq softirq steal guest guest_nice
    std::istringstream fields(line.substr(4));
    std::array<std::uint64_t, 8> ticks{};
    for (auto& value : ticks) {
        if (!(fields >> value)) {
            value = 0;  // older kernels have fewer columns
        }
    }
    std::uint64_t total = 0;
    for (const std::uint64_t value : ticks) {
        total += value;
    }
    const std::uint64_t idle = ticks[3] + ticks[4];
    const std::uint64_t busy = total - idle;
    out.cpu_basis_points = busy_basis_points(busy - std::min(s.busy, busy), total - std::min(s.total, total));
    s.busy = busy;
    s.total = total;

    std::ifstream meminfo("/proc/meminfo");
    std::uint64_t total_kib = 0;
    std::uint64_t available_kib = 0;
    bool have_total = false;
    bool have_available = false;
    while (std::getline(meminfo, line) && !(have_total && have_available)) {
        std::uint64_t value = 0;
        if (std::sscanf(line.c_str(), "MemTotal: %" SCNu64 " kB", &value) == 1) {
            total_kib = value;
            have_total = true;
        } else if (std::sscanf(line.c_str(), "MemAvailable: %" SCNu64 " kB", &value) == 1) {
            available_kib = value;
            have_available = true;
        }
    }
    if (!have_total || !have_available) {
        return std::make_error_code(std::errc::io_error);
    }
    out.ram_total = total_kib * 1024u;
    out.ram_used = (total_kib - std::min(available_kib, total_kib)) * 1024u;

    out.gpus = 0;
    out.vram_total = 0;
    out.vram_used = 0;
    unsigned int devices = 0;
    if (s.nvml_ok && s.nvml.count(&devices) == 0) {
        for (unsigned int i = 0; i < devices; ++i) {
            Nvml::Device device = nullptr;
            Nvml::Memory memory{};
            if (s.nvml.handle(i, &device) == 0 && s.nvml.memory(device, &memory) == 0) {
                ++out.gpus;
                out.vram_total += memory.total;
                out.vram_used += memory.used;
            }
        }
    }
    out.sampled_at_ms = now_ms();
    return {};
}

#else  // __APPLE__

std::error_code SystemTelemetrySampler::sample(Telemetry& out) {
    State& s = *state_;
    // mach_host_self() hands out a new send right on every call: release it on every path.
    struct HostPort {
        mach_port_t port{mach_host_self()};
        HostPort() = default;
        HostPort(const HostPort&) = delete;
        HostPort& operator=(const HostPort&) = delete;
        ~HostPort() { mach_port_deallocate(mach_task_self(), port); }
    } host_port;
    const mach_port_t host = host_port.port;

    host_cpu_load_info_data_t load{};
    mach_msg_type_number_t count = HOST_CPU_LOAD_INFO_COUNT;
    if (host_statistics(host, HOST_CPU_LOAD_INFO, reinterpret_cast<host_info_t>(&load), &count) != KERN_SUCCESS) {
        return std::make_error_code(std::errc::io_error);
    }
    std::uint64_t total = 0;
    for (const natural_t value : load.cpu_ticks) {
        total += value;
    }
    const std::uint64_t busy = total - load.cpu_ticks[CPU_STATE_IDLE];
    out.cpu_basis_points = busy_basis_points(busy - std::min(s.busy, busy), total - std::min(s.total, total));
    s.busy = busy;
    s.total = total;

    std::uint64_t memsize = 0;
    std::size_t length = sizeof(memsize);
    if (::sysctlbyname("hw.memsize", &memsize, &length, nullptr, 0) != 0) {
        return {errno, std::generic_category()};
    }
    vm_statistics64_data_t vm{};
    mach_msg_type_number_t vm_count = HOST_VM_INFO64_COUNT;
    vm_size_t page_size = 0;
    if (host_page_size(host, &page_size) != KERN_SUCCESS ||
        host_statistics64(host, HOST_VM_INFO64, reinterpret_cast<host_info64_t>(&vm), &vm_count) != KERN_SUCCESS) {
        return std::make_error_code(std::errc::io_error);
    }
    const std::uint64_t used_pages = std::uint64_t{vm.active_count} + vm.wire_count + vm.compressor_page_count;
    out.ram_total = memsize;
    out.ram_used = std::min<std::uint64_t>(used_pages * page_size, memsize);

    out.gpus = 0;
    out.vram_total = 0;
    out.vram_used = 0;
    out.sampled_at_ms = now_ms();
    return {};
}

#endif

}  // namespace blackbox::control
