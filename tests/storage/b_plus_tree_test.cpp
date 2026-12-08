#include "blackbox/storage/b_plus_tree.hpp"

#include "blackbox/storage/page_store.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <cstring>
#include <map>
#include <random>
#include <vector>

namespace blackbox::storage {
namespace {

using Key = std::array<std::byte, 8>;

Key k(std::uint64_t v) { return encode_key_u64(v); }

std::unique_ptr<BPlusTree> make_tree(BufferPoolManager& pool, BPlusTreeOptions options = {}) {
    PageId meta = kInvalidPageId;
    EXPECT_FALSE(BPlusTree::create(pool, options, meta));
    std::unique_ptr<BPlusTree> tree;
    EXPECT_FALSE(BPlusTree::open(pool, meta, tree));
    return tree;
}

BPlusTreeOptions small(std::uint16_t leaf, std::uint16_t internal) {
    BPlusTreeOptions options;
    options.leaf_max = leaf;
    options.internal_max = internal;
    return options;
}

BPlusTreeStats validated(BPlusTree& tree) {
    BPlusTreeStats stats;
    EXPECT_FALSE(tree.validate(stats));
    return stats;
}

std::vector<std::uint64_t> all_keys(BPlusTree& tree) {
    std::vector<std::uint64_t> keys;
    BPlusTreeIterator it;
    EXPECT_FALSE(tree.begin(it));
    while (it.valid()) {
        keys.push_back(decode_key_u64(it.key()));
        EXPECT_FALSE(it.next());
    }
    return keys;
}

std::size_t live_pages(const MemoryPageStore& store, PageId up_to) {
    std::size_t count = 0;
    for (PageId p = 0; p < up_to; ++p) {
        if (store.contains(p)) {
            ++count;
        }
    }
    return count;
}

TEST(BPlusTree, KeyEncodingSortsNumerically) {
    EXPECT_LT(std::memcmp(k(255).data(), k(256).data(), 8), 0);
    EXPECT_LT(std::memcmp(k(1).data(), k(1ULL << 40).data(), 8), 0);
    EXPECT_EQ(decode_key_u64(k(0x0102030405060708u)), 0x0102030405060708u);
    EXPECT_EQ(k(0x0102030405060708u)[0], std::byte{0x01});
}

TEST(BPlusTree, EmptyTree) {
    MemoryPageStore store;
    BufferPoolManager pool(store, 16);
    auto tree = make_tree(pool);
    std::uint64_t value = 0;
    EXPECT_EQ(tree->find(k(1), value), StorageErrc::key_not_found);
    EXPECT_EQ(tree->erase(k(1)), StorageErrc::key_not_found);
    BPlusTreeIterator it;
    ASSERT_FALSE(tree->begin(it));
    EXPECT_FALSE(it.valid());
    const BPlusTreeStats stats = validated(*tree);
    EXPECT_EQ(stats.height, 1u);
    EXPECT_EQ(stats.entries, 0u);
    EXPECT_EQ(tree->leaf_max(), (kPageSize - 32) / 16);
}

TEST(BPlusTree, RejectsBadArguments) {
    MemoryPageStore store;
    BufferPoolManager pool(store, 16);
    PageId meta = kInvalidPageId;
    EXPECT_EQ(BPlusTree::create(pool, small(2, 4), meta), StorageErrc::invalid_argument);
    EXPECT_EQ(BPlusTree::create(pool, small(4, 2), meta), StorageErrc::invalid_argument);
    BPlusTreeOptions huge;
    huge.key_size = 2000;
    EXPECT_EQ(BPlusTree::create(pool, huge, meta), StorageErrc::invalid_argument);

    auto tree = make_tree(pool);
    const std::array<std::byte, 4> short_key{};
    EXPECT_EQ(tree->insert(short_key, 1), StorageErrc::invalid_argument);
    std::unique_ptr<BPlusTree> bogus;
    PageId data_page = kInvalidPageId;
    {
        WritePageGuard guard;
        ASSERT_FALSE(pool.new_page(data_page, guard));
    }
    EXPECT_EQ(BPlusTree::open(pool, data_page, bogus), StorageErrc::page_corrupt);
}

TEST(BPlusTree, LeafByteLayout) {
    MemoryPageStore store;
    BufferPoolManager pool(store, 16);
    auto tree = make_tree(pool);
    ASSERT_FALSE(tree->insert(k(0x20), 0xAAAA));
    ASSERT_FALSE(tree->insert(k(0x10), 0xBBBB));

    ReadPageGuard meta;
    ASSERT_FALSE(pool.fetch_read(tree->meta_page(), meta));
    EXPECT_EQ(std::memcmp(meta.data().data() + 16, "BBXBTREE", 8), 0);
    PageId root = 0;
    std::memcpy(&root, meta.data().data() + 24, 8);
    meta.drop();

    ReadPageGuard leaf;
    ASSERT_FALSE(pool.fetch_read(root, leaf));
    const auto bytes = leaf.data();
    for (std::size_t i = 0; i < 8; ++i) {
        EXPECT_EQ(bytes[i], std::byte{0}) << "page LSN must stay 0 (not WAL-logged)";
    }
    EXPECT_EQ(bytes[16], std::byte{1});  // leaf
    EXPECT_EQ(bytes[17], std::byte{0});  // level
    EXPECT_EQ(bytes[18], std::byte{2});  // size
    EXPECT_EQ(bytes[20], std::byte{8});  // key size
    for (std::size_t i = 24; i < 32; ++i) {
        EXPECT_EQ(bytes[i], std::byte{0xFF}) << "no next leaf";
    }
    // Entries sorted: (0x10, 0xBBBB) at 32, (0x20, 0xAAAA) at 48; key big-endian, value LE.
    EXPECT_EQ(bytes[32 + 7], std::byte{0x10});
    EXPECT_EQ(bytes[40], std::byte{0xBB});
    EXPECT_EQ(bytes[41], std::byte{0xBB});
    EXPECT_EQ(bytes[48 + 7], std::byte{0x20});
    EXPECT_EQ(bytes[56], std::byte{0xAA});
}

TEST(BPlusTree, SplitsGrowTheTreeAndFindsEverything) {
    for (const auto& [leaf, internal] : {std::pair{3, 3}, {4, 4}, {5, 3}, {3, 7}, {16, 16}}) {
        for (const int order : {0, 1, 2}) {  // ascending, descending, random
            MemoryPageStore store;
            BufferPoolManager pool(store, 64);
            auto tree = make_tree(pool, small(static_cast<std::uint16_t>(leaf), static_cast<std::uint16_t>(internal)));
            std::vector<std::uint64_t> keys(1500);
            for (std::size_t i = 0; i < keys.size(); ++i) {
                keys[i] = i * 3 + 1;
            }
            if (order == 1) {
                std::reverse(keys.begin(), keys.end());
            } else if (order == 2) {
                std::shuffle(keys.begin(), keys.end(), std::mt19937_64(9));
            }
            for (std::size_t i = 0; i < keys.size(); ++i) {
                ASSERT_FALSE(tree->insert(k(keys[i]), keys[i] * 10));
                if (i % 293 == 0) {
                    ASSERT_NO_FATAL_FAILURE(validated(*tree));
                }
            }
            const BPlusTreeStats stats = validated(*tree);
            EXPECT_EQ(stats.entries, keys.size());
            EXPECT_GE(stats.height, 3u) << leaf << "/" << internal;
            for (const std::uint64_t key : keys) {
                std::uint64_t value = 0;
                ASSERT_FALSE(tree->find(k(key), value)) << key;
                EXPECT_EQ(value, key * 10);
                std::uint64_t missing = 0;
                EXPECT_EQ(tree->find(k(key + 1), missing), StorageErrc::key_not_found);
            }
            EXPECT_EQ(tree->insert(k(keys[0]), 0), StorageErrc::duplicate_key);
            std::vector<std::uint64_t> sorted = keys;
            std::sort(sorted.begin(), sorted.end());
            EXPECT_EQ(all_keys(*tree), sorted);
        }
    }
}

TEST(BPlusTree, MergesShrinkTheTreeAndFreePages) {
    for (const auto& [leaf, internal] : {std::pair{3, 3}, {4, 5}, {6, 3}}) {
        MemoryPageStore store;
        BufferPoolManager pool(store, 64);
        auto tree = make_tree(pool, small(static_cast<std::uint16_t>(leaf), static_cast<std::uint16_t>(internal)));
        std::vector<std::uint64_t> keys(1200);
        for (std::size_t i = 0; i < keys.size(); ++i) {
            keys[i] = i;
            ASSERT_FALSE(tree->insert(k(i), i));
        }
        ASSERT_FALSE(pool.flush_all());
        constexpr PageId high_water = 5000;  // MemoryPageStore hands out ids from 0; ~1000 used here
        EXPECT_GT(live_pages(store, high_water), 300u);

        std::shuffle(keys.begin(), keys.end(), std::mt19937_64(5));
        for (std::size_t i = 0; i < keys.size(); ++i) {
            ASSERT_FALSE(tree->erase(k(keys[i]))) << keys[i];
            EXPECT_EQ(tree->erase(k(keys[i])), StorageErrc::key_not_found);
            if (i % 61 == 0) {
                ASSERT_NO_FATAL_FAILURE(validated(*tree));
            }
        }
        const BPlusTreeStats stats = validated(*tree);
        EXPECT_EQ(stats.entries, 0u);
        EXPECT_EQ(stats.height, 1u) << "the root should collapse back to a leaf";
        EXPECT_EQ(live_pages(store, high_water), 2u) << "only the meta page and the root leaf remain";
        EXPECT_GT(tree->pessimistic_passes(), 0u);
    }
}

TEST(BPlusTree, RandomOperationsMatchAStdMap) {
    for (const auto& [leaf, internal] : {std::pair{3, 3}, {4, 4}, {7, 5}, {0, 0}}) {
        MemoryPageStore store;
        BufferPoolManager pool(store, 48);
        auto tree = make_tree(pool, small(static_cast<std::uint16_t>(leaf), static_cast<std::uint16_t>(internal)));
        std::map<std::uint64_t, std::uint64_t> model;
        std::mt19937_64 rng(static_cast<std::uint64_t>(leaf * 31 + internal));
        for (int op = 0; op < 12'000; ++op) {
            const std::uint64_t key = rng() % 3000;
            const std::uint64_t roll = rng() % 10;
            if (roll < 5) {
                const std::error_code ec = tree->insert(k(key), static_cast<std::uint64_t>(op));
                if (model.contains(key)) {
                    ASSERT_EQ(ec, StorageErrc::duplicate_key);
                } else {
                    ASSERT_FALSE(ec);
                    model[key] = static_cast<std::uint64_t>(op);
                }
            } else if (roll < 8) {
                const std::error_code ec = tree->erase(k(key));
                ASSERT_EQ(!ec, model.erase(key) == 1) << ec.message();
            } else if (roll < 9) {
                std::uint64_t value = 0;
                const std::error_code ec = tree->find(k(key), value);
                const auto it = model.find(key);
                ASSERT_EQ(!ec, it != model.end());
                if (it != model.end()) {
                    ASSERT_EQ(value, it->second);
                }
            } else {
                const std::uint64_t to = key + rng() % 200;
                std::vector<std::pair<std::uint64_t, std::uint64_t>> got;
                ASSERT_FALSE(tree->scan(k(key), k(to), [&](std::span<const std::byte> found, std::uint64_t value) {
                    got.emplace_back(decode_key_u64(found), value);
                    return true;
                }));
                std::vector<std::pair<std::uint64_t, std::uint64_t>> expected(model.lower_bound(key),
                                                                               model.upper_bound(to));
                ASSERT_EQ(got, expected) << "scan [" << key << ", " << to << "]";
            }
            if (op % 500 == 0) {
                ASSERT_NO_FATAL_FAILURE(validated(*tree));
            }
        }
        EXPECT_EQ(validated(*tree).entries, model.size());
    }
}

TEST(BPlusTree, IteratorSeekAndEarlyStop) {
    MemoryPageStore store;
    BufferPoolManager pool(store, 32);
    auto tree = make_tree(pool, small(4, 4));
    for (std::uint64_t v = 10; v <= 1000; v += 10) {
        ASSERT_FALSE(tree->insert(k(v), v));
    }
    BPlusTreeIterator it;
    ASSERT_FALSE(tree->seek(k(455), it));
    ASSERT_TRUE(it.valid());
    EXPECT_EQ(decode_key_u64(it.key()), 460u);
    ASSERT_FALSE(tree->seek(k(460), it));
    EXPECT_EQ(decode_key_u64(it.key()), 460u);
    ASSERT_FALSE(tree->seek(k(1001), it));
    EXPECT_FALSE(it.valid());
    ASSERT_FALSE(tree->seek(k(0), it));
    EXPECT_EQ(it.value(), 10u);
    it.reset();

    int visited = 0;
    ASSERT_FALSE(tree->scan(k(0), k(~0ULL), [&](std::span<const std::byte>, std::uint64_t) { return ++visited < 7; }));
    EXPECT_EQ(visited, 7);
}

TEST(BPlusTree, WideKeys) {
    MemoryPageStore store;
    BufferPoolManager pool(store, 32);
    BPlusTreeOptions options;
    options.key_size = 24;
    options.leaf_max = 5;
    options.internal_max = 4;
    auto tree = make_tree(pool, options);
    std::map<std::string, std::uint64_t> model;
    std::mt19937_64 rng(3);
    for (int i = 0; i < 2000; ++i) {
        std::string key(24, '\0');
        for (char& c : key) {
            c = static_cast<char>('a' + rng() % 26);
        }
        model[key] = static_cast<std::uint64_t>(i);
        ASSERT_FALSE(tree->insert(std::as_bytes(std::span(key)), static_cast<std::uint64_t>(i)));
    }
    validated(*tree);
    BPlusTreeIterator it;
    ASSERT_FALSE(tree->begin(it));
    for (const auto& [key, value] : model) {
        ASSERT_TRUE(it.valid());
        EXPECT_EQ(std::string(reinterpret_cast<const char*>(it.key().data()), 24), key);
        EXPECT_EQ(it.value(), value);
        ASSERT_FALSE(it.next());
    }
    EXPECT_FALSE(it.valid());
}

TEST(BPlusTree, PersistsAcrossPoolRestartsWithEviction) {
    MemoryPageStore store;
    PageId meta = kInvalidPageId;
    {
        BufferPoolManager pool(store, 24);  // far fewer frames than tree pages: constant eviction
        ASSERT_FALSE(BPlusTree::create(pool, small(4, 4), meta));
        std::unique_ptr<BPlusTree> tree;
        ASSERT_FALSE(BPlusTree::open(pool, meta, tree));
        for (std::uint64_t v = 0; v < 3000; ++v) {
            ASSERT_FALSE(tree->insert(k(v * 7 % 3001), v));
        }
        for (std::uint64_t v = 0; v < 3000; v += 3) {
            ASSERT_FALSE(tree->erase(k(v * 7 % 3001)));
        }
        EXPECT_GT(pool.stats().evictions, 1000u);
    }  // the pool flushes on destruction
    BufferPoolManager pool(store, 24);
    std::unique_ptr<BPlusTree> tree;
    ASSERT_FALSE(BPlusTree::open(pool, meta, tree));
    const BPlusTreeStats stats = validated(*tree);
    EXPECT_EQ(stats.entries, 2000u);
    for (std::uint64_t v = 0; v < 3000; ++v) {
        std::uint64_t value = 0;
        const std::error_code ec = tree->find(k(v * 7 % 3001), value);
        if (v % 3 == 0) {
            EXPECT_EQ(ec, StorageErrc::key_not_found);
        } else {
            ASSERT_FALSE(ec);
            EXPECT_EQ(value, v);
        }
    }
}

TEST(BPlusTree, SplitRefusedForLackOfFramesLeavesTheTreeIntact) {
    MemoryPageStore store;
    BufferPoolManager pool(store, 8);  // below the ~2 x height + 2 pins a deep split needs
    auto tree = make_tree(pool, small(3, 3));
    std::uint64_t inserted = 0;
    std::error_code failure;
    for (std::uint64_t v = 0; v < 5000 && !failure; ++v) {
        failure = tree->insert(k(v), v);
        if (!failure) {
            ++inserted;
        }
    }
    ASSERT_EQ(failure, StorageErrc::no_free_frames) << "the tree never outgrew the pool";
    const BPlusTreeStats stats = validated(*tree);
    EXPECT_EQ(stats.entries, inserted) << "a refused split must not change anything";
    std::uint64_t value = 0;
    EXPECT_EQ(tree->find(k(inserted), value), StorageErrc::key_not_found);
    for (std::uint64_t v = 0; v < inserted; ++v) {
        ASSERT_FALSE(tree->find(k(v), value)) << v;
    }
    // The tree stays fully usable after the refused split.
    for (std::uint64_t v = 0; v < inserted; v += 2) {
        ASSERT_FALSE(tree->erase(k(v)));
    }
    EXPECT_EQ(validated(*tree).entries, inserted / 2);
}

}  // namespace
}  // namespace blackbox::storage
