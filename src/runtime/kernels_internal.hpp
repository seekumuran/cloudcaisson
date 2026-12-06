#pragma once

// The AVX2 kernel entry points (kernels_avx2.cpp, compiled with -mavx2 -mfma -mf16c). Only
// kernels.cpp calls them, and only after CPUID confirmed support. They take plain pointers and
// sizes: kernels_avx2.cpp deliberately includes no standard-library templates, so no inline
// function instantiated there with AVX2 instructions can be picked by the linker for code that
// runs on a CPU without AVX2.

#include <cstddef>
#include <cstdint>

namespace blackbox::runtime::kernels::avx2 {

/// dtype: 0 = F32, 1 = BF16, 2 = F16.
void gemv_rows(const void* w, int dtype, std::size_t cols, const float* x, float* y, std::size_t row_begin,
               std::size_t row_end) noexcept;
void gemm_rows(const void* w, int dtype, std::size_t cols, const float* x, std::size_t batch, float* y,
               std::size_t rows, std::size_t row_begin, std::size_t row_end) noexcept;
void row_to_f32(const void* row, int dtype, std::size_t cols, float* out) noexcept;
void rmsnorm(const float* x, const float* weight, float* out, std::size_t n, float eps) noexcept;
void swiglu(float* gate, const float* up, std::size_t n) noexcept;
void softmax(float* x, std::size_t n) noexcept;
float dot(const float* a, const float* b, std::size_t n) noexcept;
void axpy(float a, const float* x, float* y, std::size_t n) noexcept;
void add(float* y, const float* x, std::size_t n) noexcept;
void rope(float* v, std::size_t heads, std::size_t head_dim, const float* cos, const float* sin) noexcept;

}  // namespace blackbox::runtime::kernels::avx2
