// The audit ledger: proofs against signed tree heads, durability, and detection of every kind
// of tampering — bit rot, a careful attacker who keeps the framing valid, deletion, reordering,
// forged tree heads, rollback, and an insider who re-signs a rewritten history.

#include "blackbox/ledger/ledger.hpp"

#include "blackbox/wire/crc32c.hpp"

#include <gtest/gtest.h>

#include <thread>
#include <utility>

namespace {

using namespace blackbox::ledger;
namespace ed25519 = blackbox::hitl::ed25519;
namespace lsm = blackbox::storage::lsm;

constexpr std::int64_t kStart = 1'796'378'400'000;

ed25519::Seed key_of(unsigned char b) {
    ed25519::Seed s{};
    s.fill(static_cast<std::byte>(b));
    return s;
}

Entry make_entry(int i) {
    Entry e;
    e.kind = static_cast<EntryKind>(1 + i % 6);
    e.source = "test";
    e.actor = "user:" + std::to_string(i % 3);
    e.action = "action-" + std::to_string(i);
    e.target = "table/t" + std::to_string(i % 5);
    e.outcome = i % 4 == 0 ? "denied" : "ok";
    e.details = {{"i", std::to_string(i)}, {"z", "last"}};
    return e;
}

// ---------------------------------------------------------------------- raw log manipulation

struct Record {
    std::uint8_t type{0};
    std::vector<std::byte> payload;
};

std::vector<std::byte> read_file(lsm::FileSystem& fs, const std::string& name = "audit-ledger.log") {
    std::shared_ptr<blackbox::storage::LogStorage> f;
    EXPECT_FALSE(fs.open(name, false, f));
    std::uint64_t size = 0;
    EXPECT_FALSE(f->size(size));
    std::vector<std::byte> out(size);
    std::size_t read = 0;
    EXPECT_FALSE(f->read_at(0, out, read));
    return out;
}

void write_file(lsm::FileSystem& fs, const std::vector<std::byte>& bytes, const std::string& name = "audit-ledger.log") {
    std::shared_ptr<blackbox::storage::LogStorage> f;
    ASSERT_FALSE(fs.open(name, true, f));
    ASSERT_FALSE(f->truncate(0));
    ASSERT_FALSE(f->write_at(0, bytes));
}

std::uint32_t u32_at(const std::vector<std::byte>& b, std::size_t at) {
    std::uint32_t v = 0;
    for (std::size_t i = 0; i < 4; ++i) {
        v |= static_cast<std::uint32_t>(std::to_integer<std::uint8_t>(b[at + i])) << (8 * i);
    }
    return v;
}

void put_u32(std::vector<std::byte>& out, std::uint32_t v) {
    for (int i = 0; i < 4; ++i) {
        out.push_back(static_cast<std::byte>((v >> (8 * i)) & 0xFF));
    }
}

std::vector<Record> parse(const std::vector<std::byte>& bytes) {
    std::vector<Record> out;
    std::size_t pos = 0;
    while (pos + 8 <= bytes.size()) {
        const std::uint32_t len = u32_at(bytes, pos);
        Record r;
        r.type = std::to_integer<std::uint8_t>(bytes[pos + 8]);
        r.payload.assign(bytes.begin() + static_cast<std::ptrdiff_t>(pos + 9),
                         bytes.begin() + static_cast<std::ptrdiff_t>(pos + 8 + len));
        out.push_back(std::move(r));
        pos += 8 + len + 4;
    }
    return out;
}

/// What a careful attacker writes: perfectly framed records with valid checksums.
std::vector<std::byte> serialize(const std::vector<Record>& records) {
    std::vector<std::byte> out;
    for (const Record& r : records) {
        std::vector<std::byte> body{static_cast<std::byte>(r.type)};
        body.insert(body.end(), r.payload.begin(), r.payload.end());
        put_u32(out, static_cast<std::uint32_t>(body.size()));
        put_u32(out, ~static_cast<std::uint32_t>(body.size()));
        out.insert(out.end(), body.begin(), body.end());
        put_u32(out, blackbox::wire::crc32c(body));
    }
    return out;
}

/// Index (in records) of the n-th entry record.
std::size_t entry_record(const std::vector<Record>& records, std::size_t n) {
    for (std::size_t i = 0; i < records.size(); ++i) {
        if (records[i].type == 1 && n-- == 0) {
            return i;
        }
    }
    return records.size();
}

class LedgerTest : public ::testing::Test {
protected:
    lsm::MemoryFileSystem fs;
    ed25519::Seed key = key_of(0x42);
    std::int64_t now{kStart};
    std::unique_ptr<AuditLedger> ledger;
    LedgerOptions options;

    void SetUp() override {
        options.checkpoint_every = 8;
        ASSERT_FALSE(reopen());
    }

    std::error_code reopen(lsm::FileSystem* filesystem = nullptr) {
        ledger.reset();
        return AuditLedger::open(filesystem != nullptr ? filesystem : &fs, key, options, [this] { return ++now; }, ledger);
    }

    void fill(int n) {
        for (int i = 0; i < n; ++i) {
            const std::uint64_t expected = ledger->size();
            std::uint64_t index = 0;
            ASSERT_FALSE(ledger->append(make_entry(i), &index));
            ASSERT_EQ(index, expected);
        }
    }

    std::error_code open_copy(const std::vector<std::byte>& bytes, std::unique_ptr<AuditLedger>& out) {
        lsm::MemoryFileSystem copy;
        write_file(copy, bytes);
        return AuditLedger::open(&copy, key, options, [] { return kStart; }, out);
    }
};

// ------------------------------------------------------------------------------ basics

TEST_F(LedgerTest, EntriesAreProvablyInTheSignedTree) {
    fill(20);  // checkpoints at 8 and 16
    ASSERT_FALSE(ledger->checkpoint());
    const SignedTreeHead head = ledger->latest_tree_head();
    EXPECT_EQ(head.size, 20u);
    EXPECT_EQ(head.root, ledger->root());
    EXPECT_EQ(ledger->tree_heads().size(), 3u);
    EXPECT_TRUE(verify_tree_head(head, ledger->public_key()));

    for (std::uint64_t i = 0; i < 20; ++i) {
        std::vector<Hash> proof;
        ASSERT_FALSE(ledger->inclusion_proof(i, head.size, proof));
        const Entry e = *ledger->entry(i);
        EXPECT_TRUE(verify_entry_inclusion(e, i, head, proof, ledger->public_key())) << i;
        Entry altered = e;
        altered.outcome = "permit";
        EXPECT_FALSE(verify_entry_inclusion(altered, i, head, proof, ledger->public_key())) << i;
        EXPECT_FALSE(verify_entry_inclusion(e, i, head, proof, ed25519::public_key(key_of(0x43)))) << i;
    }
    // Timestamps are assigned by the ledger and never go backwards.
    const auto all = ledger->entries(0, 20);
    for (std::size_t i = 1; i < all.size(); ++i) {
        EXPECT_GE(all[i].timestamp_ms, all[i - 1].timestamp_ms);
    }
    std::vector<Hash> proof;
    EXPECT_EQ(ledger->inclusion_proof(20, 20, proof), LedgerErrc::out_of_range);
    EXPECT_TRUE(ledger->verify().ok);
}

TEST_F(LedgerTest, EntryEncodingIsCanonicalAndStrict) {
    const Entry e = make_entry(7);
    const std::vector<std::byte> bytes = encode(e);
    EXPECT_EQ(decode_entry(bytes), e);
    for (std::size_t n = 0; n < bytes.size(); ++n) {
        EXPECT_FALSE(decode_entry(std::span(bytes).first(n))) << n;
    }
    std::vector<std::byte> trailing = bytes;
    trailing.push_back(std::byte{0});
    EXPECT_FALSE(decode_entry(trailing));
}

TEST_F(LedgerTest, SurvivesRestartsAndTornWrites) {
    fill(13);
    const Hash root = ledger->root();
    ASSERT_FALSE(reopen());
    EXPECT_EQ(ledger->size(), 13u);
    EXPECT_EQ(ledger->root(), root);
    EXPECT_EQ(ledger->stats().recovered_entries, 13u);
    EXPECT_EQ(ledger->tree_heads().size(), 1u);

    // A crash mid-append: the torn record is dropped, the rest survives, appends continue.
    std::vector<std::byte> bytes = read_file(fs);
    bytes.resize(bytes.size() - 6);
    write_file(fs, bytes);
    ASSERT_FALSE(reopen());
    EXPECT_EQ(ledger->size(), 12u);
    EXPECT_GT(ledger->stats().dropped_torn_bytes, 0u);
    fill(3);
    ASSERT_FALSE(reopen());
    EXPECT_EQ(ledger->size(), 15u);
    EXPECT_TRUE(ledger->verify().ok);
}

// ------------------------------------------------------------------------- tamper evidence

TEST_F(LedgerTest, AnyFlippedBitIsDetected) {
    fill(16);
    const std::vector<std::byte> original = read_file(fs);
    ledger.reset();
    std::size_t detected = 0;
    std::size_t trials = 0;
    for (std::size_t at = 0; at < original.size(); at += 31) {
        std::vector<std::byte> bytes = original;
        bytes[at] ^= std::byte{0x10};
        std::unique_ptr<AuditLedger> l;
        const std::error_code ec = open_copy(bytes, l);
        ++trials;
        if (ec) {
            ++detected;
        }
        EXPECT_TRUE(ec) << "flip at byte " << at << " went unnoticed";
    }
    EXPECT_EQ(detected, trials);
}

TEST_F(LedgerTest, ACarefulAttackerIsCaughtByTheSignedRoot) {
    fill(16);  // tree heads at 8 and 16
    std::vector<Record> records = parse(read_file(fs));
    ledger.reset();

    // Rewrite entry 11's outcome: re-encode it, re-frame it, fix the CRC. Only the Merkle root
    // signed for size 16 can tell.
    const std::size_t r11 = entry_record(records, 11);
    Entry forged = *decode_entry(records[r11].payload);
    ASSERT_EQ(forged.outcome, "ok");
    forged.outcome = "denied";
    std::vector<Record> edited = records;
    edited[r11].payload = encode(forged);
    std::unique_ptr<AuditLedger> l;
    EXPECT_EQ(open_copy(serialize(edited), l), LedgerErrc::tampered);

    // ... and verify() narrows it down to the right window.
    lsm::MemoryFileSystem copy;
    write_file(copy, serialize(records));
    ASSERT_FALSE(AuditLedger::open(&copy, key, options, [] { return kStart; }, l));
    write_file(copy, serialize(edited));
    const VerificationReport report = l->verify();
    EXPECT_FALSE(report.ok);
    EXPECT_EQ(report.suspect_from, 8u);
    EXPECT_EQ(report.suspect_to, 16u);
    EXPECT_NE(report.problem.find("[8, 16)"), std::string::npos) << report.problem;

    // Deleting an entry, or swapping two, contradicts the signed roots as well.
    std::vector<Record> deleted = records;
    deleted.erase(deleted.begin() + static_cast<std::ptrdiff_t>(entry_record(records, 3)));
    EXPECT_TRUE(open_copy(serialize(deleted), l));
    std::vector<Record> swapped = records;
    std::swap(swapped[entry_record(records, 4)], swapped[entry_record(records, 5)]);
    EXPECT_TRUE(open_copy(serialize(swapped), l));
}

TEST_F(LedgerTest, TreeHeadsCannotBeForgedWithoutTheKey) {
    fill(16);
    std::vector<Record> records = parse(read_file(fs));
    ledger.reset();
    // The attacker rewrites entry 2 and rebuilds a complete, well-formed log — every tree head
    // recomputed and signed — but with their own key.
    lsm::MemoryFileSystem forged;
    std::unique_ptr<AuditLedger> attacker;
    ASSERT_FALSE(AuditLedger::open(&forged, key_of(0x66), options, [] { return kStart; }, attacker));
    std::size_t n = 0;
    for (const Record& r : records) {
        if (r.type != 1) {
            continue;
        }
        Entry e = *decode_entry(r.payload);
        if (n++ == 2) {
            e.actor = "user:nobody";
        }
        ASSERT_FALSE(attacker->append(e));
    }
    attacker.reset();
    std::unique_ptr<AuditLedger> l;
    EXPECT_EQ(open_copy(read_file(forged), l), LedgerErrc::bad_signature);
    // Editing a signed tree head's fields breaks its signature too.
    std::vector<Record> edited = records;
    for (Record& r : edited) {
        if (r.type == 2) {
            r.payload[r.payload.size() - 100] ^= std::byte{1};  // inside the root hash
            break;
        }
    }
    EXPECT_EQ(open_copy(serialize(edited), l), LedgerErrc::bad_signature);
}

TEST_F(LedgerTest, MonitorsCatchRollbackAndRewrittenHistory) {
    LedgerMonitor monitor(ledger->public_key());
    fill(8);
    SignedTreeHead h8 = ledger->latest_tree_head();
    ASSERT_FALSE(monitor.observe(h8, {}));
    fill(5);
    SignedTreeHead h13;
    ASSERT_FALSE(ledger->checkpoint(&h13));
    std::vector<Hash> proof;
    ASSERT_FALSE(ledger->consistency_proof(8, 13, proof));
    ASSERT_FALSE(monitor.observe(h13, proof));
    EXPECT_EQ(monitor.trusted()->size, 13u);

    // Rollback: the log is truncated back to 8 entries (locally undetectable: it is a valid,
    // shorter log), but a monitor that saw 13 refuses the older head.
    EXPECT_EQ(monitor.observe(h8, {}), LedgerErrc::rollback);

    // An insider holding the signing key rewrites entry 3 and re-signs everything: the new
    // head verifies, but no consistency proof can connect it to the trusted one.
    std::unique_ptr<AuditLedger> rewritten;
    lsm::MemoryFileSystem forged_fs;
    ASSERT_FALSE(AuditLedger::open(&forged_fs, key, options, [] { return kStart; }, rewritten));
    for (std::uint64_t i = 0; i < 13; ++i) {
        Entry e = *ledger->entry(i);
        if (i == 3) {
            e.outcome = "ok";
        }
        ASSERT_FALSE(rewritten->append(e));
    }
    fill(2);  // the honest ledger moves on too
    SignedTreeHead forged_head;
    ASSERT_FALSE(rewritten->checkpoint(&forged_head));
    ASSERT_TRUE(verify_tree_head(forged_head, ledger->public_key()));  // validly signed!
    std::vector<Hash> forged_proof;
    ASSERT_FALSE(rewritten->consistency_proof(13, 13, forged_proof));
    EXPECT_EQ(monitor.observe(forged_head, forged_proof), LedgerErrc::not_consistent);  // fork
    // A forged head for a later size cannot borrow the honest ledger's proof either.
    ASSERT_FALSE(rewritten->append(make_entry(99)));
    ASSERT_FALSE(rewritten->append(make_entry(100)));
    ASSERT_FALSE(rewritten->checkpoint(&forged_head));
    ASSERT_FALSE(ledger->consistency_proof(13, 15, proof));
    EXPECT_EQ(monitor.observe(forged_head, proof), LedgerErrc::not_consistent);
    // The honest continuation is accepted.
    SignedTreeHead h15;
    ASSERT_FALSE(ledger->checkpoint(&h15));
    ASSERT_FALSE(monitor.observe(h15, proof));

    SignedTreeHead tampered = h15;
    tampered.size = 16;
    EXPECT_EQ(monitor.observe(tampered, proof), LedgerErrc::bad_signature);
}

TEST_F(LedgerTest, VerifyNoticesTheFileChangingUnderARunningLedger) {
    fill(10);
    ASSERT_FALSE(ledger->checkpoint());
    EXPECT_TRUE(ledger->verify().ok);
    std::vector<std::byte> bytes = read_file(fs);
    // Truncate committed history behind the ledger's back.
    std::vector<Record> records = parse(bytes);
    records.resize(entry_record(records, 6));
    write_file(fs, serialize(records));
    const VerificationReport report = ledger->verify();
    EXPECT_FALSE(report.ok);
    EXPECT_NE(report.problem.find("lost entries"), std::string::npos) << report.problem;
}

TEST_F(LedgerTest, MemoryOnlyLedgersVerifyThemselves) {
    std::unique_ptr<AuditLedger> memory;
    LedgerOptions opts;
    opts.checkpoint_every = 4;
    ASSERT_FALSE(AuditLedger::open(nullptr, key, opts, [] { return kStart; }, memory));
    for (int i = 0; i < 10; ++i) {
        ASSERT_FALSE(memory->append(make_entry(i)));
    }
    const VerificationReport report = memory->verify();
    EXPECT_TRUE(report.ok) << report.problem;
    EXPECT_EQ(report.entries, 10u);
    EXPECT_EQ(report.tree_heads, 2u);
}

TEST_F(LedgerTest, ConcurrentAppendsFormOneConsistentLog) {
    std::vector<std::thread> threads;
    for (int t = 0; t < 4; ++t) {
        threads.emplace_back([this, t] {
            for (int i = 0; i < 25; ++i) {
                EXPECT_FALSE(ledger->append(make_entry(t * 100 + i)));
            }
        });
    }
    for (std::thread& t : threads) {
        t.join();
    }
    EXPECT_EQ(ledger->size(), 100u);
    EXPECT_TRUE(ledger->verify().ok);
    const Hash root = ledger->root();
    ASSERT_FALSE(reopen());
    EXPECT_EQ(ledger->root(), root);
}

TEST_F(LedgerTest, StorageFailuresAreReportedAndLeaveTheLogIntact) {
    fill(3);
    fs.set_write_budget(0);
    EXPECT_EQ(ledger->append(make_entry(50)), LedgerErrc::storage_failure);
    EXPECT_EQ(ledger->stats().append_failures, 1u);
    EXPECT_EQ(ledger->size(), 3u);
    fs.set_write_budget(-1);
    ASSERT_FALSE(ledger->append(make_entry(51)));
    ASSERT_FALSE(reopen());
    EXPECT_EQ(ledger->size(), 4u);
    EXPECT_EQ(ledger->entry(3)->action, "action-51");
}

}  // namespace
