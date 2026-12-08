#include "blackbox/hitl/ed25519.hpp"

#include <cstring>

namespace blackbox::hitl::ed25519 {

namespace {

// ------------------------------------------------------------------------------------ field
//
// An element of GF(2^255 - 19) as 16 signed limbs of nominally 16 bits: value = sum l[i] 2^(16 i).

using Fe = std::array<std::int64_t, 16>;
using Bytes32 = std::array<std::byte, 32>;

Fe fe(std::int64_t small) noexcept {
    Fe o{};
    o[0] = small;
    return o;
}

/// Propagates carries; 2^256 = 38 (mod p) folds the top carry back into limb 0.
void carry(Fe& o) noexcept {
    for (std::size_t i = 0; i < 16; ++i) {
        const std::int64_t c = o[i] >> 16;  // arithmetic shift: floor division
        o[i] -= c * 65536;
        if (i < 15) {
            o[i + 1] += c;
        } else {
            o[0] += 38 * c;
        }
    }
}

Fe add(const Fe& a, const Fe& b) noexcept {
    Fe o;
    for (std::size_t i = 0; i < 16; ++i) {
        o[i] = a[i] + b[i];
    }
    return o;
}

Fe sub(const Fe& a, const Fe& b) noexcept {
    Fe o;
    for (std::size_t i = 0; i < 16; ++i) {
        o[i] = a[i] - b[i];
    }
    return o;
}

Fe mul(const Fe& a, const Fe& b) noexcept {
    std::array<std::int64_t, 31> t{};
    for (std::size_t i = 0; i < 16; ++i) {
        for (std::size_t j = 0; j < 16; ++j) {
            t[i + j] += a[i] * b[j];
        }
    }
    for (std::size_t i = 0; i < 15; ++i) {
        t[i] += 38 * t[i + 16];
    }
    Fe o;
    for (std::size_t i = 0; i < 16; ++i) {
        o[i] = t[i];
    }
    carry(o);
    carry(o);
    return o;
}

Fe square(const Fe& a) noexcept { return mul(a, a); }

/// Constant-time: swaps p and q when bit == 1.
void cswap(Fe& p, Fe& q, std::int64_t bit) noexcept {
    const std::int64_t mask = ~(bit - 1);
    for (std::size_t i = 0; i < 16; ++i) {
        const std::int64_t t = mask & (p[i] ^ q[i]);
        p[i] ^= t;
        q[i] ^= t;
    }
}

/// The unique representative in [0, p), little-endian.
Bytes32 pack(const Fe& n) noexcept {
    Fe t = n;
    carry(t);
    carry(t);
    carry(t);
    for (int pass = 0; pass < 2; ++pass) {
        Fe m{};
        m[0] = t[0] - 0xffed;
        for (std::size_t i = 1; i < 15; ++i) {
            m[i] = t[i] - 0xffff - ((m[i - 1] >> 16) & 1);
            m[i - 1] &= 0xffff;
        }
        m[15] = t[15] - 0x7fff - ((m[14] >> 16) & 1);
        const std::int64_t borrow = (m[15] >> 16) & 1;
        m[14] &= 0xffff;
        cswap(t, m, 1 - borrow);  // no borrow: t - p was non-negative, keep it
    }
    Bytes32 out{};
    for (std::size_t i = 0; i < 16; ++i) {
        out[2 * i] = static_cast<std::byte>(t[i] & 0xff);
        out[2 * i + 1] = static_cast<std::byte>((t[i] >> 8) & 0xff);
    }
    return out;
}

Fe unpack(const Bytes32& n) noexcept {
    Fe o;
    for (std::size_t i = 0; i < 16; ++i) {
        o[i] = std::to_integer<std::int64_t>(n[2 * i]) + (std::to_integer<std::int64_t>(n[2 * i + 1]) << 8);
    }
    o[15] &= 0x7fff;
    return o;
}

bool equal(const Fe& a, const Fe& b) noexcept { return pack(a) == pack(b); }
int parity(const Fe& a) noexcept { return std::to_integer<int>(pack(a)[0]) & 1; }

/// a^(p - 2) = 1 / a. p - 2 = 2^255 - 21: every exponent bit set except bits 2 and 4.
Fe invert(const Fe& a) noexcept {
    Fe c = a;
    for (int bit = 253; bit >= 0; --bit) {
        c = square(c);
        if (bit != 2 && bit != 4) {
            c = mul(c, a);
        }
    }
    return c;
}

/// a^((p - 5) / 8) = a^(2^252 - 3): every bit of 251..0 set except bit 1.
Fe pow2523(const Fe& a) noexcept {
    Fe c = a;
    for (int bit = 250; bit >= 0; --bit) {
        c = square(c);
        if (bit != 1) {
            c = mul(c, a);
        }
    }
    return c;
}

// ------------------------------------------------------------------------------------ curve
//
// Twisted Edwards -x^2 + y^2 = 1 + d x^2 y^2 in extended coordinates (X : Y : Z : T), T = XY/Z.

struct Point {
    Fe x, y, z, t;
};

struct Curve {
    Fe d;      ///< -121665 / 121666
    Fe d2;     ///< 2d
    Fe sqrtm1; ///< 2^((p - 1) / 4), a square root of -1
};

const Curve& curve() noexcept;
const Point& base_point() noexcept;

Point neutral() noexcept { return Point{fe(0), fe(1), fe(1), fe(0)}; }

/// Complete addition (also correct for doubling and the neutral element).
Point point_add(const Point& p, const Point& q) noexcept {
    const Curve& k = curve();
    const Fe a = mul(sub(p.y, p.x), sub(q.y, q.x));
    const Fe b = mul(add(p.y, p.x), add(q.y, q.x));
    const Fe c = mul(mul(p.t, q.t), k.d2);
    const Fe dd = mul(add(p.z, p.z), q.z);
    const Fe e = sub(b, a);
    const Fe f = sub(dd, c);
    const Fe g = add(dd, c);
    const Fe h = add(b, a);
    return Point{mul(e, f), mul(g, h), mul(f, g), mul(e, h)};
}

void point_cswap(Point& p, Point& q, std::int64_t bit) noexcept {
    cswap(p.x, q.x, bit);
    cswap(p.y, q.y, bit);
    cswap(p.z, q.z, bit);
    cswap(p.t, q.t, bit);
}

/// [s]q by a constant-time ladder over all 256 bits of s (little-endian bytes).
Point scalar_mul(const Bytes32& s, Point q) noexcept {
    Point p = neutral();
    for (int i = 255; i >= 0; --i) {
        const auto bit = static_cast<std::int64_t>(
            (std::to_integer<unsigned>(s[static_cast<std::size_t>(i / 8)]) >> static_cast<unsigned>(i % 8)) & 1u);
        point_cswap(p, q, bit);
        q = point_add(q, p);
        p = point_add(p, p);
        point_cswap(p, q, bit);
    }
    return p;
}

/// [s1]p1 + [s2]p2 in one pass (Shamir's trick). Variable time: for public inputs only
/// (verification), where it does a third of the ladder's work.
Point double_scalar_mul(const Bytes32& s1, const Point& p1, const Bytes32& s2, const Point& p2) noexcept {
    const Point both = point_add(p1, p2);
    Point acc = neutral();
    for (int i = 255; i >= 0; --i) {
        acc = point_add(acc, acc);
        const auto byte = static_cast<std::size_t>(i / 8);
        const auto shift = static_cast<unsigned>(i % 8);
        const bool b1 = ((std::to_integer<unsigned>(s1[byte]) >> shift) & 1u) != 0;
        const bool b2 = ((std::to_integer<unsigned>(s2[byte]) >> shift) & 1u) != 0;
        if (b1 && b2) {
            acc = point_add(acc, both);
        } else if (b1) {
            acc = point_add(acc, p1);
        } else if (b2) {
            acc = point_add(acc, p2);
        }
    }
    return acc;
}

Bytes32 encode(const Point& p) noexcept {
    const Fe zi = invert(p.z);
    const Fe x = mul(p.x, zi);
    const Fe y = mul(p.y, zi);
    Bytes32 out = pack(y);
    out[31] ^= static_cast<std::byte>(parity(x) << 7);
    return out;
}

/// Strict decoding: y must be canonical (< p) and x must exist (and not be -0).
bool decode(const Bytes32& s, Point& out) noexcept {
    const Curve& k = curve();
    const Fe y = unpack(s);
    Bytes32 canonical = s;
    canonical[31] &= std::byte{0x7f};
    if (pack(y) != canonical) {
        return false;
    }
    const Fe yy = square(y);
    const Fe num = sub(yy, fe(1));
    const Fe den = add(mul(yy, k.d), fe(1));
    // x = num * den^3 * (num * den^7)^((p - 5) / 8)
    const Fe den2 = square(den);
    const Fe den3 = mul(den2, den);
    const Fe den7 = mul(mul(den3, den3), den);
    Fe x = mul(mul(num, den3), pow2523(mul(num, den7)));
    if (!equal(mul(square(x), den), num)) {
        x = mul(x, k.sqrtm1);
        if (!equal(mul(square(x), den), num)) {
            return false;
        }
    }
    const int sign = std::to_integer<int>(s[31]) >> 7;
    if (equal(x, fe(0)) && sign == 1) {
        return false;
    }
    if (parity(x) != sign) {
        x = sub(fe(0), x);
    }
    out = Point{x, y, fe(1), mul(x, y)};
    return true;
}

const Curve& curve() noexcept {
    static const Curve k = [] {
        Curve c;
        c.d = sub(fe(0), mul(fe(121665), invert(fe(121666))));
        c.d2 = add(c.d, c.d);
        // 2^((p - 1) / 4), (p - 1) / 4 = 2^253 - 5: bits 252..0 set except bit 2.
        Fe r = fe(2);
        for (int bit = 251; bit >= 0; --bit) {
            r = square(r);
            if (bit != 2) {
                r = mul(r, fe(2));
            }
        }
        c.sqrtm1 = r;
        return c;
    }();
    return k;
}

const Point& base_point() noexcept {
    // y = 4/5 with x even: encoded 58 66 66 ... 66.
    static const Point b = [] {
        Bytes32 encoded{};
        encoded[0] = std::byte{0x58};
        for (std::size_t i = 1; i < 32; ++i) {
            encoded[i] = std::byte{0x66};
        }
        Point p = neutral();
        (void)decode(encoded, p);
        return p;
    }();
    return b;
}

// ----------------------------------------------------------------------------------- scalars

/// L = 2^252 + 27742317777372353535851937790883648493, little-endian.
constexpr std::array<std::uint8_t, 32> kOrder = {0xed, 0xd3, 0xf5, 0x5c, 0x1a, 0x63, 0x12, 0x58, 0xd6, 0x9c, 0xf7,
                                                 0xa2, 0xde, 0xf9, 0xde, 0x14, 0,    0,    0,    0,    0,    0,
                                                 0,    0,    0,    0,    0,    0,    0,    0,    0,    0x10};

/// x mod L for a 512-bit little-endian x, by constant-time binary long division.
Bytes32 reduce(const std::array<std::uint8_t, 64>& x) noexcept {
    std::array<std::uint32_t, 33> r{};  // remainder < L < 2^253, so 33 bytes hold 2r + 1
    for (int bit = 511; bit >= 0; --bit) {
        // r = 2r + bit
        std::uint32_t in = (std::uint32_t{x[static_cast<std::size_t>(bit / 8)]} >> static_cast<unsigned>(bit % 8)) & 1u;
        for (std::size_t i = 0; i < 33; ++i) {
            const std::uint32_t v = (r[i] << 1) | in;
            in = (v >> 8) & 1u;
            r[i] = v & 0xffu;
        }
        // d = r - L; keep d when it did not borrow
        std::array<std::uint32_t, 33> d{};
        std::uint32_t borrow = 0;
        for (std::size_t i = 0; i < 33; ++i) {
            const std::uint32_t l = i < 32 ? kOrder[i] : 0u;
            const std::uint32_t v = r[i] - l - borrow;
            borrow = (v >> 31) & 1u;  // wrapped below zero
            d[i] = v & 0xffu;
        }
        const std::uint32_t keep_d = borrow - 1;  // all ones when no borrow
        for (std::size_t i = 0; i < 33; ++i) {
            r[i] = (d[i] & keep_d) | (r[i] & ~keep_d);
        }
    }
    Bytes32 out{};
    for (std::size_t i = 0; i < 32; ++i) {
        out[i] = static_cast<std::byte>(r[i]);
    }
    return out;
}

Bytes32 reduce(const Digest512& h) noexcept {
    std::array<std::uint8_t, 64> x{};
    for (std::size_t i = 0; i < 64; ++i) {
        x[i] = std::to_integer<std::uint8_t>(h[i]);
    }
    return reduce(x);
}

/// (a * b + c) mod L.
Bytes32 mul_add(const Bytes32& a, const Bytes32& b, const Bytes32& c) noexcept {
    std::array<std::uint64_t, 64> acc{};
    for (std::size_t i = 0; i < 32; ++i) {
        for (std::size_t j = 0; j < 32; ++j) {
            acc[i + j] += std::to_integer<std::uint64_t>(a[i]) * std::to_integer<std::uint64_t>(b[j]);
        }
        acc[i] += std::to_integer<std::uint64_t>(c[i]);
    }
    std::array<std::uint8_t, 64> x{};
    std::uint64_t carry_over = 0;
    for (std::size_t i = 0; i < 64; ++i) {
        const std::uint64_t v = acc[i] + carry_over;
        x[i] = static_cast<std::uint8_t>(v & 0xffu);
        carry_over = v >> 8;
    }
    return reduce(x);
}

/// S < L (RFC 8032 rejects non-canonical S to prevent malleability).
bool canonical_scalar(std::span<const std::byte, 32> s) noexcept {
    for (int i = 31; i >= 0; --i) {
        const auto v = std::to_integer<std::uint8_t>(s[static_cast<std::size_t>(i)]);
        const std::uint8_t l = kOrder[static_cast<std::size_t>(i)];
        if (v != l) {
            return v < l;
        }
    }
    return false;  // S == L
}

struct Expanded {
    Bytes32 scalar;   ///< clamped
    std::array<std::byte, 32> prefix;
};

Expanded expand(const Seed& seed) noexcept {
    Digest512 h = sha512(seed);
    Expanded e{};
    std::memcpy(e.scalar.data(), h.data(), 32);
    std::memcpy(e.prefix.data(), h.data() + 32, 32);
    e.scalar[0] &= std::byte{248};
    e.scalar[31] &= std::byte{127};
    e.scalar[31] |= std::byte{64};
    secure_zero(h);
    return e;
}

}  // namespace

void secure_zero(std::span<std::byte> bytes) noexcept {
    volatile std::byte* p = bytes.data();
    for (std::size_t i = 0; i < bytes.size(); ++i) {
        p[i] = std::byte{0};
    }
}

PublicKey public_key(const Seed& seed) noexcept {
    Expanded e = expand(seed);
    const PublicKey out = encode(scalar_mul(e.scalar, base_point()));
    secure_zero(e.scalar);
    secure_zero(e.prefix);
    return out;
}

Signature sign(const Seed& seed, std::span<const std::byte> message) noexcept {
    Expanded e = expand(seed);
    const PublicKey a = encode(scalar_mul(e.scalar, base_point()));

    Sha512 nonce_hash;
    nonce_hash.update(e.prefix);
    nonce_hash.update(message);
    Digest512 nonce_digest = nonce_hash.finish();
    Bytes32 r = reduce(nonce_digest);
    const Bytes32 big_r = encode(scalar_mul(r, base_point()));

    Sha512 challenge;
    challenge.update(big_r);
    challenge.update(a);
    challenge.update(message);
    const Bytes32 k = reduce(challenge.finish());
    const Bytes32 s = mul_add(k, e.scalar, r);

    Signature out{};
    std::memcpy(out.data(), big_r.data(), 32);
    std::memcpy(out.data() + 32, s.data(), 32);
    secure_zero(e.scalar);
    secure_zero(e.prefix);
    secure_zero(nonce_digest);
    secure_zero(r);
    return out;
}

bool verify(const PublicKey& key, std::span<const std::byte> message, const Signature& signature) noexcept {
    const std::span<const std::byte, 32> s(signature.data() + 32, 32);
    if (!canonical_scalar(s)) {
        return false;
    }
    Point a;
    if (!decode(key, a)) {
        return false;
    }
    Bytes32 big_r{};
    std::memcpy(big_r.data(), signature.data(), 32);
    Point r_point;
    if (!decode(big_r, r_point)) {
        return false;  // R must itself be a canonical point encoding
    }
    Sha512 challenge;
    challenge.update(std::span<const std::byte>(signature.data(), 32));
    challenge.update(key);
    challenge.update(message);
    const Bytes32 k = reduce(challenge.finish());

    // -A
    a.x = sub(fe(0), a.x);
    a.t = sub(fe(0), a.t);
    Bytes32 s_bytes{};
    std::memcpy(s_bytes.data(), s.data(), 32);
    const Point check = double_scalar_mul(s_bytes, base_point(), k, a);
    return encode(check) == big_r;
}

}  // namespace blackbox::hitl::ed25519
