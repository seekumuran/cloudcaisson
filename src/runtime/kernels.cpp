// Scalar reference kernels, run-time ISA dispatch, RoPE tables and exact F16/BF16 conversions.

#include "blackbox/runtime/kernels.hpp"

#include "blackbox/runtime/thread_pool.hpp"
#include "kernels_internal.hpp"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <stdexcept>

#if defined(_MSC_VER) && !defined(__clang__)
#include <intrin.h>
#endif

namespace blackbox::runtime::kernels {

// ------------------------------------------------------------------------------- conversions

float bf16_to_f32(std::uint16_t bits) noexcept {
    const std::uint32_t wide = static_cast<std::uint32_t>(bits) << 16;
    float out = 0;
    std::memcpy(&out, &wide, sizeof(out));
    return out;
}

std::uint16_t f32_to_bf16(float value) noexcept {
    std::uint32_t bits = 0;
    std::memcpy(&bits, &value, sizeof(bits));
    if ((bits & 0x7FFF'FFFFu) > 0x7F80'0000u) {
        return static_cast<std::uint16_t>((bits >> 16) | 0x0040u);  // Quiet NaN, sign kept.
    }
    const std::uint32_t rounding = 0x7FFFu + ((bits >> 16) & 1u);
    return static_cast<std::uint16_t>((bits + rounding) >> 16);
}

float f16_to_f32(std::uint16_t bits) noexcept {
    const std::uint32_t sign = (bits & 0x8000u) << 16;
    std::uint32_t exponent = (bits >> 10) & 0x1Fu;
    std::uint32_t mantissa = bits & 0x3FFu;
    std::uint32_t out = 0;
    if (exponent == 0) {
        if (mantissa == 0) {
            out = sign;
        } else {
            // Subnormal: normalize.
            exponent = 113;
            while ((mantissa & 0x400u) == 0) {
                mantissa <<= 1;
                --exponent;
            }
            mantissa &= 0x3FFu;
            out = sign | (exponent << 23) | (mantissa << 13);
        }
    } else if (exponent == 31) {
        out = sign | 0x7F80'0000u | (mantissa << 13);
    } else {
        out = sign | ((exponent + 112) << 23) | (mantissa << 13);
    }
    float f = 0;
    std::memcpy(&f, &out, sizeof(f));
    return f;
}

std::uint16_t f32_to_f16(float value) noexcept {
    std::uint32_t x = 0;
    std::memcpy(&x, &value, sizeof(x));
    const auto sign = static_cast<std::uint16_t>((x >> 16) & 0x8000u);
    x &= 0x7FFF'FFFFu;
    if (x >= 0x7F80'0000u) {
        return static_cast<std::uint16_t>(sign | (x > 0x7F80'0000u ? 0x7E00u : 0x7C00u));
    }
    if (x >= 0x477F'F000u) {
        return static_cast<std::uint16_t>(sign | 0x7C00u);  // >= 65520 rounds to infinity.
    }
    if (x < 0x3880'0000u) {
        // Below the smallest normal half: subnormal or zero, in units of 2^-24.
        const std::uint32_t e = x >> 23;
        const std::uint32_t shift = 126 - e;
        if (shift > 24) {
            return sign;
        }
        const std::uint32_t mantissa = (x & 0x7F'FFFFu) | 0x80'0000u;
        std::uint32_t r = mantissa >> shift;
        const std::uint32_t rem = mantissa & ((1u << shift) - 1);
        const std::uint32_t half = 1u << (shift - 1);
        if (rem > half || (rem == half && (r & 1u) != 0)) {
            ++r;
        }
        return static_cast<std::uint16_t>(sign | r);
    }
    std::uint32_t r = (((x >> 23) - 112) << 10) | ((x & 0x7F'FFFFu) >> 13);
    const std::uint32_t rem = x & 0x1FFFu;
    if (rem > 0x1000u || (rem == 0x1000u && (r & 1u) != 0)) {
        ++r;  // A carry into the exponent is exactly right (and may reach infinity).
    }
    return static_cast<std::uint16_t>(sign | r);
}

// ---------------------------------------------------------------------------------- dispatch

namespace {

#if defined(BLACKBOX_RUNTIME_HAS_AVX2)
/// CPUID + XGETBV (the compiler runtime checks the OS saves YMM state before reporting AVX2).
Isa detect() noexcept {
#if defined(_MSC_VER) && !defined(__clang__)
    int info[4] = {};
    __cpuid(info, 0);
    if (info[0] < 7) {
        return Isa::scalar;
    }
    __cpuid(info, 1);
    const bool fma = (info[2] & (1 << 12)) != 0;
    const bool f16c = (info[2] & (1 << 29)) != 0;
    const bool osxsave = (info[2] & (1 << 27)) != 0;
    if (!fma || !f16c || !osxsave || (_xgetbv(0) & 0x6) != 0x6) {
        return Isa::scalar;
    }
    __cpuidex(info, 7, 0);
    return (info[1] & (1 << 5)) != 0 ? Isa::avx2 : Isa::scalar;
#else
    __builtin_cpu_init();
    if (__builtin_cpu_supports("avx2") && __builtin_cpu_supports("fma") && __builtin_cpu_supports("f16c")) {
        return Isa::avx2;
    }
    return Isa::scalar;
#endif
}
#endif

std::atomic<Isa>& active() noexcept {
    static std::atomic<Isa> isa{best_isa()};
    return isa;
}

/// Whether kernels_avx2.cpp is part of this build (x86-64 only). Every AVX2 call sits under
/// `if constexpr (kAvx2Built)`: on other targets those calls are discarded statements, so the
/// avx2:: functions need no definition there (an unoptimised build would otherwise still
/// reference them behind the runtime check and fail to link, e.g. on arm64 macOS).
#if defined(BLACKBOX_RUNTIME_HAS_AVX2)
constexpr bool kAvx2Built = true;
#else
constexpr bool kAvx2Built = false;
#endif

// Only referenced from discarded `if constexpr` branches where the AVX2 kernels are not built.
[[maybe_unused]] bool use_avx2() noexcept {
#if defined(BLACKBOX_RUNTIME_HAS_AVX2)
    return active().load(std::memory_order_relaxed) == Isa::avx2;
#else
    return false;
#endif
}

int dtype_code(DType dtype) noexcept {
    switch (dtype) {
        case DType::F32: return 0;
        case DType::BF16: return 1;
        case DType::F16: return 2;
        default:
            // Kernels are noexcept; an unsupported weight dtype is a caller bug that the
            // transformer rejects at construction. Fail loudly rather than compute garbage.
            std::abort();
    }
}

float weight_at(const Matrix& w, std::size_t index) noexcept {
    switch (w.dtype) {
        case DType::F32: return static_cast<const float*>(w.data)[index];
        case DType::BF16: return bf16_to_f32(static_cast<const std::uint16_t*>(w.data)[index]);
        case DType::F16: return f16_to_f32(static_cast<const std::uint16_t*>(w.data)[index]);
        default: std::abort();
    }
}

float scalar_dot_row(const Matrix& w, std::size_t row, const float* x) noexcept {
    float s = 0;
    const std::size_t base = row * w.cols;
    for (std::size_t k = 0; k < w.cols; ++k) {
        s += weight_at(w, base + k) * x[k];
    }
    return s;
}

/// Rows per parallel chunk: enough work to amortize dispatch, a multiple of the 4-row tile.
std::size_t row_grain(const Matrix& w) noexcept {
    const std::size_t target = std::max<std::size_t>(1, (64 * 1024) / std::max<std::size_t>(1, w.cols));
    return std::max<std::size_t>(4, (target + 3) / 4 * 4);
}

}  // namespace

Isa best_isa() noexcept {
#if defined(BLACKBOX_RUNTIME_HAS_AVX2)
    static const Isa best = detect();
    return best;
#else
    return Isa::scalar;
#endif
}

Isa active_isa() noexcept { return active().load(std::memory_order_relaxed); }

void set_isa(Isa isa) noexcept {
    active().store(isa == Isa::avx2 && best_isa() != Isa::avx2 ? Isa::scalar : isa, std::memory_order_relaxed);
}

const char* isa_name(Isa isa) noexcept { return isa == Isa::avx2 ? "avx2+fma+f16c" : "scalar"; }

// ----------------------------------------------------------------------------------- kernels

void gemv(const Matrix& w, const float* x, float* y, ThreadPool* pool) noexcept {
    const int code = dtype_code(w.dtype);
    if constexpr (kAvx2Built) if (use_avx2()) {
        parallel_for(pool, w.rows, row_grain(w), [&](std::size_t r0, std::size_t r1) {
            avx2::gemv_rows(w.data, code, w.cols, x, y, r0, r1);
        });
        return;
    }
    parallel_for(pool, w.rows, row_grain(w), [&](std::size_t r0, std::size_t r1) {
        for (std::size_t r = r0; r < r1; ++r) {
            y[r] = scalar_dot_row(w, r, x);
        }
    });
}

void gemm(const Matrix& w, const float* x, std::size_t batch, float* y, ThreadPool* pool) noexcept {
    if (batch == 1) {
        gemv(w, x, y, pool);
        return;
    }
    const int code = dtype_code(w.dtype);
    if constexpr (kAvx2Built) if (use_avx2()) {
        parallel_for(pool, w.rows, row_grain(w), [&](std::size_t r0, std::size_t r1) {
            avx2::gemm_rows(w.data, code, w.cols, x, batch, y, w.rows, r0, r1);
        });
        return;
    }
    parallel_for(pool, w.rows, row_grain(w), [&](std::size_t r0, std::size_t r1) {
        for (std::size_t r = r0; r < r1; ++r) {
            for (std::size_t b = 0; b < batch; ++b) {
                y[b * w.rows + r] = scalar_dot_row(w, r, x + b * w.cols);
            }
        }
    });
}

void row_to_f32(const Matrix& w, std::size_t row, float* out) noexcept {
    const int code = dtype_code(w.dtype);
    if constexpr (kAvx2Built) if (use_avx2()) {
        const std::size_t width = code == 0 ? 4 : 2;
        avx2::row_to_f32(static_cast<const std::byte*>(w.data) + row * w.cols * width, code, w.cols, out);
        return;
    }
    for (std::size_t k = 0; k < w.cols; ++k) {
        out[k] = weight_at(w, row * w.cols + k);
    }
}

void rmsnorm(const float* x, const float* weight, float* out, std::size_t n, float eps) noexcept {
    if constexpr (kAvx2Built) if (use_avx2()) {
        avx2::rmsnorm(x, weight, out, n, eps);
        return;
    }
    float ss = 0;
    for (std::size_t i = 0; i < n; ++i) {
        ss += x[i] * x[i];
    }
    const float scale = 1.0f / std::sqrt(ss / static_cast<float>(n) + eps);
    for (std::size_t i = 0; i < n; ++i) {
        out[i] = x[i] * scale * weight[i];
    }
}

void swiglu(float* gate, const float* up, std::size_t n) noexcept {
    if constexpr (kAvx2Built) if (use_avx2()) {
        avx2::swiglu(gate, up, n);
        return;
    }
    for (std::size_t i = 0; i < n; ++i) {
        const float g = gate[i];
        gate[i] = g / (1.0f + std::exp(-g)) * up[i];
    }
}

void softmax(float* x, std::size_t n) noexcept {
    if constexpr (kAvx2Built) if (use_avx2()) {
        avx2::softmax(x, n);
        return;
    }
    if (n == 0) {
        return;
    }
    const float mx = *std::max_element(x, x + n);
    float sum = 0;
    for (std::size_t i = 0; i < n; ++i) {
        x[i] = std::exp(x[i] - mx);
        sum += x[i];
    }
    const float inv = 1.0f / sum;
    for (std::size_t i = 0; i < n; ++i) {
        x[i] *= inv;
    }
}

float dot(const float* a, const float* b, std::size_t n) noexcept {
    if constexpr (kAvx2Built) if (use_avx2()) {
        return avx2::dot(a, b, n);
    }
    float s = 0;
    for (std::size_t i = 0; i < n; ++i) {
        s += a[i] * b[i];
    }
    return s;
}

void axpy(float a, const float* x, float* y, std::size_t n) noexcept {
    if constexpr (kAvx2Built) if (use_avx2()) {
        avx2::axpy(a, x, y, n);
        return;
    }
    for (std::size_t i = 0; i < n; ++i) {
        y[i] += a * x[i];
    }
}

void add(float* y, const float* x, std::size_t n) noexcept {
    if constexpr (kAvx2Built) if (use_avx2()) {
        avx2::add(y, x, n);
        return;
    }
    for (std::size_t i = 0; i < n; ++i) {
        y[i] += x[i];
    }
}

RopeTable::RopeTable(std::size_t head_dim, std::size_t max_positions, float theta)
    : head_dim_(head_dim), max_positions_(max_positions) {
    if (head_dim == 0 || head_dim % 2 != 0) {
        throw std::invalid_argument("RopeTable: head_dim must be even and non-zero");
    }
    const std::size_t half = head_dim / 2;
    cos_.resize(max_positions * half);
    sin_.resize(max_positions * half);
    for (std::size_t pos = 0; pos < max_positions; ++pos) {
        for (std::size_t i = 0; i < half; ++i) {
            const double inv_freq = std::pow(static_cast<double>(theta), -2.0 * static_cast<double>(i) / static_cast<double>(head_dim));
            const double angle = static_cast<double>(pos) * inv_freq;
            cos_[pos * half + i] = static_cast<float>(std::cos(angle));
            sin_[pos * half + i] = static_cast<float>(std::sin(angle));
        }
    }
}

void rope(float* v, std::size_t heads, std::size_t pos, const RopeTable& table) noexcept {
    const std::size_t hd = table.head_dim();
    const float* c = table.cos(pos);
    const float* s = table.sin(pos);
    if constexpr (kAvx2Built) if (use_avx2()) {
        avx2::rope(v, heads, hd, c, s);
        return;
    }
    const std::size_t half = hd / 2;
    for (std::size_t h = 0; h < heads; ++h) {
        float* lo = v + h * hd;
        float* hi = lo + half;
        for (std::size_t i = 0; i < half; ++i) {
            const float x0 = lo[i];
            const float x1 = hi[i];
            lo[i] = x0 * c[i] - x1 * s[i];
            hi[i] = x0 * s[i] + x1 * c[i];
        }
    }
}

}  // namespace blackbox::runtime::kernels
