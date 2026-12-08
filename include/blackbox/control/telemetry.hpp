#pragma once

// Node resource telemetry for the SWIM gossip (swim.hpp).
//
// TelemetrySampler is the host's source of a node's Telemetry; tests use fixed samplers.
// SystemTelemetrySampler (Win32, Linux, macOS) measures the machine. Win32:
//   * CPU:  system-wide utilisation from GetSystemTimes deltas between samples (the first
//           sample covers the time since boot);
//   * RAM:  GlobalMemoryStatusEx — total physical memory and total minus available;
//   * VRAM: totals from DXGI adapter descriptions (DedicatedVideoMemory of every hardware
//           adapter; the software rasterizer is skipped), usage from the system-wide
//           "\GPU Adapter Memory(*)\Dedicated Usage" performance counter (PDH).
//           Note: DXGI's own QueryVideoMemoryInfo reports only the calling process's usage,
//           which is not node health. Unified-memory GPUs (most integrated ones) have little
//           or no dedicated memory, so they report small totals and near-zero usage.
// Linux: /proc/stat (CPU), /proc/meminfo (RAM), NVML loaded at run time (VRAM, optional).
// macOS: host_statistics (CPU), hw.memsize + VM statistics (RAM); unified memory, no VRAM.
// See telemetry_posix.cpp for the exact definitions.

#include "blackbox/control/swim.hpp"

#include <memory>
#include <system_error>

namespace blackbox::control {

class TelemetrySampler {
public:
    TelemetrySampler() = default;
    virtual ~TelemetrySampler() = default;
    TelemetrySampler(const TelemetrySampler&) = delete;
    TelemetrySampler& operator=(const TelemetrySampler&) = delete;

    /// Fills everything but `version` (the SwimNode assigns it).
    virtual std::error_code sample(Telemetry& out) = 0;
};

#if defined(_WIN32) || defined(__linux__) || defined(__APPLE__)
#define BLACKBOX_HAS_SYSTEM_TELEMETRY 1
class SystemTelemetrySampler final : public TelemetrySampler {
public:
    SystemTelemetrySampler();
    ~SystemTelemetrySampler() override;
    std::error_code sample(Telemetry& out) override;

    /// Whether the GPU memory performance counter could be opened (VRAM usage is 0 if not).
    [[nodiscard]] bool vram_usage_available() const noexcept;

private:
    struct State;
    std::unique_ptr<State> state_;
};
#endif

}  // namespace blackbox::control
