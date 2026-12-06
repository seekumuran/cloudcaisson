#include "blackbox/storage/parquet/parquet_reader.hpp"
#include "blackbox/storage/parquet/parquet_writer.hpp"

// Internal codecs, tested directly.
#include "parquet/encoding.hpp"
#include "parquet/thrift_compact.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <random>
#include <string>
#include <vector>

namespace blackbox::storage::parquet {
namespace {

std::vector<std::byte> bytes_of(std::string_view text) {
    const auto view = std::as_bytes(std::span(text.data(), text.size()));
    return {view.begin(), view.end()};
}

// ----------------------------------------------------------------------------------------------
// RLE / bit-packing hybrid, CRC-32, Thrift compact
// ----------------------------------------------------------------------------------------------

TEST(ParquetRle, RoundTripsEveryBitWidthAndShape) {
    std::mt19937_64 rng(42);
    for (int width = 1; width <= 32; ++width) {
        const std::uint64_t limit = width == 32 ? 0xFFFF'FFFFu : (std::uint64_t{1} << width) - 1;
        for (const std::size_t n : {std::size_t{0}, std::size_t{1}, std::size_t{7}, std::size_t{8}, std::size_t{9},
                                    std::size_t{63}, std::size_t{64}, std::size_t{1000}}) {
            std::vector<std::uint32_t> values;
            while (values.size() < n) {
                const auto value = static_cast<std::uint32_t>(rng() & limit);
                // Mix literal stretches with runs of every length around the RLE threshold.
                const std::size_t run = rng() % 3 == 0 ? 1 + rng() % 20 : 1;
                for (std::size_t r = 0; r < run && values.size() < n; ++r) {
                    values.push_back(value);
                }
            }
            std::vector<std::byte> encoded;
            detail::encode_rle_hybrid(values, width, encoded);
            std::vector<std::uint32_t> decoded;
            std::size_t used = 0;
            ASSERT_TRUE(detail::decode_rle_hybrid(encoded, width, n, decoded, used)) << width << "/" << n;
            EXPECT_EQ(decoded, values) << width << "/" << n;
            EXPECT_EQ(used, encoded.size());
        }
    }
}

TEST(ParquetRle, LongRunsCompressToOneRun) {
    const std::vector<std::uint32_t> values(100'000, 5);
    std::vector<std::byte> encoded;
    detail::encode_rle_hybrid(values, 3, encoded);
    EXPECT_EQ(encoded.size(), 4u) << "3-byte ULEB header + 1 value byte";
}

TEST(ParquetRle, RejectsTruncatedAndMalformedInput) {
    std::vector<std::uint32_t> values;
    for (std::uint32_t i = 0; i < 100; ++i) {
        values.push_back(i < 50 ? i % 7 : 3);
    }
    std::vector<std::byte> encoded;
    detail::encode_rle_hybrid(values, 3, encoded);
    for (std::size_t len = 0; len < encoded.size(); ++len) {
        std::vector<std::uint32_t> out;
        std::size_t used = 0;
        EXPECT_FALSE(detail::decode_rle_hybrid(std::span(encoded).first(len), 3, values.size(), out, used)) << len;
    }
    std::vector<std::uint32_t> out;
    std::size_t used = 0;
    const std::vector<std::byte> zero_run = {std::byte{0x00}, std::byte{0x01}};
    EXPECT_FALSE(detail::decode_rle_hybrid(zero_run, 3, 4, out, used));
    const std::vector<std::byte> too_wide = {std::byte{0x08}, std::byte{0x09}};  // 4 x 9 at width 3
    EXPECT_FALSE(detail::decode_rle_hybrid(too_wide, 3, 4, out, used));
    EXPECT_FALSE(detail::decode_rle_hybrid(encoded, 33, values.size(), out, used));
}

TEST(ParquetCrc, MatchesTheIeeeCheckValue) {
    EXPECT_EQ(detail::crc32(bytes_of("123456789")), 0xCBF4'3926u);
    EXPECT_EQ(detail::crc32({}), 0u);
}

TEST(ParquetThrift, RoundTripsLongFormsAndSkipsUnknownFields) {
    std::vector<std::byte> buffer;
    detail::CompactWriter out(buffer);
    out.begin_struct();
    out.field_i32(1, -7);
    out.field_i64(40, std::int64_t{1} << 62);  // delta > 15: long-form field id
    out.field_bool(41, true);
    out.field_list(42, detail::CType::binary, 20);  // size >= 15: long-form list header
    for (int i = 0; i < 20; ++i) {
        out.list_string("s" + std::to_string(i));
    }
    out.field_struct(3);  // backwards id: long form again
    out.field_i32(1, 99);
    out.end_struct();
    out.field_string(50, "tail");
    out.end_struct();

    detail::CompactReader in(buffer);
    in.begin_struct();
    detail::CType type = detail::CType::stop;
    std::int16_t id = 0;
    std::vector<std::int16_t> seen;
    std::string tail;
    while (in.next_field(type, id)) {
        seen.push_back(id);
        if (id == 1) {
            EXPECT_EQ(in.read_i32(), -7);
        } else if (id == 40) {
            EXPECT_EQ(in.read_i64(), std::int64_t{1} << 62);
        } else if (id == 41) {
            EXPECT_TRUE(in.field_bool());
        } else if (id == 50) {
            tail = in.read_string();
        } else {
            in.skip(type);  // the list and the nested struct
        }
    }
    in.end_struct();
    EXPECT_TRUE(in.ok());
    EXPECT_EQ(in.position(), buffer.size());
    EXPECT_EQ(seen, (std::vector<std::int16_t>{1, 40, 41, 42, 3, 50}));
    EXPECT_EQ(tail, "tail");

    for (std::size_t len = 0; len < buffer.size(); ++len) {
        detail::CompactReader cut(std::span(buffer).first(len));
        cut.skip(detail::CType::structure);
        EXPECT_FALSE(cut.ok()) << len;
    }
}

// ----------------------------------------------------------------------------------------------
// Writer + reader
// ----------------------------------------------------------------------------------------------

Column column(std::string name, PhysicalType type, Repetition repetition = Repetition::required, bool utf8 = false) {
    Column out;
    out.name = std::move(name);
    out.type = type;
    out.repetition = repetition;
    out.utf8 = utf8;
    return out;
}

Schema mixed_schema() {
    return Schema{{
        {"id", PhysicalType::int64, Repetition::required, false, 1},
        {"small", PhysicalType::int32, Repetition::optional, false, 2},
        {"tag", PhysicalType::byte_array, Repetition::required, true, 3},
        {"blob", PhysicalType::byte_array, Repetition::optional, false, 4},
    }};
}

/// Deterministic rows for mixed_schema(): low-cardinality `small` and `tag`, unique `id`/`blob`.
std::vector<std::vector<OwnedValue>> mixed_rows(std::size_t count, std::uint64_t seed) {
    std::mt19937_64 rng(seed);
    static const char* const kTags[] = {"red", "green", "blue", "\xC3\xA9t\xC3\xA9"};
    std::vector<std::vector<OwnedValue>> rows;
    for (std::size_t i = 0; i < count; ++i) {
        std::vector<OwnedValue> row(4);
        row[0] = static_cast<std::int64_t>(rng());
        if (rng() % 4 != 0) {
            row[1] = static_cast<std::int32_t>(rng() % 9) - 4;
        }
        row[2] = owned_text(kTags[rng() % 4]);
        if (rng() % 3 != 0) {
            std::vector<std::byte> blob(rng() % 40);
            for (auto& b : blob) {
                b = static_cast<std::byte>(rng() & 0xFFu);
            }
            row[3] = std::move(blob);
        }
        rows.push_back(std::move(row));
    }
    return rows;
}

std::vector<Value> view_of(const std::vector<OwnedValue>& row) {
    std::vector<Value> out;
    for (const OwnedValue& cell : row) {
        std::visit(
            [&](const auto& v) {
                using T = std::decay_t<decltype(v)>;
                if constexpr (std::is_same_v<T, std::vector<std::byte>>) {
                    out.emplace_back(std::span<const std::byte>(v));
                } else {
                    out.emplace_back(v);
                }
            },
            cell);
    }
    return out;
}

std::vector<std::byte> write_file(const Schema& schema, const std::vector<std::vector<OwnedValue>>& rows,
                                  const WriterOptions& options, WriterStats* stats = nullptr) {
    MemoryByteSink sink;
    std::error_code ec;
    auto writer = ParquetWriter::open(sink, schema, options, ec);
    EXPECT_FALSE(ec) << ec.message();
    if (!writer) {
        return {};
    }
    for (const auto& row : rows) {
        const auto view = view_of(row);
        EXPECT_FALSE(writer->append_row(view));
    }
    writer->set_metadata("origin", "test");
    EXPECT_FALSE(writer->close());
    EXPECT_TRUE(sink.synced());
    if (stats != nullptr) {
        *stats = writer->stats();
    }
    return sink.bytes();
}

std::vector<std::vector<OwnedValue>> read_file(std::span<const std::byte> file, std::error_code& ec,
                                               ParquetReader** keep = nullptr) {
    static std::unique_ptr<ParquetReader> holder;
    holder = ParquetReader::open(file, ec);
    std::vector<std::vector<OwnedValue>> rows;
    if (!ec) {
        ec = holder->read_rows(rows);
    }
    if (keep != nullptr) {
        *keep = holder.get();
    }
    return rows;
}

bool owned_less(const OwnedValue& a, const OwnedValue& b) {
    if (const auto* x = std::get_if<std::vector<std::byte>>(&a)) {
        const auto& y = std::get<std::vector<std::byte>>(b);
        return std::lexicographical_compare(x->begin(), x->end(), y.begin(), y.end(), [](std::byte l, std::byte r) {
            return static_cast<std::uint8_t>(l) < static_cast<std::uint8_t>(r);
        });
    }
    return a < b;
}

TEST(Parquet, RoundTripsRowsAcrossRowGroupsAndPagesWithExactStatistics) {
    const auto rows = mixed_rows(5000, 1);
    WriterOptions options;
    options.row_group_rows = 1500;
    options.page_bytes = 2048;
    WriterStats stats;
    const auto file = write_file(mixed_schema(), rows, options, &stats);
    EXPECT_EQ(stats.rows, 5000u);
    EXPECT_EQ(stats.row_groups, 4u);
    EXPECT_EQ(stats.bytes_written, file.size());

    std::error_code ec;
    ParquetReader* reader = nullptr;
    const auto read = read_file(file, ec, &reader);
    ASSERT_FALSE(ec) << ec.message();
    EXPECT_EQ(read, rows);
    const FileMetadata& meta = reader->metadata();
    EXPECT_EQ(meta.schema, mixed_schema());
    EXPECT_EQ(meta.num_rows, 5000);
    EXPECT_EQ(meta.value("origin"), "test");
    EXPECT_EQ(meta.created_by, "blackbox");
    EXPECT_GT(reader->stats().data_pages, 4u * 4u) << "small pages split every chunk";
    EXPECT_EQ(reader->stats().checksums_verified, reader->stats().data_pages + reader->stats().dictionary_pages);

    std::size_t first = 0;
    for (const RowGroupInfo& group : meta.row_groups) {
        for (std::size_t c = 0; c < 4; ++c) {
            std::vector<OwnedValue> present;
            for (std::size_t r = first; r < first + static_cast<std::size_t>(group.num_rows); ++r) {
                if (!std::holds_alternative<std::monostate>(rows[r][c])) {
                    present.push_back(rows[r][c]);
                }
            }
            const ColumnStatistics& s = group.columns[c].statistics;
            EXPECT_EQ(s.null_count, group.num_rows - static_cast<std::int64_t>(present.size()));
            ASSERT_TRUE(s.min && s.max);
            EXPECT_EQ(*s.min, *std::min_element(present.begin(), present.end(), owned_less)) << c;
            EXPECT_EQ(*s.max, *std::max_element(present.begin(), present.end(), owned_less)) << c;
        }
        first += static_cast<std::size_t>(group.num_rows);
    }
}

TEST(Parquet, PicksDictionaryOnlyWhereItIsSmaller) {
    const auto rows = mixed_rows(3000, 2);
    WriterStats stats;
    const auto file = write_file(mixed_schema(), rows, {}, &stats);
    ASSERT_EQ(stats.chunks.size(), 1u);
    const auto& chunks = stats.chunks[0];
    EXPECT_EQ(chunks[0].encoding, Encoding::plain) << "unique ids";
    EXPECT_EQ(chunks[1].encoding, Encoding::rle_dictionary);
    EXPECT_EQ(chunks[1].dictionary_entries, 9u);
    EXPECT_EQ(chunks[2].encoding, Encoding::rle_dictionary);
    EXPECT_EQ(chunks[2].dictionary_entries, 4u);
    EXPECT_EQ(chunks[3].encoding, Encoding::plain) << "random blobs";
    EXPECT_LT(chunks[2].bytes, 3000u) << "4 tags in 3000 rows: about 2 bits per row";

    std::error_code ec;
    ParquetReader* reader = nullptr;
    read_file(file, ec, &reader);
    ASSERT_FALSE(ec);
    const auto& meta = reader->metadata().row_groups[0].columns;
    EXPECT_FALSE(meta[0].dictionary_page_offset);
    ASSERT_TRUE(meta[2].dictionary_page_offset);
    EXPECT_EQ(meta[2].statistics.distinct_count, 4);
    EXPECT_NE(std::find(meta[2].encodings.begin(), meta[2].encodings.end(), Encoding::rle_dictionary),
              meta[2].encodings.end());

    // A dictionary larger than its budget falls back to PLAIN, and the data is unchanged.
    WriterOptions tight;
    tight.max_dictionary_bytes = 16;
    WriterStats tight_stats;
    const auto plain = write_file(mixed_schema(), rows, tight, &tight_stats);
    EXPECT_EQ(tight_stats.chunks[0][2].encoding, Encoding::plain);
    EXPECT_EQ(read_file(plain, ec), rows);
    WriterOptions off;
    off.dictionary = false;
    WriterStats off_stats;
    EXPECT_EQ(read_file(write_file(mixed_schema(), rows, off, &off_stats), ec), rows);
    EXPECT_EQ(off_stats.chunks[0][1].encoding, Encoding::plain);
}

TEST(Parquet, OversizedStatisticsAreOmittedNotTruncated) {
    Schema schema{{column("b", PhysicalType::byte_array)}};
    std::vector<std::vector<OwnedValue>> rows = {{bytes_of("short")}, {std::vector<std::byte>(100, std::byte{7})}};
    WriterOptions options;
    options.max_statistics_bytes = 32;
    const auto file = write_file(schema, rows, options);
    std::error_code ec;
    ParquetReader* reader = nullptr;
    EXPECT_EQ(read_file(file, ec, &reader), rows);
    const auto& s = reader->metadata().row_groups[0].columns[0].statistics;
    EXPECT_FALSE(s.min);
    EXPECT_FALSE(s.max);
    EXPECT_EQ(s.null_count, 0);
}

TEST(Parquet, AllNullAndEmptyFilesAreValid) {
    Schema schema{{column("x", PhysicalType::int32, Repetition::optional)}};
    std::vector<std::vector<OwnedValue>> nulls(300, std::vector<OwnedValue>(1));
    std::error_code ec;
    ParquetReader* reader = nullptr;
    EXPECT_EQ(read_file(write_file(schema, nulls, {}), ec, &reader), nulls);
    EXPECT_EQ(reader->metadata().row_groups[0].columns[0].statistics.null_count, 300);
    EXPECT_FALSE(reader->metadata().row_groups[0].columns[0].statistics.min);

    const auto empty = write_file(schema, {}, {});
    EXPECT_TRUE(read_file(empty, ec, &reader).empty());
    EXPECT_FALSE(ec);
    EXPECT_EQ(reader->metadata().num_rows, 0);
    EXPECT_TRUE(reader->metadata().row_groups.empty());
}

TEST(Parquet, RejectsRowsThatDoNotMatchTheSchemaWithoutSideEffects) {
    MemoryByteSink sink;
    std::error_code ec;
    auto writer = ParquetWriter::open(sink, mixed_schema(), {}, ec);
    ASSERT_FALSE(ec);
    const std::vector<Value> good = {std::int64_t{1}, Value{}, text_value("red"), Value{}};
    ASSERT_FALSE(writer->append_row(good));
    const std::vector<std::vector<Value>> bad = {
        {std::int64_t{1}, Value{}, text_value("red")},                       // arity
        {std::int32_t{1}, Value{}, text_value("red"), Value{}},              // type
        {Value{}, Value{}, text_value("red"), Value{}},                      // null in required
        {std::int64_t{1}, std::int64_t{2}, text_value("red"), Value{}},      // int64 into int32
        {std::int64_t{1}, Value{}, std::int64_t{3}, Value{}},                // int into byte_array
    };
    for (const auto& row : bad) {
        EXPECT_EQ(writer->append_row(row), StorageErrc::schema_mismatch);
    }
    EXPECT_EQ(writer->buffered_rows(), 1u);
    ASSERT_FALSE(writer->close());
    EXPECT_EQ(writer->append_row(good), StorageErrc::closed);
    EXPECT_EQ(writer->close(), StorageErrc::closed);
    EXPECT_EQ(read_file(sink.bytes(), ec).size(), 1u);

    Column dup_id = column("b", PhysicalType::int64);
    dup_id.field_id = 2;
    for (const Schema& schema :
         {Schema{}, Schema{{column("a", PhysicalType::int32), column("a", PhysicalType::int64)}},
          Schema{{column("", PhysicalType::int32)}},
          Schema{{column("a", PhysicalType::int32, Repetition::required, true)}}, Schema{{mixed_schema().columns[1], dup_id}}}) {
        MemoryByteSink other;
        EXPECT_EQ(ParquetWriter::open(other, schema, {}, ec), nullptr);
        EXPECT_EQ(ec, StorageErrc::invalid_argument);
    }
}

class FailingSink final : public ByteSink {
public:
    std::size_t budget{0};
    std::error_code append(std::span<const std::byte>) override {
        if (budget == 0) {
            return StorageErrc::injected_io_error;
        }
        --budget;
        return {};
    }
    std::error_code sync() override { return {}; }
};

TEST(Parquet, SinkErrorsAreSticky) {
    FailingSink sink;
    sink.budget = 2;  // magic + one page
    std::error_code ec;
    WriterOptions options;
    options.row_group_rows = 10;
    auto writer = ParquetWriter::open(sink, mixed_schema(), options, ec);
    ASSERT_FALSE(ec);
    const auto rows = mixed_rows(10, 3);
    std::error_code last;
    for (const auto& row : rows) {
        last = writer->append_row(view_of(row));
    }
    EXPECT_EQ(last, StorageErrc::injected_io_error) << "the 10th row flushes the group";
    sink.budget = 1000;
    EXPECT_EQ(writer->append_row(view_of(rows[0])), StorageErrc::injected_io_error);
    EXPECT_EQ(writer->close(), StorageErrc::injected_io_error);
}

TEST(Parquet, CorruptionNeverYieldsDifferentRows) {
    const auto rows = mixed_rows(24, 4);
    WriterOptions options;
    options.row_group_rows = 10;
    options.page_bytes = 128;
    const auto file = write_file(mixed_schema(), rows, options);
    ASSERT_FALSE(file.empty());
    std::size_t detected = 0;
    for (std::size_t i = 0; i < file.size(); ++i) {
        auto bad = file;
        bad[i] ^= std::byte{0x41};
        std::error_code ec;
        const auto read = read_file(bad, ec);
        if (ec) {
            ++detected;
        } else {
            // Only bytes the reader does not depend on (statistics, metadata strings) may change
            // without an error, and then the rows must be exactly the original ones.
            ASSERT_EQ(read, rows) << "flipped byte " << i << " of " << file.size();
        }
    }
    // Page bodies are CRC-protected; the undetected rest is statistics, names and other footer
    // metadata the row decoder does not depend on (about 28% of this deliberately tiny file).
    EXPECT_GT(detected, file.size() / 2);
    for (std::size_t len = 0; len < file.size(); ++len) {
        std::error_code ec;
        read_file(std::span(file).first(len), ec);
        EXPECT_TRUE(ec) << "truncated to " << len;
    }
}

}  // namespace
}  // namespace blackbox::storage::parquet
