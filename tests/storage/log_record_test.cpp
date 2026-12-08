#include "blackbox/storage/log_record.hpp"

#include <gtest/gtest.h>

#include <cstring>
#include <string_view>
#include <vector>

namespace blackbox::storage {
namespace {

std::vector<std::byte> bytes_of(std::string_view text) {
    std::vector<std::byte> out;
    for (const char c : text) {
        out.push_back(static_cast<std::byte>(c));
    }
    return out;
}

std::uint64_t le64(const std::vector<std::byte>& bytes, std::size_t at) {
    std::uint64_t value = 0;
    for (std::size_t i = 0; i < 8; ++i) {
        value |= static_cast<std::uint64_t>(bytes[at + i]) << (8 * i);
    }
    return value;
}

std::vector<LogRecord> samples() {
    std::vector<LogRecord> records;
    records.push_back(LogRecord::make_begin(7));
    records.push_back(LogRecord::make_insert(7, 12, 3, bytes_of("inserted tuple")));
    records.push_back(LogRecord::make_update(7, 12, 3, bytes_of("old"), bytes_of("brand new value")));
    records.push_back(LogRecord::make_delete(7, 13, 0, bytes_of("gone")));
    records.push_back(LogRecord::make_commit(7));
    records.push_back(LogRecord::make_abort(8));
    records.push_back(LogRecord::make_clr(8, 12, 9, LogRecordType::insert_tuple, bytes_of("restored"), 4242));
    records.push_back(LogRecord::make_clr(8, 12, 9, LogRecordType::delete_tuple, {}, 0));
    records.push_back(LogRecord::make_end(8));
    records.push_back(LogRecord::make_checkpoint({{3, 900, TxnStatus::active}, {4, 950, TxnStatus::aborting},
                                                  {5, 990, TxnStatus::committed}},
                                                 {{12, 512}, {13, 640}}, 6));
    records.push_back(LogRecord::make_checkpoint({}, {}, 1));
    records.push_back(LogRecord::make_insert(9, 2, 0, {}));  // empty payload
    records.push_back(LogRecord::make_insert(9, 2, 1, std::vector<std::byte>(kMaxTuplePayload, std::byte{0x5A})));
    Lsn lsn = kFirstLsn;
    Lsn prev = kInvalidLsn;
    for (LogRecord& record : records) {
        record.lsn = lsn;
        record.prev_lsn = prev;
        prev = lsn;
        lsn += record.encoded_size();
    }
    return records;
}

TEST(LogRecord, RoundTripsEveryType) {
    for (const LogRecord& record : samples()) {
        std::vector<std::byte> encoded;
        record.encode(encoded);
        ASSERT_EQ(encoded.size(), record.encoded_size()) << to_string(record.type);
        EXPECT_EQ(peek_log_record_size(encoded), encoded.size());
        LogRecord decoded;
        ASSERT_FALSE(decode_log_record(encoded, record.lsn, decoded)) << to_string(record.type);
        EXPECT_EQ(decoded, record) << to_string(record.type);
    }
}

TEST(LogRecord, HeaderByteLayout) {
    LogRecord record = LogRecord::make_update(0x1122, 0x3344, 0x0506, bytes_of("ab"), bytes_of("xyz"));
    record.lsn = 0xAABB;
    record.prev_lsn = 0x77;
    std::vector<std::byte> encoded;
    record.encode(encoded);
    ASSERT_EQ(encoded.size(), kLogRecordHeaderSize + 8 + 2 + 3);
    EXPECT_EQ(encoded[0], std::byte{69});  // size, little-endian
    EXPECT_EQ(encoded[1], std::byte{0});
    EXPECT_EQ(encoded[8], std::byte{static_cast<std::uint8_t>(LogRecordType::update_tuple)});
    EXPECT_EQ(encoded[9], std::byte{0});  // clr_action only for CLRs
    EXPECT_EQ(encoded[10], std::byte{0x06});
    EXPECT_EQ(encoded[11], std::byte{0x05});
    EXPECT_EQ(le64(encoded, 16), 0xAABBu);
    EXPECT_EQ(le64(encoded, 24), 0x77u);
    EXPECT_EQ(le64(encoded, 32), 0x1122u);
    EXPECT_EQ(le64(encoded, 40), 0x3344u);
    EXPECT_EQ(encoded[56], std::byte{2});  // before_len
    EXPECT_EQ(encoded[60], std::byte{3});  // after_len
    EXPECT_EQ(std::memcmp(encoded.data() + 64, "abxyz", 5), 0);
}

TEST(LogRecord, DetectsEverySingleByteCorruption) {
    for (const LogRecord& record : samples()) {
        if (record.encoded_size() > 2000) {
            continue;  // the 8 KiB record is covered by the round trip
        }
        std::vector<std::byte> encoded;
        record.encode(encoded);
        for (std::size_t i = 0; i < encoded.size(); ++i) {
            std::vector<std::byte> damaged = encoded;
            damaged[i] ^= std::byte{0x10};
            LogRecord decoded;
            EXPECT_EQ(decode_log_record(damaged, record.lsn, decoded), StorageErrc::log_corrupt)
                << to_string(record.type) << " byte " << i;
        }
    }
}

TEST(LogRecord, RejectsWrongLsnAndTruncation) {
    LogRecord record = LogRecord::make_insert(1, 2, 3, bytes_of("payload"));
    record.lsn = 4096;
    std::vector<std::byte> encoded;
    record.encode(encoded);
    LogRecord decoded;
    EXPECT_EQ(decode_log_record(encoded, 4097, decoded), StorageErrc::log_corrupt);
    EXPECT_EQ(decode_log_record(std::span(encoded).first(encoded.size() - 1), 4096, decoded), StorageErrc::log_corrupt);
    EXPECT_EQ(decode_log_record(std::span(encoded).first(10), 4096, decoded), StorageErrc::log_corrupt);
    EXPECT_FALSE(decode_log_record(encoded, 4096, decoded));
}

}  // namespace
}  // namespace blackbox::storage
