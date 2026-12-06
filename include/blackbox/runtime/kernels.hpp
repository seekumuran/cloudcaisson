#pragma once

// bb-runtime compute kernels for transformer inference.
//
// Every kernel has a portable scalar implementation (the reference) and an AVX2 + FMA (+ F16C)
// implementation chosen at run time from CPUID, so one binary runs everywhere and uses the vector
// units where they exist. The AVX2 code lives in its own translation unit compiled with
// -mavx2 -mfma -mf16c and is only entered after detection.
//
//   gemv     y = W x            decode: one token, memory-bound; 4 rows share each x load
//   gemm     Y = X W^T          prefill: a batch of tokens; 2 tokens x 4 rows register tile, so
//                               every weight load feeds two tokens (half the weight traffic)
//   rmsnorm  y = x / sqrt(mean(x^2) + eps) * w
//   rope     rotary position embedding, "rotate-half" (Llama / NeoX) layout: dimension i pairs
//            with i + head_dim/2; angles come from a precomputed RopeTable
//   swiglu   g = silu(g) * u, silu(x) = x * sigmoid(x), vectorized exp (Cephes polynomial,
//            ~1 ulp-scale relative error over the clamped range)
//   softmax  in place, max-subtracted
//
// Weights are row-major [rows, cols] in F32, BF16 or F16 (converted to F32 in registers; BF16 by
// a 16-bit shift, F16 with F16C). Activations are F32. Large matrix kernels split rows across an
// optional ThreadPool; every kernel is allocation-free and noexcept.

#include "blackbox/runtime/dtype.hpp"

#include <cstddef>
#include <cstdint>
#include <vector>

namespace blackbox::runtime {

class ThreadPool;

namespace kernels {

enum class Isa : std::uint8_t { scalar, avx2 };

/// The best instruction set this CPU supports (AVX2 needs AVX2 + FMA + F16C).
[[nodiscard]] Isa best_isa() noexcept;
/// The instruction set kernels currently use (best_isa() unless overridden).
[[nodiscard]] Isa active_isa() noexcept;
/// Forces an instruction set (clamped to what the CPU supports). For tests and benchmarks.
void set_isa(Isa isa) noexcept;
[[nodiscard]] const char* isa_name(Isa isa) noexcept;

/// RAII override of the active ISA.
class ScopedIsa {
public:
    explicit ScopedIsa(Isa isa) noexcept : previous_(active_isa()) { set_isa(isa); }
    ScopedIsa(const ScopedIsa&) = delete;
    ScopedIsa& operator=(const ScopedIsa&) = delete;
    ~ScopedIsa() { set_isa(previous_); }

private:
    Isa previous_;
};

/// A row-major weight matrix.
struct Matrix {
    const void* data = nullptr;
    DType dtype = DType::F32;   ///< F32, BF16 or F16.
    std::size_t rows = 0;
    std::size_t cols = 0;
};

/// y[rows] = W x[cols].
void gemv(const Matrix& w, const float* x, float* y, ThreadPool* pool) noexcept;
/// y[batch, rows] = x[batch, cols] W^T.
void gemm(const Matrix& w, const float* x, std::size_t batch, float* y, ThreadPool* pool) noexcept;
/// One row of W converted to F32 (embedding lookup).
void row_to_f32(const Matrix& w, std::size_t row, float* out) noexcept;

void rmsnorm(const float* x, const float* weight, float* out, std::size_t n, float eps) noexcept;
void swiglu(float* gate, const float* up, std::size_t n) noexcept;
void softmax(float* x, std::size_t n) noexcept;
[[nodiscard]] float dot(const float* a, const float* b, std::size_t n) noexcept;
/// y += a * x
void axpy(float a, const float* x, float* y, std::size_t n) noexcept;
/// y += x
void add(float* y, const float* x, std::size_t n) noexcept;

/// cos/sin of pos * theta^(-2i/head_dim) for every position and i < head_dim/2.
class RopeTable {
public:
    RopeTable(std::size_t head_dim, std::size_t max_positions, float theta);
    [[nodiscard]] std::size_t head_dim() const noexcept { return head_dim_; }
    [[nodiscard]] std::size_t max_positions() const noexcept { return max_positions_; }
    [[nodiscard]] const float* cos(std::size_t pos) const noexcept { return cos_.data() + pos * (head_dim_ / 2); }
    [[nodiscard]] const float* sin(std::size_t pos) const noexcept { return sin_.data() + pos * (head_dim_ / 2); }

private:
    std::size_t head_dim_;
    std::size_t max_positions_;
    std::vector<float> cos_;
    std::vector<float> sin_;
};

/// Rotates `heads` consecutive head vectors of length table.head_dim() for position `pos`.
void rope(float* v, std::size_t heads, std::size_t pos, const RopeTable& table) noexcept;

/// Scalar conversions (exact; used by the scalar path and by tests).
[[nodiscard]] float bf16_to_f32(std::uint16_t bits) noexcept;
[[nodiscard]] std::uint16_t f32_to_bf16(float value) noexcept;   ///< Round to nearest even.
[[nodiscard]] float f16_to_f32(std::uint16_t bits) noexcept;
[[nodiscard]] std::uint16_t f32_to_f16(float value) noexcept;    ///< Round to nearest even.

}  // namespace kernels
}  // namespace blackbox::runtime
