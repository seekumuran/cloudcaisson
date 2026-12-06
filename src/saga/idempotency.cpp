#include "blackbox/saga/idempotency.hpp"

#include "record_file.hpp"

#include "blackbox/saga/saga.hpp"

#include <algorithm>
#include <utility>

namespace blackbox::saga {

namespace {

constexpr std::array<std::uint32_t, 64> kRound = {
    0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u, 0x3956c25bu, 0x59f111f1u, 0x923f82a4u, 0xab1c5ed5u,
    0xd807aa98u, 0x12835b01u, 0x243185beu, 0x550c7dc3u, 0x72be5d74u, 0x80deb1feu, 0x9bdc06a7u, 0xc19bf174u,
    0xe49b69c1u, 0xefbe4786u, 0x0fc19dc6u, 0x240ca1ccu, 0x2de92c6fu, 0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau,
    0x983e5152u, 0xa831c66du, 0xb00327c8u, 0xbf597fc7u, 0xc6e00bf3u, 0xd5a79147u, 0x06ca6351u, 0x14292967u,
    0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu, 0x53380d13u, 0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u,
    0xa2bfe8a1u, 0xa81a664bu, 0xc24b8b70u, 0xc76c51a3u, 0xd192e819u, 0xd6990624u, 0xf40e3585u, 0x106aa070u,
    0x19a4c116u, 0x1e376c08u, 0x2748774cu, 0x34b0bcb5u, 0x391c0cb3u, 0x4ed8aa4au, 0x5b9cca4fu, 0x682e6ff3u,
    0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u, 0x90befffau, 0xa4506cebu, 0xbef9a3f7u, 0xc67178f2u,
};

constexpr std::array<std::uint32_t, 8> kInitial = {0x6a09e667u, 0xbb67ae85u, 0x3c6ef372u, 0xa54ff53au,
                                                   0x510e527fu, 0x9b05688cu, 0x1f83d9abu, 0x5be0cd19u};

constexpr std::uint32_t rotr(std::uint32_t x, int n) noexcept { return (x >> n) | (x << (32 - n)); }

std::span<const std::byte> as_bytes(std::string_view s) noexcept {
    return std::as_bytes(std::span(s.data(), s.size()));
}

int hex_value(char c) noexcept {
    if (c >= '0' && c <= '9') {
        return c - '0';
    }
    if (c >= 'a' && c <= 'f') {
        return c - 'a' + 10;
    }
    if (c >= 'A' && c <= 'F') {
        return c - 'A' + 10;
    }
    return -1;
}

constexpr detail::Magic kStoreMagic = {std::byte{'B'}, std::byte{'B'}, std::byte{'X'}, std::byte{'I'},
                                       std::byte{'D'}, std::byte{'E'}, std::byte{'M'}, std::byte{'1'}};
constexpr std::uint64_t kStoreFormat = 1;
constexpr std::uint8_t kCommitRecord = 1;
constexpr const char* kStoreFile = "idempotency.log";

struct DecodedCommit {
    IdempotencyKey key;
    Digest fingerprint{};
    std::string response;
    std::vector<std::byte> payload;
};

bool decode_commit(std::span<const std::byte> body, DecodedCommit& out) {
    detail::ByteReader r(body);
    if (r.u8() != kCommitRecord || !r.raw(out.key.bytes) || !r.raw(out.fingerprint) || !r.str(out.response) ||
        !r.blob(out.payload)) {
        return false;
    }
    return r.ok() && r.at_end();
}

}  // namespace

// --- SHA-256 ------------------------------------------------------------------------------

Sha256::Sha256() noexcept : state_(kInitial) {}

void Sha256::compress(const std::byte* block) noexcept {
    std::array<std::uint32_t, 64> w{};
    for (std::size_t i = 0; i < 16; ++i) {
        w[i] = (static_cast<std::uint32_t>(block[4 * i]) << 24) | (static_cast<std::uint32_t>(block[4 * i + 1]) << 16) |
               (static_cast<std::uint32_t>(block[4 * i + 2]) << 8) | static_cast<std::uint32_t>(block[4 * i + 3]);
    }
    for (std::size_t i = 16; i < 64; ++i) {
        const std::uint32_t s0 = rotr(w[i - 15], 7) ^ rotr(w[i - 15], 18) ^ (w[i - 15] >> 3);
        const std::uint32_t s1 = rotr(w[i - 2], 17) ^ rotr(w[i - 2], 19) ^ (w[i - 2] >> 10);
        w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }
    std::uint32_t a = state_[0];
    std::uint32_t b = state_[1];
    std::uint32_t c = state_[2];
    std::uint32_t d = state_[3];
    std::uint32_t e = state_[4];
    std::uint32_t f = state_[5];
    std::uint32_t g = state_[6];
    std::uint32_t h = state_[7];
    for (std::size_t i = 0; i < 64; ++i) {
        const std::uint32_t s1 = rotr(e, 6) ^ rotr(e, 11) ^ rotr(e, 25);
        const std::uint32_t ch = (e & f) ^ (~e & g);
        const std::uint32_t t1 = h + s1 + ch + kRound[i] + w[i];
        const std::uint32_t s0 = rotr(a, 2) ^ rotr(a, 13) ^ rotr(a, 22);
        const std::uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
        const std::uint32_t t2 = s0 + maj;
        h = g;
        g = f;
        f = e;
        e = d + t1;
        d = c;
        c = b;
        b = a;
        a = t1 + t2;
    }
    state_[0] += a;
    state_[1] += b;
    state_[2] += c;
    state_[3] += d;
    state_[4] += e;
    state_[5] += f;
    state_[6] += g;
    state_[7] += h;
}

void Sha256::update(std::span<const std::byte> data) noexcept {
    total_bytes_ += data.size();
    std::size_t at = 0;
    if (buffered_ > 0) {
        const std::size_t take = std::min(data.size(), buffer_.size() - buffered_);
        std::copy_n(data.begin(), take, buffer_.begin() + static_cast<std::ptrdiff_t>(buffered_));
        buffered_ += take;
        at = take;
        if (buffered_ < buffer_.size()) {
            return;
        }
        compress(buffer_.data());
        buffered_ = 0;
    }
    for (; data.size() - at >= 64; at += 64) {
        compress(data.data() + at);
    }
    std::copy(data.begin() + static_cast<std::ptrdiff_t>(at), data.end(), buffer_.begin());
    buffered_ = data.size() - at;
}

void Sha256::update(std::string_view text) noexcept { update(as_bytes(text)); }

Digest Sha256::finish() noexcept {
    const std::uint64_t bits = total_bytes_ * 8;
    std::array<std::byte, 72> pad{};
    pad[0] = std::byte{0x80};
    const std::size_t pad_len = (buffered_ < 56 ? 56 - buffered_ : 120 - buffered_);
    for (std::size_t i = 0; i < 8; ++i) {
        pad[pad_len + i] = static_cast<std::byte>((bits >> (56 - 8 * i)) & 0xFFu);
    }
    update(std::span<const std::byte>(pad.data(), pad_len + 8));
    Digest out{};
    for (std::size_t i = 0; i < 8; ++i) {
        for (std::size_t j = 0; j < 4; ++j) {
            out[4 * i + j] = static_cast<std::byte>((state_[i] >> (24 - 8 * j)) & 0xFFu);
        }
    }
    return out;
}

Digest sha256(std::span<const std::byte> data) noexcept {
    Sha256 h;
    h.update(data);
    return h.finish();
}

Digest hmac_sha256(std::span<const std::byte> key, std::span<const std::byte> message) noexcept {
    std::array<std::byte, 64> block{};
    if (key.size() > block.size()) {
        const Digest hashed = sha256(key);
        std::copy(hashed.begin(), hashed.end(), block.begin());
    } else {
        std::copy(key.begin(), key.end(), block.begin());
    }
    std::array<std::byte, 64> ipad{};
    std::array<std::byte, 64> opad{};
    for (std::size_t i = 0; i < block.size(); ++i) {
        ipad[i] = block[i] ^ std::byte{0x36};
        opad[i] = block[i] ^ std::byte{0x5c};
    }
    Sha256 inner;
    inner.update(ipad);
    inner.update(message);
    const Digest inner_digest = inner.finish();
    Sha256 outer;
    outer.update(opad);
    outer.update(inner_digest);
    return outer.finish();
}

std::string to_hex(std::span<const std::byte> bytes) {
    static constexpr char kDigits[] = "0123456789abcdef";
    std::string out;
    out.reserve(bytes.size() * 2);
    for (const std::byte b : bytes) {
        const auto v = static_cast<unsigned>(b);
        out.push_back(kDigits[v >> 4]);
        out.push_back(kDigits[v & 0xFu]);
    }
    return out;
}

bool constant_time_equal(std::span<const std::byte> a, std::span<const std::byte> b) noexcept {
    if (a.size() != b.size()) {
        return false;
    }
    std::byte diff{0};
    for (std::size_t i = 0; i < a.size(); ++i) {
        diff |= a[i] ^ b[i];
    }
    return diff == std::byte{0};
}

bool IdempotencyKey::from_hex(std::string_view hex, IdempotencyKey& out) noexcept {
    if (hex.size() != 64) {
        return false;
    }
    IdempotencyKey key;
    for (std::size_t i = 0; i < 32; ++i) {
        const int hi = hex_value(hex[2 * i]);
        const int lo = hex_value(hex[2 * i + 1]);
        if (hi < 0 || lo < 0) {
            return false;
        }
        key.bytes[i] = static_cast<std::byte>((hi << 4) | lo);
    }
    out = key;
    return true;
}

IdempotencyKey derive_idempotency_key(std::span<const std::byte> secret, const KeyScope& scope) {
    std::vector<std::byte> message;
    detail::ByteWriter w(message);
    w.raw(as_bytes("bb-saga/idempotency/v1"));
    w.str(scope.saga_id);
    w.str(scope.definition);
    w.u32(scope.step_index);
    w.str(scope.step);
    w.u8(scope.compensating ? 1 : 0);
    w.u32(scope.execution);
    return IdempotencyKey{hmac_sha256(secret, message)};
}

// --- IdempotencyStore ---------------------------------------------------------------------

IdempotencyStore::~IdempotencyStore() = default;

std::error_code IdempotencyStore::open(storage::lsm::FileSystem& fs, Apply apply,
                                       std::unique_ptr<IdempotencyStore>& out) {
    std::unique_ptr<IdempotencyStore> store(new IdempotencyStore(std::move(apply)));
    const std::vector<std::byte> header = detail::file_header(kStoreMagic, kStoreFormat);
    if (!fs.exists(kStoreFile)) {
        // Create under a temporary name so a crash never leaves a header-less store behind.
        const std::string temp = std::string(kStoreFile) + ".tmp";
        {
            std::shared_ptr<storage::LogStorage> file;
            if (std::error_code ec = fs.open(temp, true, file)) {
                return ec;
            }
            if (std::error_code ec = file->truncate(0)) {
                return ec;
            }
            if (std::error_code ec = file->write_at(0, header)) {
                return ec;
            }
            if (std::error_code ec = file->sync()) {
                return ec;
            }
        }
        if (std::error_code ec = fs.rename(temp, kStoreFile)) {
            return ec;
        }
    }
    if (std::error_code ec = fs.open(kStoreFile, false, store->file_)) {
        return ec;
    }
    std::uint64_t size = 0;
    if (std::error_code ec = store->file_->size(size)) {
        return ec;
    }
    if (!detail::header_matches(*store->file_, size, header)) {
        return SagaErrc::log_corrupt;  // never start empty: that would forget committed keys
    }
    std::uint64_t end = 0;
    detail::ScanResult result{};
    const auto replay_one = [&](std::span<const std::byte> body) {
        DecodedCommit commit;
        if (!decode_commit(body, commit) || store->entries_.contains(commit.key)) {
            return false;
        }
        if (store->apply_) {
            store->apply_(commit.payload);
        }
        store->entries_.emplace(commit.key, Entry{commit.fingerprint, std::move(commit.response)});
        return true;
    };
    if (std::error_code ec = detail::scan_records(*store->file_, size, replay_one, end, result)) {
        return ec;
    }
    if (result == detail::ScanResult::rejected) {
        return SagaErrc::log_corrupt;
    }
    if (end < size) {
        if (std::error_code ec = detail::truncate_tail(*store->file_, end)) {
            return ec;
        }
        store->stats_.truncated_tail = size - end;
    }
    store->offset_ = end;
    store->stats_.entries = store->entries_.size();
    store->stats_.file_bytes = end;
    out = std::move(store);
    return {};
}

std::error_code IdempotencyStore::submit(const IdempotencyKey& key, std::span<const std::byte> request,
                                         const Decide& decide, std::string& response, Disposition& disposition) {
    if (failure_) {
        return failure_;
    }
    const Digest fingerprint = sha256(request);
    if (const auto it = entries_.find(key); it != entries_.end()) {
        if (!constant_time_equal(it->second.fingerprint, fingerprint)) {
            ++stats_.conflicts;
            return SagaErrc::idempotency_conflict;
        }
        response = it->second.response;
        disposition = Disposition::replayed;
        ++stats_.replayed;
        return {};
    }
    IdempotentCommit commit;
    if (std::error_code ec = decide(request, commit)) {
        return ec;  // nothing recorded: a retry decides again
    }
    std::vector<std::byte> body;
    detail::ByteWriter w(body);
    w.u8(kCommitRecord);
    w.raw(key.bytes);
    w.raw(fingerprint);
    w.str(commit.response);
    w.blob(commit.payload);
    if (body.size() > detail::kMaxRecordBody) {
        return SagaErrc::invalid_argument;
    }
    std::vector<std::byte> record;
    detail::frame_record(record, body);
    if (std::error_code ec = file_->write_at(offset_, record)) {
        failure_ = ec;
        return ec;
    }
    if (std::error_code ec = file_->sync()) {
        failure_ = ec;
        return ec;
    }
    offset_ += record.size();
    ++stats_.syncs;
    stats_.file_bytes = offset_;
    // Durable: the effect now exists exactly once.
    if (apply_) {
        apply_(commit.payload);
    }
    entries_.emplace(key, Entry{fingerprint, commit.response});
    stats_.entries = entries_.size();
    ++stats_.executed;
    response = std::move(commit.response);
    disposition = Disposition::executed;
    return {};
}

}  // namespace blackbox::saga
