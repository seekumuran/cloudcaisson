#include "blackbox/storage/lsm/bloom_filter.hpp"
#include "blackbox/storage/lsm/file_system.hpp"
#include "blackbox/storage/lsm/format.hpp"
#include "blackbox/storage/lsm/memtable.hpp"
#include "blackbox/storage/lsm/sstable.hpp"

#include "blackbox/storage/storage_error.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <map>
#include <random>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

namespace blackbox::storage::lsm {
namespace {

std::vector<std::byte> b(std::string_view text) {
    std::vector<std::byte> out(text.size());
    if (!text.empty()) {  // memcpy with the null data() of an empty vector is UB
        std::memcpy(out.data(), text.data(), text.size());
    }
    return out;
}

std::string str(Bytes bytes) { return std::string(reinterpret_cast<const char*>(bytes.data()), bytes.size()); }

std::string key_of(int i) {
    char buffer[16];
    std::snprintf(buffer, sizeof(buffer), "key%07d", i);
    return buffer;
}

// ----------------------------------------------------------------------------------------------
// Format
// ----------------------------------------------------------------------------------------------

TEST(LsmFormat, InternalKeyOrdering) {
    const auto a5 = make_internal_key(b("a"), 5, ValueType::value);
    const auto a9 = make_internal_key(b("a"), 9, ValueType::value);
    const auto a9del = make_internal_key(b("a"), 9, ValueType::deletion);
    const auto ab1 = make_internal_key(b("ab"), 1, ValueType::value);
    const auto b1 = make_internal_key(b("b"), 1, ValueType::value);
    EXPECT_LT(compare_internal_keys(a9, a5), 0) << "newer versions sort first";
    EXPECT_LT(compare_internal_keys(a9, a9del), 0) << "value (type 1) before deletion (type 0) at equal sequence";
    EXPECT_LT(compare_internal_keys(a5, ab1), 0) << "prefix sorts first";
    EXPECT_LT(compare_internal_keys(ab1, b1), 0);
    EXPECT_EQ(sequence_of(a9), 9u);
    EXPECT_EQ(type_of(a9del), ValueType::deletion);
    EXPECT_EQ(str(user_key_of(ab1)), "ab");
    EXPECT_LT(compare_internal_keys(lookup_key(b("a"), 7), a5), 0);
    EXPECT_GT(compare_internal_keys(lookup_key(b("a"), 7), a9), 0) << "a lookup at 7 skips sequence 9";
}

TEST(LsmFormat, Varint32RoundTrip) {
    for (const std::uint32_t value : {0u, 1u, 127u, 128u, 300u, 16383u, 16384u, 0xFFFF'FFFFu}) {
        std::vector<std::byte> out;
        put_varint32(out, value);
        std::size_t pos = 0;
        std::uint32_t decoded = 0;
        ASSERT_TRUE(get_varint32(out, pos, decoded));
        EXPECT_EQ(decoded, value);
        EXPECT_EQ(pos, out.size());
        std::size_t short_pos = 0;
        if (out.size() > 1) {
            EXPECT_FALSE(get_varint32(Bytes(out).first(out.size() - 1), short_pos, decoded));
        }
    }
}

// ----------------------------------------------------------------------------------------------
// Bloom filter
// ----------------------------------------------------------------------------------------------

TEST(LsmBloom, NoFalseNegativesAndBoundedFalsePositives) {
    for (const int bits : {6, 10, 16}) {
        BloomFilterBuilder builder(bits);
        for (int i = 0; i < 10'000; ++i) {
            builder.add(b(key_of(i)));
        }
        const auto filter = builder.finish();
        EXPECT_EQ(static_cast<int>(filter.back()), static_cast<int>(std::lround(bits * 0.6931)));
        for (int i = 0; i < 10'000; ++i) {
            ASSERT_TRUE(bloom_may_contain(filter, b(key_of(i)))) << "false negative for " << key_of(i);
        }
        int false_positives = 0;
        for (int i = 10'000; i < 30'000; ++i) {
            false_positives += bloom_may_contain(filter, b(key_of(i))) ? 1 : 0;
        }
        const double rate = false_positives / 20'000.0;
        // Theory: ~0.6185^bits -> 5.6% (6), 0.82% (10), 0.046% (16). Allow 2x.
        const double bound = 2.0 * std::pow(0.6185, bits);
        EXPECT_LT(rate, bound) << bits << " bits/key: " << rate;
    }
}

TEST(LsmBloom, MalformedFiltersNeverRejects) {
    EXPECT_TRUE(bloom_may_contain({}, b("x")));
    std::vector<std::byte> bad(16, std::byte{0});
    bad.back() = std::byte{99};
    EXPECT_TRUE(bloom_may_contain(bad, b("x")));
    BloomFilterBuilder empty(10);
    EXPECT_FALSE(bloom_may_contain(empty.finish(), b("anything")));
}

// ----------------------------------------------------------------------------------------------
// MemTable
// ----------------------------------------------------------------------------------------------

TEST(LsmMemTable, VersionsSnapshotsAndDeletes) {
    MemTable table;
    table.add(1, ValueType::value, b("k"), b("v1"));
    table.add(2, ValueType::value, b("other"), b("o"));
    table.add(3, ValueType::value, b("k"), b("v3"));
    table.add(4, ValueType::deletion, b("k"), {});
    table.add(5, ValueType::value, b("k"), b("v5"));
    std::vector<std::byte> value;
    EXPECT_EQ(table.get(b("k"), 5, value), MemTable::Lookup::found);
    EXPECT_EQ(str(value), "v5");
    EXPECT_EQ(table.get(b("k"), 4, value), MemTable::Lookup::deleted);
    EXPECT_EQ(table.get(b("k"), 3, value), MemTable::Lookup::found);
    EXPECT_EQ(str(value), "v3");
    EXPECT_EQ(table.get(b("k"), 2, value), MemTable::Lookup::found);
    EXPECT_EQ(str(value), "v1");
    EXPECT_EQ(table.get(b("k"), 0, value), MemTable::Lookup::not_found);
    EXPECT_EQ(table.get(b("missing"), 9, value), MemTable::Lookup::not_found);
    EXPECT_EQ(table.get(b("o"), 9, value), MemTable::Lookup::not_found) << "prefix of another key";
    EXPECT_EQ(table.entries(), 5u);

    const auto it = table.iterator();
    std::vector<std::pair<std::string, SequenceNumber>> order;
    for (it->seek_to_first(); it->valid(); it->next()) {
        order.emplace_back(str(user_key_of(it->key())), sequence_of(it->key()));
    }
    const std::vector<std::pair<std::string, SequenceNumber>> expected = {
        {"k", 5}, {"k", 4}, {"k", 3}, {"k", 1}, {"other", 2}};
    EXPECT_EQ(order, expected);
}

TEST(LsmMemTable, ConcurrentReadersDuringInserts) {
    MemTable table;
    constexpr int kKeys = 20'000;
    std::atomic<int> published{0};
    std::vector<int> order(kKeys);
    for (int i = 0; i < kKeys; ++i) {
        order[static_cast<std::size_t>(i)] = i;
    }
    std::shuffle(order.begin(), order.end(), std::mt19937(7));
    std::atomic<bool> done{false};
    std::vector<std::thread> readers;
    for (int r = 0; r < 4; ++r) {
        readers.emplace_back([&, r] {
            std::mt19937 rng(static_cast<unsigned>(r));
            std::vector<std::byte> value;
            while (!done.load()) {
                const int visible = published.load(std::memory_order_acquire);
                if (visible > 0) {
                    const int i = order[rng() % static_cast<unsigned>(visible)];
                    ASSERT_EQ(table.get(b(key_of(i)), kMaxSequence, value), MemTable::Lookup::found) << key_of(i);
                    ASSERT_EQ(str(value), "v" + std::to_string(i));
                }
                const auto it = table.iterator();
                std::string previous;
                int count = 0;
                for (it->seek_to_first(); it->valid() && count < 2000; it->next(), ++count) {
                    const std::string key = str(user_key_of(it->key()));
                    ASSERT_LT(previous, key) << "iterator out of order";
                    previous = key;
                }
            }
        });
    }
    for (int i = 0; i < kKeys; ++i) {
        const int k = order[static_cast<std::size_t>(i)];
        table.add(static_cast<SequenceNumber>(i + 1), ValueType::value, b(key_of(k)), b("v" + std::to_string(k)));
        published.store(i + 1, std::memory_order_release);
    }
    done = true;
    for (auto& reader : readers) {
        reader.join();
    }
    EXPECT_EQ(table.entries(), static_cast<std::size_t>(kKeys));
    EXPECT_GT(table.approximate_bytes(), static_cast<std::size_t>(kKeys) * 20);
}

// ----------------------------------------------------------------------------------------------
// SSTable
// ----------------------------------------------------------------------------------------------

struct BuiltTable {
    std::shared_ptr<LogStorage> file;
    std::unique_ptr<TableReader> reader;
    TableInfo info;
};

bool internal_less(const std::vector<std::byte>& a, const std::vector<std::byte>& b) {
    return compare_internal_keys(a, b) < 0;
}

using EntryMap = std::map<std::vector<std::byte>, std::string, bool (*)(const std::vector<std::byte>&, const std::vector<std::byte>&)>;

BuiltTable build(MemoryFileSystem& fs, const EntryMap& entries, std::size_t block_size = 256) {
    BuiltTable t;
    EXPECT_FALSE(fs.open("t.sst", true, t.file));
    TableBuilder builder(*t.file, TableOptions{block_size, 10});
    for (const auto& [key, value] : entries) {
        EXPECT_FALSE(builder.add(key, b(value)));
    }
    EXPECT_FALSE(builder.finish(t.info));
    EXPECT_FALSE(TableReader::open(t.file, t.reader));
    return t;
}

TEST(LsmSSTable, BuildReadAndIterate) {
    MemoryFileSystem fs;
    EntryMap entries(internal_less);
    for (int i = 0; i < 2000; ++i) {
        entries[make_internal_key(b(key_of(i * 2)), static_cast<SequenceNumber>(i + 10), ValueType::value)] =
            "value" + std::to_string(i);
    }
    entries[make_internal_key(b(key_of(10)), 3, ValueType::value)] = "old";              // older version
    entries[make_internal_key(b(key_of(20)), 99'999, ValueType::deletion)] = "";       // tombstone
    BuiltTable t = build(fs, entries);
    EXPECT_EQ(t.reader->entries(), entries.size());
    EXPECT_GT(t.reader->data_blocks(), 50u);
    EXPECT_EQ(t.info.entries, entries.size());
    EXPECT_EQ(str(user_key_of(t.info.smallest)), key_of(0));
    EXPECT_EQ(str(user_key_of(t.info.largest)), key_of(3998));

    std::vector<std::byte> value;
    MemTable::Lookup result{};
    ASSERT_FALSE(t.reader->get(b(key_of(10)), kMaxSequence, result, value));
    EXPECT_EQ(result, MemTable::Lookup::found);
    EXPECT_EQ(str(value), "value5");
    ASSERT_FALSE(t.reader->get(b(key_of(10)), 5, result, value));
    EXPECT_EQ(result, MemTable::Lookup::found);
    EXPECT_EQ(str(value), "old") << "snapshot below the newest version";
    ASSERT_FALSE(t.reader->get(b(key_of(20)), kMaxSequence, result, value));
    EXPECT_EQ(result, MemTable::Lookup::deleted);
    ASSERT_FALSE(t.reader->get(b(key_of(20)), 100, result, value));
    EXPECT_EQ(result, MemTable::Lookup::found);

    // Absent keys: the Bloom filter should answer almost all of them without a block read.
    const std::uint64_t reads_before = t.reader->block_reads();
    int found = 0;
    for (int i = 0; i < 2000; ++i) {
        ASSERT_FALSE(t.reader->get(b(key_of(i * 2 + 1)), kMaxSequence, result, value));
        found += result == MemTable::Lookup::not_found ? 0 : 1;
    }
    EXPECT_EQ(found, 0);
    EXPECT_GT(t.reader->bloom_rejections(), 1900u);
    EXPECT_LT(t.reader->block_reads() - reads_before, 100u);

    const auto it = t.reader->iterator();
    std::size_t count = 0;
    std::vector<std::byte> previous;
    for (it->seek_to_first(); it->valid(); it->next(), ++count) {
        const auto key = std::vector<std::byte>(it->key().begin(), it->key().end());
        ASSERT_TRUE(previous.empty() || compare_internal_keys(previous, key) < 0);
        previous = key;
    }
    ASSERT_FALSE(it->status());
    EXPECT_EQ(count, entries.size());
    it->seek(lookup_key(b(key_of(1001)), kMaxSequence));
    ASSERT_TRUE(it->valid());
    EXPECT_EQ(str(user_key_of(it->key())), key_of(1002));
    it->seek(lookup_key(b("zzz"), kMaxSequence));
    EXPECT_FALSE(it->valid());
}

TEST(LsmSSTable, FooterLayoutAndCorruptionDetection) {
    MemoryFileSystem fs;
    EntryMap entries(internal_less);
    for (int i = 0; i < 300; ++i) {
        entries[make_internal_key(b(key_of(i)), 1, ValueType::value)] = std::string(20, 'x');
    }
    BuiltTable t = build(fs, entries);
    std::uint64_t size = 0;
    ASSERT_FALSE(t.file->size(size));
    EXPECT_EQ(size, t.info.file_size);
    std::vector<std::byte> magic(8);
    std::size_t read = 0;
    ASSERT_FALSE(t.file->read_at(size - 8, magic, read));
    EXPECT_EQ(str(magic), "BBXSST01");

    // Flip a byte inside the first data block: lookups that read it report corruption.
    std::vector<std::byte> one(1);
    ASSERT_FALSE(t.file->read_at(10, one, read));
    one[0] ^= std::byte{0x40};
    ASSERT_FALSE(t.file->write_at(10, one));
    std::vector<std::byte> value;
    MemTable::Lookup result{};
    EXPECT_EQ(t.reader->get(b(key_of(0)), kMaxSequence, result, value), StorageErrc::page_corrupt);
    const auto it = t.reader->iterator();
    it->seek_to_first();
    EXPECT_FALSE(it->valid());
    EXPECT_EQ(it->status(), StorageErrc::page_corrupt);

    // A damaged footer makes the table unopenable.
    one[0] = std::byte{0};
    ASSERT_FALSE(t.file->write_at(size - 1, one));
    std::unique_ptr<TableReader> reopened;
    EXPECT_EQ(TableReader::open(t.file, reopened), StorageErrc::page_corrupt);
}

TEST(LsmSSTable, RejectsOutOfOrderKeys) {
    MemoryFileSystem fs;
    std::shared_ptr<LogStorage> file;
    ASSERT_FALSE(fs.open("x.sst", true, file));
    TableBuilder builder(*file, {});
    ASSERT_FALSE(builder.add(make_internal_key(b("b"), 1, ValueType::value), b("1")));
    EXPECT_EQ(builder.add(make_internal_key(b("a"), 1, ValueType::value), b("2")), StorageErrc::invalid_argument);
    EXPECT_EQ(builder.add(make_internal_key(b("b"), 1, ValueType::value), b("2")), StorageErrc::invalid_argument);
}

}  // namespace
}  // namespace blackbox::storage::lsm
