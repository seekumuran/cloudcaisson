#include "blackbox/storage/sql/binder.hpp"
#include "blackbox/storage/sql/catalog.hpp"
#include "blackbox/wire/crc32c.hpp"

#include <gtest/gtest.h>

#include <atomic>
#include <string>
#include <thread>
#include <vector>

namespace blackbox::storage::sql {
namespace {

/// Binds a CREATE TABLE and applies it, as an executor would.
TableId create(Catalog& catalog, std::string_view sql) {
    SqlResult<BoundStatement> bound = plan_query(catalog, sql);
    EXPECT_TRUE(bound.ok()) << (bound.ok() ? "" : format_error(bound.error(), sql));
    if (!bound.ok()) {
        return 0;
    }
    const auto& ddl = bound.value().plan.as<LogicalCreateTable>();
    SqlResult<TableId> id = catalog.create_table(ddl.schema, ddl.if_not_exists);
    EXPECT_TRUE(id.ok()) << (id.ok() ? "" : id.error().message);
    return id.ok() ? id.value() : 0;
}

ColumnSchema column(std::string name, LogicalType type, bool nullable = true) {
    return ColumnSchema{std::move(name), type, nullable, std::nullopt};
}

void populate(Catalog& catalog) {
    create(catalog,
           "CREATE TABLE users (id BIGINT PRIMARY KEY, name VARCHAR(40) NOT NULL, age SMALLINT CHECK (age >= 0), "
           "email TEXT UNIQUE, balance DECIMAL(10, 2) DEFAULT 0, created TIMESTAMP DEFAULT now(), "
           "CONSTRAINT adult CHECK (age IS NULL OR age < 200))");
    create(catalog,
           "CREATE TABLE orders (id BIGINT PRIMARY KEY, user_id BIGINT NOT NULL REFERENCES users, "
           "total DECIMAL(12, 2) NOT NULL, placed DATE, parent BIGINT, "
           "CONSTRAINT fk_parent FOREIGN KEY (parent) REFERENCES orders (id))");
}

TEST(SqlCatalog, CreateFindAndDrop) {
    Catalog catalog;
    EXPECT_EQ(catalog.version(), 0U);
    populate(catalog);
    EXPECT_EQ(catalog.version(), 2U);

    const auto users = catalog.find_table("users");
    ASSERT_NE(users, nullptr);
    EXPECT_EQ(users->id, 1U);
    EXPECT_EQ(users->columns.size(), 6U);
    EXPECT_EQ(users->find_column("email"), 3U);
    EXPECT_FALSE(users->find_column("EMAIL").has_value());
    EXPECT_FALSE(users->columns[0].nullable);  // primary key implies NOT NULL
    EXPECT_EQ(users->primary_key->columns, std::vector<std::uint32_t>{0});
    EXPECT_EQ(users->unique_keys.size(), 1U);
    EXPECT_EQ(users->checks.size(), 2U);
    EXPECT_EQ(users->checks[1].name, std::optional<std::string>("adult"));
    EXPECT_TRUE(users->columns[4].default_value.has_value());

    const auto orders = catalog.find_table(2);
    ASSERT_NE(orders, nullptr);
    EXPECT_EQ(orders->name, "orders");
    ASSERT_EQ(orders->foreign_keys.size(), 2U);
    EXPECT_EQ(orders->foreign_keys[0].referenced_table, 1U);
    EXPECT_EQ(orders->foreign_keys[0].referenced_columns, std::vector<std::uint32_t>{0});
    EXPECT_EQ(orders->foreign_keys[1].referenced_table, 2U);  // self reference bound to its own id
    EXPECT_EQ(catalog.tables().size(), 2U);

    EXPECT_EQ(catalog.drop_table("users").error().code, SqlErrc::dependent_objects);
    EXPECT_EQ(catalog.drop_table("orders").value(), 2U);  // its self-reference does not block it
    EXPECT_EQ(catalog.drop_table("users").value(), 1U);
    EXPECT_EQ(catalog.drop_table("users").error().code, SqlErrc::unknown_table);
    EXPECT_EQ(catalog.drop_table("users", /*if_exists=*/true).value(), 0U);
    EXPECT_TRUE(catalog.tables().empty());
    EXPECT_EQ(catalog.version(), 4U);
}

TEST(SqlCatalog, SnapshotsAreImmutable) {
    Catalog catalog;
    populate(catalog);
    const auto before = catalog.find_table("orders");
    ASSERT_TRUE(catalog.drop_table("orders").ok());
    EXPECT_EQ(before->name, "orders");  // held snapshots stay valid
    EXPECT_EQ(catalog.find_table("orders"), nullptr);
}

TEST(SqlCatalog, CreateValidatesStructure) {
    Catalog catalog;
    TableSchema schema;
    schema.name = "t";
    EXPECT_EQ(catalog.create_table(schema).error().code, SqlErrc::invalid_constraint);  // no columns

    schema.columns = {column("a", LogicalType::of(TypeId::integer)), column("a", LogicalType::of(TypeId::text))};
    EXPECT_EQ(catalog.create_table(schema).error().code, SqlErrc::duplicate_column);

    schema.columns = {column("a", LogicalType::of(TypeId::unknown))};
    EXPECT_EQ(catalog.create_table(schema).error().code, SqlErrc::invalid_type);

    schema.columns = {column("a", LogicalType::of(TypeId::integer))};
    schema.primary_key = KeySchema{std::nullopt, {0}};
    EXPECT_EQ(catalog.create_table(schema).error().code, SqlErrc::invalid_constraint);  // nullable PK column

    schema.columns[0].nullable = false;
    schema.primary_key = KeySchema{std::nullopt, {1}};
    EXPECT_EQ(catalog.create_table(schema).error().code, SqlErrc::invalid_constraint);  // out of range

    schema.primary_key = KeySchema{std::nullopt, {0}};
    schema.foreign_keys = {ForeignKeySchema{std::nullopt, {0}, 99, {0}}};
    EXPECT_EQ(catalog.create_table(schema).error().code, SqlErrc::unknown_table);

    schema.foreign_keys.clear();
    EXPECT_EQ(catalog.create_table(schema).value(), 1U);
    EXPECT_EQ(catalog.create_table(schema).error().code, SqlErrc::duplicate_table);
    EXPECT_EQ(catalog.create_table(schema, /*if_not_exists=*/true).value(), 1U);
    EXPECT_EQ(catalog.version(), 1U);
}

TEST(SqlCatalog, SecondaryIndexes) {
    Catalog catalog;
    populate(catalog);
    const std::uint64_t before = catalog.version();
    const auto snapshot = catalog.find_table("orders");
    EXPECT_EQ(catalog.create_index("orders", IndexSchema{"orders_by_user", {1, 3}, false}).value(), 2U);
    EXPECT_EQ(catalog.version(), before + 1);
    EXPECT_TRUE(snapshot->indexes.empty());  // the old snapshot is unchanged
    const auto orders = catalog.find_table("orders");
    ASSERT_NE(orders->find_index("orders_by_user"), nullptr);
    EXPECT_EQ(orders->find_index("orders_by_user")->columns, (std::vector<std::uint32_t>{1, 3}));
    EXPECT_EQ(catalog.find_index_table("orders_by_user")->name, "orders");

    // Index names are unique across the catalog.
    EXPECT_EQ(catalog.create_index("users", IndexSchema{"orders_by_user", {1}, false}).error().code,
              SqlErrc::duplicate_table);
    EXPECT_EQ(catalog.create_index("users", IndexSchema{"orders_by_user", {1}, false}, true).value(), 2U);
    EXPECT_EQ(catalog.create_index("nope", IndexSchema{"x", {0}, false}).error().code, SqlErrc::unknown_table);
    EXPECT_EQ(catalog.create_index("users", IndexSchema{"x", {99}, false}).error().code, SqlErrc::invalid_constraint);
    EXPECT_EQ(catalog.create_index("users", IndexSchema{"x", {1, 1}, false}).error().code,
              SqlErrc::invalid_constraint);
    EXPECT_EQ(catalog.create_index("users", IndexSchema{"x", {}, false}).error().code, SqlErrc::invalid_constraint);

    EXPECT_EQ(catalog.drop_index("orders_by_user").value(), 2U);
    EXPECT_EQ(catalog.find_index_table("orders_by_user"), nullptr);
    EXPECT_EQ(catalog.drop_index("orders_by_user").error().code, SqlErrc::unknown_table);
    EXPECT_EQ(catalog.drop_index("orders_by_user", /*if_exists=*/true).value(), 0U);
}

TEST(SqlCatalog, ReadsFormatVersion1) {
    // A version-1 image is a version-2 image without the per-table index list. For a single
    // table without indexes that is the u32 0 right before the checksum.
    Catalog original;
    create(original, "CREATE TABLE solo (a INT PRIMARY KEY, b TEXT DEFAULT 'x' CHECK (b <> ''))");
    std::vector<std::byte> image = original.serialize();
    ASSERT_EQ(image[8], std::byte{2});
    image.resize(image.size() - 8);  // drop the index count and the checksum
    image[8] = std::byte{1};
    const std::uint32_t crc = wire::crc32c(image);
    for (int i = 0; i < 4; ++i) {
        image.push_back(static_cast<std::byte>((crc >> (8 * i)) & 0xFFU));
    }
    Catalog loaded;
    SqlResult<std::size_t> count = loaded.deserialize(image);
    ASSERT_TRUE(count.ok()) << count.error().message;
    EXPECT_EQ(*loaded.find_table("solo"), *original.find_table("solo"));

    image[8] = std::byte{3};  // unknown future format
    EXPECT_EQ(loaded.deserialize(image).error().code, SqlErrc::catalog_corrupt);
}

TEST(SqlCatalog, SerializeRoundTrip) {
    Catalog catalog;
    populate(catalog);
    ASSERT_TRUE(catalog.drop_table("orders").ok());
    create(catalog, "CREATE TABLE \"Mixed Case\" (\"Key\" CHAR(3) DEFAULT 'a''b', v VARCHAR, b BLOB, "
                    "d DATE DEFAULT '2024-02-29', r REAL, f DOUBLE PRECISION, z BOOLEAN DEFAULT TRUE)");
    ASSERT_TRUE(catalog.create_index("Mixed Case", IndexSchema{"mixed_idx", {1, 0}, true}).ok());
    ASSERT_TRUE(catalog.create_index("users", IndexSchema{"users_name", {1}, false}).ok());
    const std::vector<std::byte> bytes = catalog.serialize();

    Catalog loaded;
    SqlResult<std::size_t> count = loaded.deserialize(bytes);
    ASSERT_TRUE(count.ok()) << count.error().message;
    EXPECT_EQ(count.value(), 2U);
    ASSERT_EQ(loaded.tables().size(), catalog.tables().size());
    for (std::size_t i = 0; i < catalog.tables().size(); ++i) {
        EXPECT_EQ(*loaded.tables()[i], *catalog.tables()[i]) << catalog.tables()[i]->name;
    }
    EXPECT_GT(loaded.version(), catalog.version());
    // Ids continue where the original left off (orders' id 2 is not reused).
    create(loaded, "CREATE TABLE later (x INT)");
    EXPECT_EQ(loaded.find_table("later")->id, 4U);
    // Serialisation is deterministic.
    EXPECT_EQ(catalog.serialize(), bytes);
}

TEST(SqlCatalog, DeserializeRejectsCorruption) {
    Catalog catalog;
    populate(catalog);
    const std::vector<std::byte> good = catalog.serialize();

    Catalog target;
    create(target, "CREATE TABLE keep (x INT)");
    const auto check_rejected = [&](const std::vector<std::byte>& bytes) {
        SqlResult<std::size_t> result = target.deserialize(bytes);
        ASSERT_FALSE(result.ok());
        EXPECT_EQ(result.error().code, SqlErrc::catalog_corrupt);
        // A failed load leaves the catalog untouched.
        EXPECT_NE(target.find_table("keep"), nullptr);
        EXPECT_EQ(target.tables().size(), 1U);
    };
    for (std::size_t i = 0; i < good.size(); ++i) {
        std::vector<std::byte> flipped = good;
        flipped[i] ^= std::byte{0x40};
        check_rejected(flipped);
    }
    for (std::size_t size = 0; size < good.size(); size += 7) {
        check_rejected(std::vector<std::byte>(good.begin(), good.begin() + static_cast<std::ptrdiff_t>(size)));
    }
    std::vector<std::byte> longer = good;
    longer.push_back(std::byte{0});
    check_rejected(longer);
}

TEST(SqlCatalog, ConcurrentReadersAndWriters) {
    Catalog catalog;
    populate(catalog);
    std::atomic<bool> stop{false};
    std::atomic<int> reads{0};
    std::vector<std::thread> readers;
    for (int r = 0; r < 4; ++r) {
        readers.emplace_back([&] {
            while (!stop.load()) {
                const auto users = catalog.find_table("users");
                EXPECT_NE(users, nullptr);
                for (const auto& table : catalog.tables()) {
                    EXPECT_FALSE(table->columns.empty());
                }
                (void)catalog.serialize();
                reads.fetch_add(1);
            }
        });
    }
    for (int i = 0; i < 200; ++i) {
        const std::string name = "t" + std::to_string(i % 5);
        TableSchema schema;
        schema.name = name;
        schema.columns = {column("x", LogicalType::of(TypeId::integer))};
        if (catalog.find_table(name)) {
            EXPECT_TRUE(catalog.drop_table(name).ok());
        } else {
            EXPECT_TRUE(catalog.create_table(schema).ok());
        }
    }
    while (reads.load() < 20) {
        std::this_thread::yield();
    }
    stop = true;
    for (std::thread& reader : readers) {
        reader.join();
    }
    EXPECT_EQ(catalog.version(), 202U);
}

}  // namespace
}  // namespace blackbox::storage::sql
