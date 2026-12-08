// Kernels: every kernel on every available ISA against a double-precision reference, at sizes
// chosen to hit every vector-tail path; AVX2/scalar parity; exact F16/BF16 conversions
// (exhaustive for F16); and the thread pool's coverage guarantee.

#include "blackbox/runtime/kernels.hpp"
#include "blackbox/runtime/thread_pool.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstring>
#include <random>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

namespace {

using namespace blackbox::runtime;
using kernels::Isa;

/// Explicit float -> double widening for the double-precision references.
double wide(float v) { return static_cast<double>(v); }

std::vector<Isa> isas() {
    std::vector<Isa> out{Isa::scalar};
    if (kernels::best_isa() == Isa::avx2) {
        out.push_back(Isa::avx2);
    }
    return out;
}

std::vector<float> random_vector(std::size_t n, std::uint32_t seed, float scale = 1.0f) {
    std::mt19937 rng(seed);
    std::uniform_real_distribution<float> dist(-scale, scale);
    std::vector<float> v(n);
    for (float& x : v) {
        x = dist(rng);
    }
    return v;
}

/// Weights in `dtype`, plus their exact F32 values.
struct Weights {
    std::vector<std::byte> bytes;
    std::vector<float> exact;
    kernels::Matrix matrix(std::size_t rows, std::size_t cols, DType dtype) const { return {bytes.data(), dtype, rows, cols}; }
};

Weights make_weights(std::size_t n, DType dtype, std::uint32_t seed) {
    const std::vector<float> v = random_vector(n, seed);
    Weights w;
    w.exact.resize(n);
    w.bytes.resize(n * (dtype == DType::F32 ? 4 : 2));
    for (std::size_t i = 0; i < n; ++i) {
        if (dtype == DType::F32) {
            std::memcpy(w.bytes.data() + i * 4, &v[i], 4);
            w.exact[i] = v[i];
        } else {
            const std::uint16_t h = dtype == DType::BF16 ? kernels::f32_to_bf16(v[i]) : kernels::f32_to_f16(v[i]);
            std::memcpy(w.bytes.data() + i * 2, &h, 2);
            w.exact[i] = dtype == DType::BF16 ? kernels::bf16_to_f32(h) : kernels::f16_to_f32(h);
        }
    }
    return w;
}

// ------------------------------------------------------------------------------- conversions

TEST(RuntimeKernels, F16ConversionIsExactForEveryBitPattern) {
    for (std::uint32_t bits = 0; bits <= 0xFFFF; ++bits) {
        const auto h = static_cast<std::uint16_t>(bits);
        const float f = kernels::f16_to_f32(h);
        const std::uint16_t back = kernels::f32_to_f16(f);
        if (std::isnan(f)) {
            EXPECT_TRUE((back & 0x7C00u) == 0x7C00u && (back & 0x3FFu) != 0) << bits;
            EXPECT_EQ(back & 0x8000u, h & 0x8000u);
        } else {
            ASSERT_EQ(back, h) << "bits " << bits << " value " << f;
        }
    }
    EXPECT_EQ(kernels::f16_to_f32(0x3C00), 1.0f);
    EXPECT_EQ(kernels::f16_to_f32(0x0001), std::ldexp(1.0f, -24));  // Smallest subnormal.
    EXPECT_EQ(kernels::f16_to_f32(0x7BFF), 65504.0f);
}

TEST(RuntimeKernels, F16AndBf16RoundToNearestEven) {
    // Halfway between 1 and the next half (1 + 2^-10) rounds to the even neighbour, 1.
    EXPECT_EQ(kernels::f32_to_f16(1.0f + std::ldexp(1.0f, -11)), 0x3C00);
    EXPECT_EQ(kernels::f32_to_f16(1.0f + 3 * std::ldexp(1.0f, -11)), 0x3C02);
    EXPECT_EQ(kernels::f32_to_f16(65519.0f), 0x7BFF);
    EXPECT_EQ(kernels::f32_to_f16(65520.0f), 0x7C00);  // Rounds up to infinity.
    EXPECT_EQ(kernels::f32_to_f16(std::ldexp(1.0f, -25)), 0x0000);       // Tie to even zero.
    EXPECT_EQ(kernels::f32_to_f16(std::ldexp(1.5f, -25)), 0x0001);
    EXPECT_EQ(kernels::f32_to_f16(-0.0f), 0x8000);
    EXPECT_EQ(kernels::f32_to_bf16(1.0f), 0x3F80);
    EXPECT_EQ(kernels::f32_to_bf16(1.0f + std::ldexp(1.0f, -8)), 0x3F80);      // Tie -> even.
    EXPECT_EQ(kernels::f32_to_bf16(1.0f + 3 * std::ldexp(1.0f, -8)), 0x3F82);  // Tie -> even (up).
    EXPECT_TRUE(std::isnan(kernels::bf16_to_f32(kernels::f32_to_bf16(std::nanf("")))));
    for (const float v : random_vector(1000, 7, 100.0f)) {
        const float r = kernels::bf16_to_f32(kernels::f32_to_bf16(v));
        EXPECT_LE(std::fabs(r - v), std::fabs(v) * std::ldexp(1.0f, -8)) << v;
    }
}

// ---------------------------------------------------------------------------------- GEMV/GEMM

TEST(RuntimeKernels, GemvAndGemmMatchADoubleReferenceOnEveryIsaAndDtype) {
    ThreadPool pool(4);
    const std::size_t shapes[][2] = {{1, 1}, {3, 7}, {4, 8}, {5, 9}, {37, 133}, {64, 256}, {130, 41}};
    for (const Isa isa : isas()) {
        const kernels::ScopedIsa scoped(isa);
        for (const DType dtype : {DType::F32, DType::BF16, DType::F16}) {
            for (const auto& shape : shapes) {
                const std::size_t rows = shape[0];
                const std::size_t cols = shape[1];
                SCOPED_TRACE(std::string(kernels::isa_name(isa)) + " " + std::string(dtype_name(dtype)) + " " +
                             std::to_string(rows) + "x" + std::to_string(cols));
                const Weights w = make_weights(rows * cols, dtype, static_cast<std::uint32_t>(rows * 31 + cols));
                constexpr std::size_t kBatch = 5;
                const std::vector<float> x = random_vector(kBatch * cols, 99);
                std::vector<double> ref(kBatch * rows);
                std::vector<double> mag(kBatch * rows);
                for (std::size_t b = 0; b < kBatch; ++b) {
                    for (std::size_t r = 0; r < rows; ++r) {
                        double s = 0;
                        double m = 0;
                        for (std::size_t c = 0; c < cols; ++c) {
                            s += wide(w.exact[r * cols + c]) * wide(x[b * cols + c]);
                            m += std::fabs(wide(w.exact[r * cols + c]) * wide(x[b * cols + c]));
                        }
                        ref[b * rows + r] = s;
                        mag[b * rows + r] = m;
                    }
                }
                const auto check = [&](const std::vector<float>& y, std::size_t batch) {
                    for (std::size_t i = 0; i < batch * rows; ++i) {
                        ASSERT_NEAR(wide(y[i]), ref[i], 1e-5 * (mag[i] + 1.0)) << "element " << i;
                    }
                };
                std::vector<float> y(rows);
                kernels::gemv(w.matrix(rows, cols, dtype), x.data(), y.data(), nullptr);
                check(y, 1);
                kernels::gemv(w.matrix(rows, cols, dtype), x.data(), y.data(), &pool);
                check(y, 1);
                for (std::size_t batch = 2; batch <= kBatch; ++batch) {
                    std::vector<float> yb(batch * rows);
                    kernels::gemm(w.matrix(rows, cols, dtype), x.data(), batch, yb.data(), &pool);
                    check(yb, batch);
                }
            }
        }
    }
}

TEST(RuntimeKernels, RowConversionMatchesTheExactValues) {
    for (const Isa isa : isas()) {
        const kernels::ScopedIsa scoped(isa);
        for (const DType dtype : {DType::F32, DType::BF16, DType::F16}) {
            const Weights w = make_weights(3 * 21, dtype, 5);
            std::vector<float> row(21);
            kernels::row_to_f32(w.matrix(3, 21, dtype), 2, row.data());
            for (std::size_t i = 0; i < 21; ++i) {
                ASSERT_EQ(row[i], w.exact[42 + i]);
            }
        }
    }
}

// ------------------------------------------------------------------------- elementwise kernels

TEST(RuntimeKernels, RmsNormSwigluSoftmaxAndRopeMatchReferences) {
    for (const Isa isa : isas()) {
        const kernels::ScopedIsa scoped(isa);
        SCOPED_TRACE(kernels::isa_name(isa));
        for (std::size_t n = 1; n <= 41; ++n) {
            const std::vector<float> x = random_vector(n, static_cast<std::uint32_t>(n), 3.0f);
            const std::vector<float> w = random_vector(n, static_cast<std::uint32_t>(n + 100));
            // RMSNorm.
            std::vector<float> out(n);
            kernels::rmsnorm(x.data(), w.data(), out.data(), n, 1e-5f);
            double ss = 0;
            for (const float v : x) {
                ss += wide(v) * wide(v);
            }
            const double scale = 1.0 / std::sqrt(ss / static_cast<double>(n) + 1e-5);
            for (std::size_t i = 0; i < n; ++i) {
                const double expect = wide(x[i]) * scale * wide(w[i]);
                ASSERT_NEAR(wide(out[i]), expect, 1e-5 * (1 + std::fabs(expect)));
            }
            // SwiGLU.
            std::vector<float> g = x;
            kernels::swiglu(g.data(), w.data(), n);
            for (std::size_t i = 0; i < n; ++i) {
                const double xi = wide(x[i]);
                ASSERT_NEAR(wide(g[i]), xi / (1 + std::exp(-xi)) * wide(w[i]), 1e-5 * (1 + std::fabs(xi)));
            }
            // Softmax.
            std::vector<float> p = x;
            kernels::softmax(p.data(), n);
            double mx = wide(x[0]);
            for (const float v : x) {
                mx = std::max(mx, wide(v));
            }
            double sum = 0;
            for (const float v : x) {
                sum += std::exp(wide(v) - mx);
            }
            double total = 0;
            for (std::size_t i = 0; i < n; ++i) {
                ASSERT_NEAR(wide(p[i]), std::exp(wide(x[i]) - mx) / sum, 1e-6);
                total += wide(p[i]);
            }
            ASSERT_NEAR(total, 1.0, 1e-5);
            // dot / axpy / add.
            double d = 0;
            for (std::size_t i = 0; i < n; ++i) {
                d += wide(x[i]) * wide(w[i]);
            }
            ASSERT_NEAR(wide(kernels::dot(x.data(), w.data(), n)), d, 1e-5 * (1 + std::fabs(d)));
            std::vector<float> y = w;
            kernels::axpy(0.5f, x.data(), y.data(), n);
            kernels::add(y.data(), x.data(), n);
            for (std::size_t i = 0; i < n; ++i) {
                ASSERT_NEAR(wide(y[i]), wide(w[i] + 1.5f * x[i]), 1e-5);
            }
        }
        // RoPE: rotate-half pairs (i, i + hd/2) by pos * theta^(-2i/hd).
        for (const std::size_t hd : {2u, 8u, 18u, 64u}) {
            const kernels::RopeTable table(hd, 50, 10000.0f);
            const std::vector<float> v = random_vector(3 * hd, static_cast<std::uint32_t>(hd));
            std::vector<float> r = v;
            kernels::rope(r.data(), 3, 37, table);
            const std::size_t half = hd / 2;
            for (std::size_t h = 0; h < 3; ++h) {
                for (std::size_t i = 0; i < half; ++i) {
                    const double angle = 37.0 * std::pow(10000.0, -2.0 * static_cast<double>(i) / static_cast<double>(hd));
                    const double x0 = wide(v[h * hd + i]);
                    const double x1 = wide(v[h * hd + i + half]);
                    ASSERT_NEAR(wide(r[h * hd + i]), x0 * std::cos(angle) - x1 * std::sin(angle), 1e-5);
                    ASSERT_NEAR(wide(r[h * hd + i + half]), x0 * std::sin(angle) + x1 * std::cos(angle), 1e-5);
                }
            }
        }
    }
    EXPECT_THROW(kernels::RopeTable(7, 4, 10000.0f), std::invalid_argument);
}

TEST(RuntimeKernels, VectorExpIsStableAtTheExtremes) {
    for (const Isa isa : isas()) {
        const kernels::ScopedIsa scoped(isa);
        std::vector<float> g = {-1000.0f, -90.0f, -20.0f, 0.0f, 20.0f, 90.0f, 1000.0f, -0.5f, 0.5f};
        const std::vector<float> up(g.size(), 2.0f);
        kernels::swiglu(g.data(), up.data(), g.size());
        for (const float v : g) {
            ASSERT_TRUE(std::isfinite(v));
        }
        EXPECT_NEAR(wide(g[0]), 0.0, 1e-6);
        EXPECT_NEAR(wide(g[6]), 2000.0, 1e-2);
        EXPECT_EQ(g[3], 0.0f);
        std::vector<float> big = {1e4f, 1e4f + 1.0f, -1e4f};
        kernels::softmax(big.data(), big.size());
        EXPECT_NEAR(wide(big[1]), 1.0 / (1.0 + std::exp(-1.0)), 1e-5);
        EXPECT_LT(big[2], 1e-30f);  // exp is clamped, not flushed: tiny but never NaN/inf.
        std::vector<float> one = {42.0f};
        kernels::softmax(one.data(), 1);
        EXPECT_EQ(one[0], 1.0f);
    }
}

TEST(RuntimeKernels, Avx2AgreesWithScalar) {
    if (kernels::best_isa() != Isa::avx2) {
        GTEST_SKIP() << "no AVX2 on this CPU";
    }
    const std::size_t rows = 96;
    const std::size_t cols = 300;
    const Weights w = make_weights(rows * cols, DType::BF16, 3);
    const std::vector<float> x = random_vector(3 * cols, 4);
    std::vector<float> a(3 * rows);
    std::vector<float> b(3 * rows);
    {
        const kernels::ScopedIsa s(Isa::scalar);
        EXPECT_EQ(kernels::active_isa(), Isa::scalar);
        kernels::gemm(w.matrix(rows, cols, DType::BF16), x.data(), 3, a.data(), nullptr);
    }
    EXPECT_EQ(kernels::active_isa(), Isa::avx2);  // Restored.
    kernels::gemm(w.matrix(rows, cols, DType::BF16), x.data(), 3, b.data(), nullptr);
    for (std::size_t i = 0; i < a.size(); ++i) {
        ASSERT_NEAR(wide(a[i]), wide(b[i]), 1e-4);
    }
}

// ---------------------------------------------------------------------------------- the pool

TEST(RuntimeThreadPool, EveryIndexRunsExactlyOnce) {
    ThreadPool pool(6);
    EXPECT_EQ(pool.size(), 6u);
    for (const std::size_t count : {0u, 1u, 5u, 64u, 1000u, 4097u}) {
        for (const std::size_t grain : {1u, 3u, 64u}) {
            std::vector<std::atomic<int>> hits(count);
            pool.parallel_for(count, grain, [&](std::size_t b, std::size_t e) {
                ASSERT_LE(e - b, grain);
                for (std::size_t i = b; i < e; ++i) {
                    hits[i].fetch_add(1);
                }
            });
            for (std::size_t i = 0; i < count; ++i) {
                ASSERT_EQ(hits[i].load(), 1) << count << "/" << grain << " index " << i;
            }
        }
    }
    // Concurrent callers are serialized, not interleaved.
    std::atomic<long> total{0};
    std::vector<std::thread> callers;
    for (int c = 0; c < 4; ++c) {
        callers.emplace_back([&] {
            for (int i = 0; i < 50; ++i) {
                pool.parallel_for(100, 7, [&](std::size_t b, std::size_t e) { total += static_cast<long>(e - b); });
            }
        });
    }
    for (std::thread& t : callers) {
        t.join();
    }
    EXPECT_EQ(total.load(), 4 * 50 * 100);
    ThreadPool inline_pool(1);
    int ran = 0;
    inline_pool.parallel_for(10, 3, [&](std::size_t b, std::size_t e) { ran += static_cast<int>(e - b); });
    EXPECT_EQ(ran, 10);
}

}  // namespace
