// bb-saga idempotency: SHA-256 / HMAC-SHA256 against published vectors, key derivation, and
// the receiver-side IdempotencyStore (exactly-once commits, duplicates, conflicts, crashes).

#include "blackbox/saga/idempotency.hpp"
#include "blackbox/saga/saga.hpp"
#include "blackbox/storage/lsm/file_system.hpp"

#include <gtest/gtest.h>

#include <map>
#include <random>
#include <set>
#include <string>
#include <vector>

namespace blackbox::saga {
namespace {

using storage::lsm::MemoryFileSystem;

std::span<const std::byte> bytes_of(std::string_view s) { return std::as_bytes(std::span(s.data(), s.size())); }

std::string sha_hex(std::string_view s) { return to_hex(sha256(bytes_of(s))); }

TEST(Sha256Test, NistVectors) {
    EXPECT_EQ(sha_hex(""), "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855");
    EXPECT_EQ(sha_hex("abc"), "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
    EXPECT_EQ(sha_hex("abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq"),
              "248d6a61d20638b8e5c026930c3e6039a33ce45964ff2167f6ecedd419db06c1");
    EXPECT_EQ(sha_hex("abcdefghbcdefghicdefghijdefghijkefghijklfghijklmghijklmnhijklmnoijklmnopjklmnopqklmnopqrlmnopqrs"
                      "mnopqrstnopqrstu"),
              "cf5b16a778af8380036ce59e7b0492370b249b11e8f07a51afac45037afee9d1");
    const std::string million(1'000'000, 'a');
    EXPECT_EQ(sha_hex(million), "cdc76e5c9914fb9281a1c7e284d73e67f1809a48a497200e046d39ccc7112cd0");
}

TEST(Sha256Test, IncrementalMatchesOneShotAtEveryBoundary) {
    std::mt19937_64 rng(7);
    std::vector<std::byte> data(300);
    for (std::byte& b : data) {
        b = static_cast<std::byte>(rng() & 0xFFu);
    }
    for (std::size_t len = 0; len <= data.size(); len += 7) {
        const std::span<const std::byte> all(data.data(), len);
        const Digest expected = sha256(all);
        for (std::size_t split = 0; split <= len; split += 13) {
            Sha256 h;
            h.update(all.first(split));
            h.update(all.subspan(split));
            EXPECT_EQ(h.finish(), expected) << len << "/" << split;
        }
    }
    // Byte at a time across the 55/56/64-byte padding edges.
    for (std::size_t len : {55u, 56u, 63u, 64u, 65u, 119u, 120u, 128u}) {
        Sha256 h;
        for (std::size_t i = 0; i < len; ++i) {
            h.update(std::span<const std::byte>(&data[i], 1));
        }
        EXPECT_EQ(h.finish(), sha256(std::span<const std::byte>(data.data(), len))) << len;
    }
}

TEST(HmacSha256Test, Rfc4231Vectors) {
    const std::vector<std::byte> key1(20, std::byte{0x0b});
    EXPECT_EQ(to_hex(hmac_sha256(key1, bytes_of("Hi There"))),
              "b0344c61d8db38535ca8afceaf0bf12b881dc200c9833da726e9376c2e32cff7");
    EXPECT_EQ(to_hex(hmac_sha256(bytes_of("Jefe"), bytes_of("what do ya want for nothing?"))),
              "5bdcc146bf60754e6a042426089575c75a003f089d2739839dec58b964ec3843");
    const std::vector<std::byte> key3(20, std::byte{0xaa});
    const std::vector<std::byte> data3(50, std::byte{0xdd});
    EXPECT_EQ(to_hex(hmac_sha256(key3, data3)), "773ea91e36800e46854db8ebd09181a72959098b3ef8c122d9635514ced565fe");
    // Test case 6: a key longer than the block size is hashed first.
    const std::vector<std::byte> key6(131, std::byte{0xaa});
    EXPECT_EQ(to_hex(hmac_sha256(key6, bytes_of("Test Using Larger Than Block-Size Key - Hash Key First"))),
              "60e431591ee0b67f0d8a26aacbf5b77f8e0bc6213728c5140546040f0ee37f54");
}

TEST(IdempotencyKeyTest, DeterministicAndSensitiveToEveryField) {
    const auto secret = bytes_of("worker-fleet-secret");
    const KeyScope base{"order-17", "checkout", 2, "charge", false, 1};
    const IdempotencyKey k = derive_idempotency_key(secret, base);
    EXPECT_EQ(k, derive_idempotency_key(secret, base));
    EXPECT_EQ(k.hex().size(), 64u);

    std::set<IdempotencyKey> keys{k};
    const auto add = [&](KeyScope scope) { EXPECT_TRUE(keys.insert(derive_idempotency_key(secret, scope)).second); };
    add({"order-18", "checkout", 2, "charge", false, 1});
    add({"order-17", "checkout2", 2, "charge", false, 1});
    add({"order-17", "checkout", 3, "charge", false, 1});
    add({"order-17", "checkout", 2, "charges", false, 1});
    add({"order-17", "checkout", 2, "charge", true, 1});
    add({"order-17", "checkout", 2, "charge", false, 2});
    EXPECT_NE(k, derive_idempotency_key(bytes_of("another-secret"), base));
    EXPECT_NE(k, derive_idempotency_key({}, base));
}

TEST(IdempotencyKeyTest, LengthPrefixedFramingIsInjective) {
    // With plain "saga/step" concatenation these pairs would collide.
    const auto secret = bytes_of("s");
    EXPECT_NE(derive_idempotency_key(secret, {"a/b", "d", 0, "c", false, 1}),
              derive_idempotency_key(secret, {"a", "d", 0, "b/c", false, 1}));
    EXPECT_NE(derive_idempotency_key(secret, {"ab", "", 0, "c", false, 1}),
              derive_idempotency_key(secret, {"a", "b", 0, "c", false, 1}));
}

TEST(IdempotencyKeyTest, HexRoundTripAndConstantTimeCompare) {
    const IdempotencyKey k = derive_idempotency_key(bytes_of("x"), {"s", "d", 1, "t", false, 1});
    IdempotencyKey parsed;
    ASSERT_TRUE(IdempotencyKey::from_hex(k.hex(), parsed));
    EXPECT_EQ(parsed, k);
    std::string upper = k.hex();
    for (char& c : upper) {
        c = static_cast<char>(c >= 'a' && c <= 'f' ? c - 'a' + 'A' : c);
    }
    ASSERT_TRUE(IdempotencyKey::from_hex(upper, parsed));
    EXPECT_EQ(parsed, k);
    EXPECT_FALSE(IdempotencyKey::from_hex(k.hex().substr(1), parsed));
    EXPECT_FALSE(IdempotencyKey::from_hex(std::string(64, 'g'), parsed));

    EXPECT_TRUE(constant_time_equal(k.bytes, parsed.bytes));
    IdempotencyKey other = k;
    other.bytes[31] ^= std::byte{1};
    EXPECT_FALSE(constant_time_equal(k.bytes, other.bytes));
    EXPECT_FALSE(constant_time_equal(std::span(k.bytes).first(31), k.bytes));
}

// --- IdempotencyStore ---------------------------------------------------------------------

/// A tiny receiver: an account map whose only mutations are committed payloads "acct=delta".
struct Accounts {
    std::map<std::string, long long> balance;
    int decisions{0};

    IdempotencyStore::Apply applier() {
        return [this](std::span<const std::byte> payload) {
            const std::string text(reinterpret_cast<const char*>(payload.data()), payload.size());
            const std::size_t eq = text.find('=');
            balance[text.substr(0, eq)] += std::stoll(text.substr(eq + 1));
        };
    }
    IdempotencyStore::Decide decider() {
        return [this](std::span<const std::byte> request, IdempotentCommit& out) {
            ++decisions;
            out.payload.assign(request.begin(), request.end());
            out.response = "ok#" + std::to_string(decisions);
            return std::error_code{};
        };
    }
};

IdempotencyKey key_n(int n) {
    return derive_idempotency_key(bytes_of("k"), {"saga", "def", 0, "step", false, static_cast<std::uint32_t>(n)});
}

TEST(IdempotencyStoreTest, ExecutesOnceAndAnswersDuplicatesFromTheRecord) {
    MemoryFileSystem fs;
    Accounts acc;
    std::unique_ptr<IdempotencyStore> store;
    ASSERT_FALSE(IdempotencyStore::open(fs, acc.applier(), store));
    std::string response;
    Disposition d{};
    ASSERT_FALSE(store->submit(key_n(1), bytes_of("alice=-10"), acc.decider(), response, d));
    EXPECT_EQ(d, Disposition::executed);
    EXPECT_EQ(response, "ok#1");
    for (int i = 0; i < 5; ++i) {
        ASSERT_FALSE(store->submit(key_n(1), bytes_of("alice=-10"), acc.decider(), response, d));
        EXPECT_EQ(d, Disposition::replayed);
        EXPECT_EQ(response, "ok#1");  // the original response, not a new decision
    }
    EXPECT_EQ(acc.decisions, 1);
    EXPECT_EQ(acc.balance["alice"], -10);
    EXPECT_EQ(store->stats().executed, 1u);
    EXPECT_EQ(store->stats().replayed, 5u);
    EXPECT_TRUE(store->contains(key_n(1)));
    EXPECT_FALSE(store->contains(key_n(2)));

    // Reusing a key for a different request is refused, never merged.
    EXPECT_EQ(store->submit(key_n(1), bytes_of("alice=-99"), acc.decider(), response, d), SagaErrc::idempotency_conflict);
    EXPECT_EQ(acc.balance["alice"], -10);

    // A decision error records nothing: the retry decides again.
    const IdempotencyStore::Decide refuse = [](std::span<const std::byte>, IdempotentCommit&) {
        return std::make_error_code(std::errc::resource_unavailable_try_again);
    };
    EXPECT_TRUE(store->submit(key_n(2), bytes_of("bob=5"), refuse, response, d));
    EXPECT_FALSE(store->contains(key_n(2)));
    ASSERT_FALSE(store->submit(key_n(2), bytes_of("bob=5"), acc.decider(), response, d));
    EXPECT_EQ(d, Disposition::executed);
}

TEST(IdempotencyStoreTest, StateAndKeysSurviveRestart) {
    MemoryFileSystem fs;
    {
        Accounts acc;
        std::unique_ptr<IdempotencyStore> store;
        ASSERT_FALSE(IdempotencyStore::open(fs, acc.applier(), store));
        std::string response;
        Disposition d{};
        for (int i = 1; i <= 20; ++i) {
            ASSERT_FALSE(store->submit(key_n(i), bytes_of("alice=" + std::to_string(i)), acc.decider(), response, d));
        }
    }
    Accounts acc;
    std::unique_ptr<IdempotencyStore> store;
    ASSERT_FALSE(IdempotencyStore::open(fs, acc.applier(), store));
    EXPECT_EQ(acc.balance["alice"], 210);  // rebuilt purely from committed payloads
    EXPECT_EQ(store->stats().entries, 20u);
    std::string response;
    Disposition d{};
    ASSERT_FALSE(store->submit(key_n(7), bytes_of("alice=7"), acc.decider(), response, d));
    EXPECT_EQ(d, Disposition::replayed);
    EXPECT_EQ(response, "ok#7");
    EXPECT_EQ(acc.balance["alice"], 210);
}

TEST(IdempotencyStoreTest, TornCommitAtEveryByteIsAllOrNothing) {
    MemoryFileSystem fs;
    std::uint64_t before = 0;
    std::uint64_t after = 0;
    {
        Accounts acc;
        std::unique_ptr<IdempotencyStore> store;
        ASSERT_FALSE(IdempotencyStore::open(fs, acc.applier(), store));
        std::string response;
        Disposition d{};
        ASSERT_FALSE(store->submit(key_n(1), bytes_of("alice=-1"), acc.decider(), response, d));
        before = store->stats().file_bytes;
        ASSERT_FALSE(store->submit(key_n(2), bytes_of("alice=-2"), acc.decider(), response, d));
        after = store->stats().file_bytes;
    }
    std::vector<std::byte> image(after);
    {
        std::shared_ptr<storage::LogStorage> f;
        ASSERT_FALSE(fs.open("idempotency.log", false, f));
        std::size_t read = 0;
        ASSERT_FALSE(f->read_at(0, image, read));
    }
    for (std::uint64_t cut = before; cut < after; ++cut) {
        MemoryFileSystem copy;
        {
            std::shared_ptr<storage::LogStorage> f;
            ASSERT_FALSE(copy.open("idempotency.log", true, f));
            ASSERT_FALSE(f->write_at(0, std::span(image).first(cut)));
        }
        Accounts acc;
        std::unique_ptr<IdempotencyStore> store;
        ASSERT_FALSE(IdempotencyStore::open(copy, acc.applier(), store)) << cut;
        // The torn second commit has neither its effect nor its key...
        EXPECT_EQ(acc.balance["alice"], -1) << cut;
        EXPECT_FALSE(store->contains(key_n(2)));
        // ...so the retried delivery executes it, exactly once.
        std::string response;
        Disposition d{};
        ASSERT_FALSE(store->submit(key_n(2), bytes_of("alice=-2"), acc.decider(), response, d));
        EXPECT_EQ(d, Disposition::executed);
        ASSERT_FALSE(store->submit(key_n(2), bytes_of("alice=-2"), acc.decider(), response, d));
        EXPECT_EQ(d, Disposition::replayed);
        EXPECT_EQ(acc.balance["alice"], -3);
    }
}

TEST(IdempotencyStoreTest, FailedWriteLeavesNoEffectAndIsSticky) {
    MemoryFileSystem fs;
    Accounts acc;
    std::unique_ptr<IdempotencyStore> store;
    ASSERT_FALSE(IdempotencyStore::open(fs, acc.applier(), store));
    fs.set_write_budget(0);
    std::string response;
    Disposition d{};
    const std::error_code ec = store->submit(key_n(1), bytes_of("alice=-5"), acc.decider(), response, d);
    ASSERT_TRUE(ec);
    EXPECT_EQ(acc.balance["alice"], 0);  // applied only after the commit is durable
    fs.set_write_budget(-1);
    EXPECT_EQ(store->submit(key_n(1), bytes_of("alice=-5"), acc.decider(), response, d), ec);
    store.reset();
    Accounts fresh;
    ASSERT_FALSE(IdempotencyStore::open(fs, fresh.applier(), store));
    EXPECT_FALSE(store->contains(key_n(1)));
}

TEST(IdempotencyStoreTest, CorruptHeaderOrDuplicateRecordIsRefused) {
    MemoryFileSystem fs;
    {
        Accounts acc;
        std::unique_ptr<IdempotencyStore> store;
        ASSERT_FALSE(IdempotencyStore::open(fs, acc.applier(), store));
        std::string response;
        Disposition d{};
        ASSERT_FALSE(store->submit(key_n(1), bytes_of("a=1"), acc.decider(), response, d));
    }
    auto copy = fs.snapshot();
    {
        std::shared_ptr<storage::LogStorage> f;
        ASSERT_FALSE(fs.open("idempotency.log", false, f));
        const std::byte junk{0};
        ASSERT_FALSE(f->write_at(2, std::span(&junk, 1)));
    }
    Accounts acc;
    std::unique_ptr<IdempotencyStore> store;
    EXPECT_EQ(IdempotencyStore::open(fs, acc.applier(), store), SagaErrc::log_corrupt);

    // The same key committed twice (impossible through submit) means the file is not ours.
    {
        std::shared_ptr<storage::LogStorage> f;
        ASSERT_FALSE(copy->open("idempotency.log", false, f));
        std::uint64_t size = 0;
        ASSERT_FALSE(f->size(size));
        std::vector<std::byte> all(size);
        std::size_t read = 0;
        ASSERT_FALSE(f->read_at(0, all, read));
        const std::span<const std::byte> record = std::span(all).subspan(24);
        ASSERT_FALSE(f->write_at(size, record));
    }
    EXPECT_EQ(IdempotencyStore::open(*copy, acc.applier(), store), SagaErrc::log_corrupt);
}

}  // namespace
}  // namespace blackbox::saga
