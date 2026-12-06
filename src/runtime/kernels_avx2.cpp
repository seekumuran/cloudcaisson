// AVX2 + FMA + F16C kernels. Compiled with -mavx2 -mfma -mf16c; entered only after CPUID says
// the CPU (and OS) support them. Everything here has internal linkage except the entry points in
// kernels_internal.hpp, and no standard-library header that defines inline functions is
// included, so no AVX-encoded copy of a shared inline function can leak into the rest of the
// program through the linker.

#include "kernels_internal.hpp"

#include <immintrin.h>

namespace blackbox::runtime::kernels::avx2 {

namespace {

enum : int { kF32 = 0, kBF16 = 1, kF16 = 2 };

inline float hsum(__m256 v) noexcept {
    __m128 lo = _mm256_castps256_ps128(v);
    const __m128 hi = _mm256_extractf128_ps(v, 1);
    lo = _mm_add_ps(lo, hi);
    __m128 shuf = _mm_movehdup_ps(lo);
    __m128 sums = _mm_add_ps(lo, shuf);
    shuf = _mm_movehl_ps(shuf, sums);
    sums = _mm_add_ss(sums, shuf);
    return _mm_cvtss_f32(sums);
}

inline __m128i load128(const void* p) noexcept { return _mm_loadu_si128(static_cast<const __m128i*>(p)); }

/// Eight consecutive weights starting at element `index`, as F32.
template <int D>
inline __m256 load8(const void* base, std::size_t index) noexcept {
    if constexpr (D == kF32) {
        return _mm256_loadu_ps(static_cast<const float*>(base) + index);
    } else if constexpr (D == kBF16) {
        const __m256i wide = _mm256_cvtepu16_epi32(load128(static_cast<const std::uint16_t*>(base) + index));
        return _mm256_castsi256_ps(_mm256_slli_epi32(wide, 16));
    } else {
        return _mm256_cvtph_ps(load128(static_cast<const std::uint16_t*>(base) + index));
    }
}

/// One weight, as F32 (tails).
template <int D>
inline float load1(const void* base, std::size_t index) noexcept {
    if constexpr (D == kF32) {
        return static_cast<const float*>(base)[index];
    } else if constexpr (D == kBF16) {
        const std::uint32_t bits = static_cast<std::uint32_t>(static_cast<const std::uint16_t*>(base)[index]) << 16;
        return _mm_cvtss_f32(_mm_castsi128_ps(_mm_cvtsi32_si128(static_cast<int>(bits))));
    } else {
        return _cvtsh_ss(static_cast<const std::uint16_t*>(base)[index]);
    }
}

/// Cephes-style expf: |relative error| ~ 2e-7 over [-87.3, 88.4]; inputs are clamped to it.
inline __m256 exp256(__m256 x) noexcept {
    x = _mm256_min_ps(_mm256_max_ps(x, _mm256_set1_ps(-87.3365447f)), _mm256_set1_ps(88.3762626f));
    __m256 fx = _mm256_fmadd_ps(x, _mm256_set1_ps(1.44269504088896341f), _mm256_set1_ps(0.5f));
    fx = _mm256_floor_ps(fx);
    x = _mm256_fnmadd_ps(fx, _mm256_set1_ps(0.693359375f), x);
    x = _mm256_fnmadd_ps(fx, _mm256_set1_ps(-2.12194440e-4f), x);
    __m256 y = _mm256_set1_ps(1.9875691500e-4f);
    y = _mm256_fmadd_ps(y, x, _mm256_set1_ps(1.3981999507e-3f));
    y = _mm256_fmadd_ps(y, x, _mm256_set1_ps(8.3334519073e-3f));
    y = _mm256_fmadd_ps(y, x, _mm256_set1_ps(4.1665795894e-2f));
    y = _mm256_fmadd_ps(y, x, _mm256_set1_ps(1.6666665459e-1f));
    y = _mm256_fmadd_ps(y, x, _mm256_set1_ps(5.0000001201e-1f));
    y = _mm256_fmadd_ps(y, _mm256_mul_ps(x, x), _mm256_add_ps(x, _mm256_set1_ps(1.0f)));
    const __m256i n = _mm256_slli_epi32(_mm256_add_epi32(_mm256_cvttps_epi32(fx), _mm256_set1_epi32(127)), 23);
    return _mm256_mul_ps(y, _mm256_castsi256_ps(n));
}

/// Loads n < 8 floats into a zero-padded vector.
inline __m256 load_partial(const float* p, std::size_t n) noexcept {
    alignas(32) float tmp[8] = {0, 0, 0, 0, 0, 0, 0, 0};
    for (std::size_t i = 0; i < n; ++i) {
        tmp[i] = p[i];
    }
    return _mm256_load_ps(tmp);
}

inline void store_partial(float* p, __m256 v, std::size_t n) noexcept {
    alignas(32) float tmp[8];
    _mm256_store_ps(tmp, v);
    for (std::size_t i = 0; i < n; ++i) {
        p[i] = tmp[i];
    }
}

template <int D>
float dot_row(const void* w, std::size_t base, const float* x, std::size_t cols) noexcept {
    __m256 a0 = _mm256_setzero_ps();
    __m256 a1 = _mm256_setzero_ps();
    std::size_t k = 0;
    for (; k + 16 <= cols; k += 16) {
        a0 = _mm256_fmadd_ps(load8<D>(w, base + k), _mm256_loadu_ps(x + k), a0);
        a1 = _mm256_fmadd_ps(load8<D>(w, base + k + 8), _mm256_loadu_ps(x + k + 8), a1);
    }
    for (; k + 8 <= cols; k += 8) {
        a0 = _mm256_fmadd_ps(load8<D>(w, base + k), _mm256_loadu_ps(x + k), a0);
    }
    float s = hsum(_mm256_add_ps(a0, a1));
    for (; k < cols; ++k) {
        s += load1<D>(w, base + k) * x[k];
    }
    return s;
}

template <int D>
void gemv_impl(const void* w, std::size_t cols, const float* x, float* y, std::size_t r0, std::size_t r1) noexcept {
    std::size_t r = r0;
    for (; r + 4 <= r1; r += 4) {
        const std::size_t b0 = r * cols;
        const std::size_t b1 = b0 + cols;
        const std::size_t b2 = b1 + cols;
        const std::size_t b3 = b2 + cols;
        __m256 a0 = _mm256_setzero_ps();
        __m256 a1 = _mm256_setzero_ps();
        __m256 a2 = _mm256_setzero_ps();
        __m256 a3 = _mm256_setzero_ps();
        std::size_t k = 0;
        for (; k + 8 <= cols; k += 8) {
            const __m256 xv = _mm256_loadu_ps(x + k);  // One x load feeds four rows.
            a0 = _mm256_fmadd_ps(load8<D>(w, b0 + k), xv, a0);
            a1 = _mm256_fmadd_ps(load8<D>(w, b1 + k), xv, a1);
            a2 = _mm256_fmadd_ps(load8<D>(w, b2 + k), xv, a2);
            a3 = _mm256_fmadd_ps(load8<D>(w, b3 + k), xv, a3);
        }
        float s0 = hsum(a0);
        float s1 = hsum(a1);
        float s2 = hsum(a2);
        float s3 = hsum(a3);
        for (; k < cols; ++k) {
            s0 += load1<D>(w, b0 + k) * x[k];
            s1 += load1<D>(w, b1 + k) * x[k];
            s2 += load1<D>(w, b2 + k) * x[k];
            s3 += load1<D>(w, b3 + k) * x[k];
        }
        y[r] = s0;
        y[r + 1] = s1;
        y[r + 2] = s2;
        y[r + 3] = s3;
    }
    for (; r < r1; ++r) {
        y[r] = dot_row<D>(w, r * cols, x, cols);
    }
}

template <int D>
void gemm_impl(const void* w, std::size_t cols, const float* x, std::size_t batch, float* y, std::size_t rows,
               std::size_t r0, std::size_t r1) noexcept {
    std::size_t r = r0;
    for (; r + 4 <= r1; r += 4) {
        const std::size_t wb[4] = {r * cols, (r + 1) * cols, (r + 2) * cols, (r + 3) * cols};
        std::size_t b = 0;
        for (; b + 2 <= batch; b += 2) {
            // 4 weight rows x 2 tokens: each weight load feeds two FMAs.
            const float* x0 = x + b * cols;
            const float* x1 = x0 + cols;
            __m256 acc[4][2];
            for (int i = 0; i < 4; ++i) {
                acc[i][0] = _mm256_setzero_ps();
                acc[i][1] = _mm256_setzero_ps();
            }
            std::size_t k = 0;
            for (; k + 8 <= cols; k += 8) {
                const __m256 xv0 = _mm256_loadu_ps(x0 + k);
                const __m256 xv1 = _mm256_loadu_ps(x1 + k);
                for (int i = 0; i < 4; ++i) {
                    const __m256 wv = load8<D>(w, wb[i] + k);
                    acc[i][0] = _mm256_fmadd_ps(wv, xv0, acc[i][0]);
                    acc[i][1] = _mm256_fmadd_ps(wv, xv1, acc[i][1]);
                }
            }
            for (int i = 0; i < 4; ++i) {
                float s0 = hsum(acc[i][0]);
                float s1 = hsum(acc[i][1]);
                for (std::size_t t = k; t < cols; ++t) {
                    const float wv = load1<D>(w, wb[i] + t);
                    s0 += wv * x0[t];
                    s1 += wv * x1[t];
                }
                y[b * rows + r + static_cast<std::size_t>(i)] = s0;
                y[(b + 1) * rows + r + static_cast<std::size_t>(i)] = s1;
            }
        }
        for (; b < batch; ++b) {
            gemv_impl<D>(w, cols, x + b * cols, y + b * rows, r, r + 4);
        }
    }
    for (; r < r1; ++r) {
        for (std::size_t b = 0; b < batch; ++b) {
            y[b * rows + r] = dot_row<D>(w, r * cols, x + b * cols, cols);
        }
    }
}

template <int D>
void to_f32_impl(const void* row, std::size_t cols, float* out) noexcept {
    std::size_t k = 0;
    for (; k + 8 <= cols; k += 8) {
        _mm256_storeu_ps(out + k, load8<D>(row, k));
    }
    for (; k < cols; ++k) {
        out[k] = load1<D>(row, k);
    }
}

}  // namespace

void gemv_rows(const void* w, int dtype, std::size_t cols, const float* x, float* y, std::size_t row_begin,
               std::size_t row_end) noexcept {
    switch (dtype) {
        case kF32: gemv_impl<kF32>(w, cols, x, y, row_begin, row_end); break;
        case kBF16: gemv_impl<kBF16>(w, cols, x, y, row_begin, row_end); break;
        default: gemv_impl<kF16>(w, cols, x, y, row_begin, row_end); break;
    }
}

void gemm_rows(const void* w, int dtype, std::size_t cols, const float* x, std::size_t batch, float* y,
               std::size_t rows, std::size_t row_begin, std::size_t row_end) noexcept {
    switch (dtype) {
        case kF32: gemm_impl<kF32>(w, cols, x, batch, y, rows, row_begin, row_end); break;
        case kBF16: gemm_impl<kBF16>(w, cols, x, batch, y, rows, row_begin, row_end); break;
        default: gemm_impl<kF16>(w, cols, x, batch, y, rows, row_begin, row_end); break;
    }
}

void row_to_f32(const void* row, int dtype, std::size_t cols, float* out) noexcept {
    switch (dtype) {
        case kF32: to_f32_impl<kF32>(row, cols, out); break;
        case kBF16: to_f32_impl<kBF16>(row, cols, out); break;
        default: to_f32_impl<kF16>(row, cols, out); break;
    }
}

float dot(const float* a, const float* b, std::size_t n) noexcept {
    __m256 a0 = _mm256_setzero_ps();
    __m256 a1 = _mm256_setzero_ps();
    __m256 a2 = _mm256_setzero_ps();
    __m256 a3 = _mm256_setzero_ps();
    std::size_t i = 0;
    for (; i + 32 <= n; i += 32) {
        a0 = _mm256_fmadd_ps(_mm256_loadu_ps(a + i), _mm256_loadu_ps(b + i), a0);
        a1 = _mm256_fmadd_ps(_mm256_loadu_ps(a + i + 8), _mm256_loadu_ps(b + i + 8), a1);
        a2 = _mm256_fmadd_ps(_mm256_loadu_ps(a + i + 16), _mm256_loadu_ps(b + i + 16), a2);
        a3 = _mm256_fmadd_ps(_mm256_loadu_ps(a + i + 24), _mm256_loadu_ps(b + i + 24), a3);
    }
    for (; i + 8 <= n; i += 8) {
        a0 = _mm256_fmadd_ps(_mm256_loadu_ps(a + i), _mm256_loadu_ps(b + i), a0);
    }
    float s = hsum(_mm256_add_ps(_mm256_add_ps(a0, a1), _mm256_add_ps(a2, a3)));
    for (; i < n; ++i) {
        s += a[i] * b[i];
    }
    return s;
}

void axpy(float a, const float* x, float* y, std::size_t n) noexcept {
    const __m256 av = _mm256_set1_ps(a);
    std::size_t i = 0;
    for (; i + 8 <= n; i += 8) {
        _mm256_storeu_ps(y + i, _mm256_fmadd_ps(av, _mm256_loadu_ps(x + i), _mm256_loadu_ps(y + i)));
    }
    for (; i < n; ++i) {
        y[i] += a * x[i];
    }
}

void add(float* y, const float* x, std::size_t n) noexcept {
    std::size_t i = 0;
    for (; i + 8 <= n; i += 8) {
        _mm256_storeu_ps(y + i, _mm256_add_ps(_mm256_loadu_ps(y + i), _mm256_loadu_ps(x + i)));
    }
    for (; i < n; ++i) {
        y[i] += x[i];
    }
}

void rmsnorm(const float* x, const float* weight, float* out, std::size_t n, float eps) noexcept {
    __m256 acc = _mm256_setzero_ps();
    std::size_t i = 0;
    for (; i + 8 <= n; i += 8) {
        const __m256 v = _mm256_loadu_ps(x + i);
        acc = _mm256_fmadd_ps(v, v, acc);
    }
    float ss = hsum(acc);
    for (; i < n; ++i) {
        ss += x[i] * x[i];
    }
    const float mean = ss / static_cast<float>(n) + eps;
    const float scale = 1.0f / _mm_cvtss_f32(_mm_sqrt_ss(_mm_set_ss(mean)));
    const __m256 sv = _mm256_set1_ps(scale);
    i = 0;
    for (; i + 8 <= n; i += 8) {
        _mm256_storeu_ps(out + i, _mm256_mul_ps(_mm256_mul_ps(_mm256_loadu_ps(x + i), sv), _mm256_loadu_ps(weight + i)));
    }
    for (; i < n; ++i) {
        out[i] = x[i] * scale * weight[i];
    }
}

void swiglu(float* gate, const float* up, std::size_t n) noexcept {
    const __m256 one = _mm256_set1_ps(1.0f);
    const __m256 zero = _mm256_setzero_ps();
    std::size_t i = 0;
    const auto step = [&](__m256 g, __m256 u) noexcept {
        const __m256 sig = _mm256_div_ps(one, _mm256_add_ps(one, exp256(_mm256_sub_ps(zero, g))));
        return _mm256_mul_ps(_mm256_mul_ps(g, sig), u);
    };
    for (; i + 8 <= n; i += 8) {
        _mm256_storeu_ps(gate + i, step(_mm256_loadu_ps(gate + i), _mm256_loadu_ps(up + i)));
    }
    if (i < n) {
        store_partial(gate + i, step(load_partial(gate + i, n - i), load_partial(up + i, n - i)), n - i);
    }
}

void softmax(float* x, std::size_t n) noexcept {
    if (n == 0) {
        return;
    }
    float mx = x[0];
    std::size_t i = 0;
    if (n >= 8) {
        __m256 mv = _mm256_loadu_ps(x);
        for (i = 8; i + 8 <= n; i += 8) {
            mv = _mm256_max_ps(mv, _mm256_loadu_ps(x + i));
        }
        alignas(32) float lanes[8];
        _mm256_store_ps(lanes, mv);
        for (const float v : lanes) {
            mx = v > mx ? v : mx;
        }
    }
    for (; i < n; ++i) {
        mx = x[i] > mx ? x[i] : mx;
    }
    const __m256 mxv = _mm256_set1_ps(mx);
    __m256 sum = _mm256_setzero_ps();
    i = 0;
    for (; i + 8 <= n; i += 8) {
        const __m256 e = exp256(_mm256_sub_ps(_mm256_loadu_ps(x + i), mxv));
        _mm256_storeu_ps(x + i, e);
        sum = _mm256_add_ps(sum, e);
    }
    float total = hsum(sum);
    if (i < n) {
        // Padding lanes hold exp(0 - max) of zeros; only the n - i real lanes are summed.
        alignas(32) float tail[8];
        _mm256_store_ps(tail, exp256(_mm256_sub_ps(load_partial(x + i, n - i), mxv)));
        for (std::size_t t = 0; t < n - i; ++t) {
            x[i + t] = tail[t];
            total += tail[t];
        }
    }
    const __m256 inv = _mm256_set1_ps(1.0f / total);
    i = 0;
    for (; i + 8 <= n; i += 8) {
        _mm256_storeu_ps(x + i, _mm256_mul_ps(_mm256_loadu_ps(x + i), inv));
    }
    const float inv_s = 1.0f / total;
    for (; i < n; ++i) {
        x[i] *= inv_s;
    }
}

void rope(float* v, std::size_t heads, std::size_t head_dim, const float* cos, const float* sin) noexcept {
    const std::size_t half = head_dim / 2;
    for (std::size_t h = 0; h < heads; ++h) {
        float* lo = v + h * head_dim;
        float* hi = lo + half;
        std::size_t i = 0;
        for (; i + 8 <= half; i += 8) {
            const __m256 c = _mm256_loadu_ps(cos + i);
            const __m256 s = _mm256_loadu_ps(sin + i);
            const __m256 x0 = _mm256_loadu_ps(lo + i);
            const __m256 x1 = _mm256_loadu_ps(hi + i);
            _mm256_storeu_ps(lo + i, _mm256_fmsub_ps(x0, c, _mm256_mul_ps(x1, s)));
            _mm256_storeu_ps(hi + i, _mm256_fmadd_ps(x0, s, _mm256_mul_ps(x1, c)));
        }
        for (; i < half; ++i) {
            const float x0 = lo[i];
            const float x1 = hi[i];
            lo[i] = x0 * cos[i] - x1 * sin[i];
            hi[i] = x0 * sin[i] + x1 * cos[i];
        }
    }
}

}  // namespace blackbox::runtime::kernels::avx2
