#include "blackbox/storage/sql/types.hpp"

#include <gtest/gtest.h>

#include <limits>
#include <string>

namespace blackbox::storage::sql {
namespace {

const LogicalType kSmall = LogicalType::of(TypeId::smallint);
const LogicalType kInt = LogicalType::of(TypeId::integer);
const LogicalType kBig = LogicalType::of(TypeId::bigint);
const LogicalType kReal = LogicalType::of(TypeId::real);
const LogicalType kDouble = LogicalType::of(TypeId::double_);
const LogicalType kText = LogicalType::of(TypeId::text);
const LogicalType kBool = LogicalType::of(TypeId::boolean);
const LogicalType kDate = LogicalType::of(TypeId::date);
const LogicalType kTimestamp = LogicalType::of(TypeId::timestamp);
const LogicalType kBlob = LogicalType::of(TypeId::blob);

Value cast_ok(const Value& value, const LogicalType& from, const LogicalType& to, CastMode mode = CastMode::assignment) {
    SqlResult<Value> result = cast_value(value, from, to, mode);
    EXPECT_TRUE(result.ok()) << (result.ok() ? "" : result.error().message);
    return result.ok() ? result.value() : Value{};
}

SqlErrc cast_error(const Value& value, const LogicalType& from, const LogicalType& to,
                   CastMode mode = CastMode::assignment) {
    SqlResult<Value> result = cast_value(value, from, to, mode);
    EXPECT_FALSE(result.ok()) << "expected failure converting " << format_value(value) << " to " << to_string(to);
    return result.ok() ? SqlErrc{} : result.error().code;
}

DataType data_type(TypeName name, std::optional<std::uint32_t> length = std::nullopt,
                   std::optional<std::uint32_t> scale = std::nullopt) {
    return DataType{name, length, scale};
}

TEST(SqlTypes, FromDeclaredTypes) {
    EXPECT_EQ(logical_type_from(data_type(TypeName::integer)).value(), kInt);
    EXPECT_EQ(logical_type_from(data_type(TypeName::decimal)).value(), LogicalType::decimal(18, 0));
    EXPECT_EQ(logical_type_from(data_type(TypeName::decimal, 10, 2)).value(), LogicalType::decimal(10, 2));
    EXPECT_EQ(logical_type_from(data_type(TypeName::char_)).value(), LogicalType::char_(1));
    EXPECT_EQ(logical_type_from(data_type(TypeName::varchar)).value(), LogicalType::varchar(0));
    EXPECT_EQ(logical_type_from(data_type(TypeName::decimal, 19)).error().code, SqlErrc::invalid_type);
    EXPECT_EQ(logical_type_from(data_type(TypeName::varchar, kMaxStringLength + 1)).error().code,
              SqlErrc::invalid_type);
    EXPECT_EQ(to_string(LogicalType::decimal(10, 2)), "DECIMAL(10,2)");
    EXPECT_EQ(to_string(LogicalType::varchar(0)), "VARCHAR");
    EXPECT_EQ(to_string(LogicalType::varchar(7)), "VARCHAR(7)");
    EXPECT_EQ(to_string(kDouble), "DOUBLE PRECISION");
}

TEST(SqlTypes, CommonType) {
    EXPECT_EQ(common_type(kSmall, kInt), kInt);
    EXPECT_EQ(common_type(kBig, kInt), kBig);
    EXPECT_EQ(common_type(kInt, LogicalType::decimal(5, 2)), LogicalType::decimal(12, 2));
    EXPECT_EQ(common_type(LogicalType::decimal(5, 1), LogicalType::decimal(4, 3)), LogicalType::decimal(7, 3));
    EXPECT_EQ(common_type(kBig, LogicalType::decimal(10, 4)), LogicalType::decimal(18, 4));  // capped
    EXPECT_EQ(common_type(kReal, kSmall), kReal);
    EXPECT_EQ(common_type(kReal, kInt), kDouble);
    EXPECT_EQ(common_type(kDouble, LogicalType::decimal(3, 1)), kDouble);
    EXPECT_EQ(common_type(LogicalType::varchar(3), LogicalType::char_(9)), kText);
    EXPECT_EQ(common_type(kDate, kTimestamp), kTimestamp);
    EXPECT_EQ(common_type(LogicalType::of(TypeId::null_), kDate), kDate);
    EXPECT_EQ(common_type(LogicalType::of(TypeId::unknown), kBool), kBool);
    EXPECT_FALSE(common_type(kInt, kText).has_value());
    EXPECT_FALSE(common_type(kBool, kInt).has_value());
    EXPECT_FALSE(common_type(kBlob, kText).has_value());
}

TEST(SqlTypes, CastRules) {
    EXPECT_TRUE(can_cast(kInt, kBig, CastMode::implicit));
    EXPECT_FALSE(can_cast(kBig, kInt, CastMode::implicit));
    EXPECT_TRUE(can_cast(kBig, kInt, CastMode::assignment));
    EXPECT_TRUE(can_cast(kDate, kTimestamp, CastMode::implicit));
    EXPECT_FALSE(can_cast(kTimestamp, kDate, CastMode::implicit));
    EXPECT_TRUE(can_cast(kTimestamp, kDate, CastMode::assignment));
    EXPECT_FALSE(can_cast(kText, kInt, CastMode::assignment));
    EXPECT_TRUE(can_cast(kText, kInt, CastMode::explicit_));
    EXPECT_TRUE(can_cast(kInt, kText, CastMode::explicit_));
    EXPECT_TRUE(can_cast(kBool, kInt, CastMode::explicit_));
    EXPECT_FALSE(can_cast(kBool, kDouble, CastMode::explicit_));
    EXPECT_FALSE(can_cast(kBlob, kText, CastMode::explicit_));
    EXPECT_FALSE(can_cast(kText, kBlob, CastMode::explicit_));
    EXPECT_TRUE(can_cast(LogicalType::of(TypeId::null_), kBlob, CastMode::implicit));
}

TEST(SqlTypes, IntegerConversions) {
    EXPECT_EQ(cast_ok(Value{std::int64_t{32767}}, kInt, kSmall), Value{std::int64_t{32767}});
    EXPECT_EQ(cast_error(Value{std::int64_t{32768}}, kInt, kSmall), SqlErrc::invalid_value);
    EXPECT_EQ(cast_error(Value{std::int64_t{-2147483649LL}}, kBig, kInt), SqlErrc::invalid_value);
    EXPECT_EQ(cast_ok(Value{2.5}, kDouble, kInt), Value{std::int64_t{3}});     // half away from zero
    EXPECT_EQ(cast_ok(Value{-2.5}, kDouble, kInt), Value{std::int64_t{-3}});
    EXPECT_EQ(cast_error(Value{1e300}, kDouble, kBig), SqlErrc::invalid_value);
    EXPECT_EQ(cast_ok(Value{Decimal{-1250, 2}}, LogicalType::decimal(5, 2), kInt), Value{std::int64_t{-13}});
    EXPECT_EQ(cast_ok(Value{std::string(" -42 ")}, kText, kInt, CastMode::explicit_), Value{std::int64_t{-42}});
    EXPECT_EQ(cast_error(Value{std::string("4x")}, kText, kInt, CastMode::explicit_), SqlErrc::invalid_value);
    EXPECT_EQ(cast_ok(Value{true}, kBool, kInt, CastMode::explicit_), Value{std::int64_t{1}});
    EXPECT_EQ(cast_error(Value{std::string("1")}, kText, kInt), SqlErrc::type_mismatch);  // needs explicit
}

TEST(SqlTypes, DecimalConversions) {
    const LogicalType d52 = LogicalType::decimal(5, 2);
    EXPECT_EQ(cast_ok(Value{std::int64_t{123}}, kInt, d52), Value{(Decimal{12300, 2})});
    EXPECT_EQ(cast_error(Value{std::int64_t{1000}}, kInt, d52), SqlErrc::invalid_value);  // 1000.00 needs 6 digits
    EXPECT_EQ(cast_ok(Value{1.005}, kDouble, d52), Value{(Decimal{100, 2})});            // binary 1.005 < 1.005
    EXPECT_EQ(cast_ok(Value{Decimal{12345, 3}}, LogicalType::decimal(5, 3), d52), Value{(Decimal{1235, 2})});
    EXPECT_EQ(cast_ok(Value{std::string("-1.235")}, kText, d52, CastMode::explicit_), Value{(Decimal{-124, 2})});
    EXPECT_EQ(cast_ok(Value{std::string("7")}, kText, d52, CastMode::explicit_), Value{(Decimal{700, 2})});
    EXPECT_EQ(cast_error(Value{std::string("1.2.3")}, kText, d52, CastMode::explicit_), SqlErrc::invalid_value);
    EXPECT_EQ(cast_ok(Value{Decimal{-5, 2}}, d52, kDouble), Value{-0.05});
    EXPECT_EQ(format_decimal(Decimal{-5, 2}), "-0.05");
    EXPECT_EQ(format_decimal(Decimal{12300, 2}), "123.00");
    EXPECT_EQ(format_decimal(Decimal{std::numeric_limits<std::int64_t>::min(), 0}), "-9223372036854775808");
}

TEST(SqlTypes, FloatingConversions) {
    EXPECT_EQ(cast_ok(Value{0.1}, kDouble, kReal), Value{static_cast<double>(0.1F)});
    EXPECT_EQ(cast_error(Value{1e300}, kDouble, kReal), SqlErrc::invalid_value);
    EXPECT_EQ(cast_ok(Value{std::string("1e3")}, kText, kDouble, CastMode::explicit_), Value{1000.0});
    EXPECT_EQ(cast_error(Value{std::string("inf")}, kText, kDouble, CastMode::explicit_), SqlErrc::invalid_value);
}

TEST(SqlTypes, StringConversions) {
    const LogicalType v3 = LogicalType::varchar(3);
    EXPECT_EQ(cast_ok(Value{std::string("abc")}, kText, v3), Value{std::string("abc")});
    EXPECT_EQ(cast_error(Value{std::string("abcd")}, kText, v3), SqlErrc::invalid_value);
    EXPECT_EQ(cast_ok(Value{std::string("abc   ")}, kText, v3), Value{std::string("abc")});  // trailing spaces
    EXPECT_EQ(cast_ok(Value{std::string("abcd")}, kText, v3, CastMode::explicit_), Value{std::string("abc")});
    // Lengths count code points, not bytes: three 2-byte characters fit VARCHAR(3).
    EXPECT_EQ(cast_ok(Value{std::string("\xC3\xA9\xC3\xA9\xC3\xA9")}, kText, v3),
              Value{std::string("\xC3\xA9\xC3\xA9\xC3\xA9")});
    EXPECT_EQ(cast_ok(Value{std::string("\xC3\xA9\xC3\xA9\xC3\xA9\xC3\xA9")}, kText, v3, CastMode::explicit_),
              Value{std::string("\xC3\xA9\xC3\xA9\xC3\xA9")});
    EXPECT_EQ(cast_ok(Value{std::int64_t{-7}}, kInt, kText, CastMode::explicit_), Value{std::string("-7")});
    EXPECT_EQ(cast_ok(Value{Decimal{5, 1}}, LogicalType::decimal(2, 1), kText, CastMode::explicit_),
              Value{std::string("0.5")});
    EXPECT_EQ(cast_ok(Value{false}, kBool, kText, CastMode::explicit_), Value{std::string("false")});
    EXPECT_EQ(cast_ok(Value{std::string("Yes")}, kText, kBool, CastMode::explicit_), Value{true});
    EXPECT_EQ(cast_error(Value{std::string("maybe")}, kText, kBool, CastMode::explicit_), SqlErrc::invalid_value);
}

TEST(SqlTypes, Temporal) {
    EXPECT_EQ(parse_date("1970-01-01")->days, 0);
    EXPECT_EQ(parse_date("2000-03-01")->days, 11017);
    EXPECT_EQ(parse_date("1969-12-31")->days, -1);
    EXPECT_TRUE(parse_date("2024-02-29").has_value());
    EXPECT_FALSE(parse_date("2023-02-29").has_value());
    EXPECT_FALSE(parse_date("1900-02-29").has_value());
    EXPECT_FALSE(parse_date("2024-13-01").has_value());
    EXPECT_FALSE(parse_date("0000-01-01").has_value());
    EXPECT_FALSE(parse_date("2024-1-01").has_value());
    EXPECT_EQ(format_date(Date{-719162}), "0001-01-01");
    EXPECT_EQ(format_date(*parse_date("9999-12-31")), "9999-12-31");
    // Every supported date (0001-01-01 .. 9999-12-31) round-trips through its text form.
    for (std::int32_t days = -719162; days <= 2932896; days += 97) {
        const auto parsed = parse_date(format_date(Date{days}));
        ASSERT_TRUE(parsed.has_value()) << format_date(Date{days});
        ASSERT_EQ(parsed->days, days);
    }

    EXPECT_EQ(parse_timestamp("1970-01-01")->micros, 0);
    EXPECT_EQ(parse_timestamp("1970-01-01 00:00:01.5")->micros, 1'500'000);
    EXPECT_EQ(parse_timestamp("1969-12-31T23:59")->micros, -60'000'000);
    EXPECT_FALSE(parse_timestamp("1970-01-01 24:00").has_value());
    EXPECT_FALSE(parse_timestamp("1970-01-01 10:00:00.1234567").has_value());
    EXPECT_FALSE(parse_timestamp("1970-01-01 10:00:").has_value());
    EXPECT_EQ(format_timestamp(Timestamp{-1}), "1969-12-31 23:59:59.999999");
    EXPECT_EQ(format_timestamp(*parse_timestamp("2024-06-30 08:05:09")), "2024-06-30 08:05:09");

    EXPECT_EQ(cast_ok(Value{std::string("2024-01-31")}, kText, kDate, CastMode::explicit_),
              Value{*parse_date("2024-01-31")});
    EXPECT_EQ(cast_error(Value{std::string("2024-01-32")}, kText, kDate, CastMode::explicit_), SqlErrc::invalid_value);
    EXPECT_EQ(cast_ok(Value{Date{1}}, kDate, kTimestamp), Value{Timestamp{86'400'000'000LL}});
    EXPECT_EQ(cast_ok(Value{Timestamp{-1}}, kTimestamp, kDate), Value{Date{-1}});
    EXPECT_EQ(cast_ok(Value{Date{0}}, kDate, kText, CastMode::explicit_), Value{std::string("1970-01-01")});
}

TEST(SqlTypes, NullAndFormatting) {
    EXPECT_EQ(cast_ok(Value{NullValue{}}, LogicalType::of(TypeId::null_), kSmall), Value{NullValue{}});
    EXPECT_EQ(format_value(Value{NullValue{}}), "NULL");
    EXPECT_EQ(format_value(Value{std::string("it's")}), "'it''s'");
    EXPECT_EQ(format_value(Value{std::vector<std::uint8_t>{0xAB, 0x01}}), "X'AB01'");
    EXPECT_EQ(format_value(Value{2.0}), "2.0");
    EXPECT_EQ(format_value(Value{Date{0}}), "DATE '1970-01-01'");
    EXPECT_EQ(format_value(Value{Timestamp{0}}), "TIMESTAMP '1970-01-01 00:00:00'");
    EXPECT_EQ(utf8_length("a\xC3\xA9\xE2\x82\xAC"), 3U);
}

}  // namespace
}  // namespace blackbox::storage::sql
