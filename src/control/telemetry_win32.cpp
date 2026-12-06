// Win32 SystemTelemetrySampler: GetSystemTimes (CPU), GlobalMemoryStatusEx (RAM), DXGI adapter
// descriptions (VRAM totals) and the PDH "GPU Adapter Memory" counter (VRAM usage).

#include "blackbox/control/telemetry.hpp"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <dxgi.h>
#include <pdh.h>
#include <pdhmsg.h>

#include <algorithm>
#include <chrono>
#include <vector>

namespace blackbox::control {

namespace {

std::uint64_t ticks_of(const FILETIME& t) noexcept {
    return (static_cast<std::uint64_t>(t.dwHighDateTime) << 32) | t.dwLowDateTime;
}

/// Releases a COM interface on scope exit.
template <typename T>
class ComPtr {
public:
    ComPtr() = default;
    ~ComPtr() {
        if (p_ != nullptr) {
            p_->Release();
        }
    }
    ComPtr(const ComPtr&) = delete;
    ComPtr& operator=(const ComPtr&) = delete;
    T* operator->() const noexcept { return p_; }
    [[nodiscard]] T* get() const noexcept { return p_; }
    void** out() noexcept { return reinterpret_cast<void**>(&p_); }
    T** typed_out() noexcept { return &p_; }

private:
    T* p_{nullptr};
};

}  // namespace

struct SystemTelemetrySampler::State {
    std::uint64_t idle{0};
    std::uint64_t kernel{0};
    std::uint64_t user{0};
    PDH_HQUERY query{nullptr};
    PDH_HCOUNTER dedicated{nullptr};
    bool pdh_ok{false};
    std::uint64_t vram_total{0};
    std::uint32_t gpus{0};
};

SystemTelemetrySampler::SystemTelemetrySampler() : state_(std::make_unique<State>()) {
    // VRAM totals do not change: read them once from DXGI.
    ComPtr<IDXGIFactory1> factory;
    if (CreateDXGIFactory1(IID_IDXGIFactory1, factory.out()) >= 0) {
        for (UINT i = 0;; ++i) {
            ComPtr<IDXGIAdapter1> adapter;
            if (factory->EnumAdapters1(i, adapter.typed_out()) < 0) {
                break;  // DXGI_ERROR_NOT_FOUND: no more adapters
            }
            DXGI_ADAPTER_DESC1 desc{};
            if (adapter->GetDesc1(&desc) >= 0 && (desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) == 0) {
                state_->vram_total += desc.DedicatedVideoMemory;
                ++state_->gpus;
            }
        }
    }
    // System-wide dedicated VRAM usage, summed over the counter's instances.
    if (PdhOpenQueryW(nullptr, 0, &state_->query) == ERROR_SUCCESS) {
        state_->pdh_ok = PdhAddEnglishCounterW(state_->query, L"\\GPU Adapter Memory(*)\\Dedicated Usage", 0,
                                               &state_->dedicated) == ERROR_SUCCESS;
    }
}

SystemTelemetrySampler::~SystemTelemetrySampler() {
    if (state_->query != nullptr) {
        PdhCloseQuery(state_->query);
    }
}

bool SystemTelemetrySampler::vram_usage_available() const noexcept { return state_->pdh_ok; }

std::error_code SystemTelemetrySampler::sample(Telemetry& out) {
    State& s = *state_;
    FILETIME idle_time{};
    FILETIME kernel_time{};
    FILETIME user_time{};
    if (GetSystemTimes(&idle_time, &kernel_time, &user_time) == 0) {
        return {static_cast<int>(GetLastError()), std::system_category()};
    }
    // Kernel time includes idle time.
    const std::uint64_t idle = ticks_of(idle_time) - s.idle;
    const std::uint64_t total = (ticks_of(kernel_time) - s.kernel) + (ticks_of(user_time) - s.user);
    s.idle = ticks_of(idle_time);
    s.kernel = ticks_of(kernel_time);
    s.user = ticks_of(user_time);
    out.cpu_basis_points =
        total == 0 ? 0u : static_cast<std::uint32_t>(((total - std::min(idle, total)) * 10'000u) / total);

    MEMORYSTATUSEX memory{};
    memory.dwLength = sizeof(memory);
    if (GlobalMemoryStatusEx(&memory) == 0) {
        return {static_cast<int>(GetLastError()), std::system_category()};
    }
    out.ram_total = memory.ullTotalPhys;
    out.ram_used = memory.ullTotalPhys - memory.ullAvailPhys;

    out.gpus = s.gpus;
    out.vram_total = s.vram_total;
    out.vram_used = 0;
    if (s.pdh_ok && PdhCollectQueryData(s.query) == ERROR_SUCCESS) {
        DWORD size = 0;
        DWORD count = 0;
        if (PdhGetFormattedCounterArrayW(s.dedicated, PDH_FMT_LARGE, &size, &count, nullptr) ==
            static_cast<PDH_STATUS>(PDH_MORE_DATA)) {
            // `size` is in bytes and covers the items plus their instance-name strings.
            std::vector<PDH_FMT_COUNTERVALUE_ITEM_W> buffer(size / sizeof(PDH_FMT_COUNTERVALUE_ITEM_W) + 1);
            size = static_cast<DWORD>(buffer.size() * sizeof(PDH_FMT_COUNTERVALUE_ITEM_W));
            PDH_FMT_COUNTERVALUE_ITEM_W* items = buffer.data();
            if (PdhGetFormattedCounterArrayW(s.dedicated, PDH_FMT_LARGE, &size, &count, items) == ERROR_SUCCESS) {
                for (DWORD i = 0; i < count; ++i) {
                    if (items[i].FmtValue.CStatus == ERROR_SUCCESS && items[i].FmtValue.largeValue > 0) {
                        out.vram_used += static_cast<std::uint64_t>(items[i].FmtValue.largeValue);
                    }
                }
            }
        }
    }
    out.sampled_at_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                            std::chrono::system_clock::now().time_since_epoch())
                            .count();
    return {};
}

}  // namespace blackbox::control
