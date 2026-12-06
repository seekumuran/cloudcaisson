// bb-adapters value types: exact decimals and money, ISO codes, calendar dates, timestamps,
// email addresses, units and tagged ids.

#include "blackbox/adapters/types.hpp"

#include <gtest/gtest.h>

#include <limits>
#include <random>
#include <type_traits>

namespace blackbox::adapters {
namespace {

Decimal dec(std::string_view s) {
    const std::optional<Decimal> d = Decimal::parse(s);
    EXPECT_TRUE(d.has_value()) << s;
    return d.value_or(Decimal{});
}

TEST(DecimalTest, ParsesExactlyAndRejectsMalformedText) {
    EXPECT_EQ(dec("150.00").units(), 15000);
    EXPECT_EQ(dec("150.00").scale(), 2);
    EXPECT_EQ(dec("-0.5").to_string(), "-0.5");
    EXPECT_EQ(dec("+7").to_string(), "7");
    EXPECT_EQ(dec("0.000").to_string(), "0.000");
    EXPECT_EQ(dec("9223372036854775807").units(), std::numeric_limits<std::int64_t>::max());
    for (const char* bad : {"", "-", ".", "1.", ".5", "1.2.3", "1e5", "1,5", " 1", "1 ", "--1", "9223372036854775808",
                            "0.0000000000000000001"}) {
        EXPECT_FALSE(Decimal::parse(bad).has_value()) << bad;
    }
}

TEST(DecimalTest, ValueEqualityOrderingAndArithmetic) {
    EXPECT_EQ(dec("1.50"), dec("1.5"));
    EXPECT_LT(dec("1.49"), dec("1.5"));
    EXPECT_GT(dec("-1"), dec("-1.01"));
    EXPECT_EQ(dec("1.500").normalized().to_string(), "1.5");
    EXPECT_EQ(dec("2.5").plus(dec("0.25"))->to_string(), "2.75");
    EXPECT_EQ(dec("50.00").times(dec("3"))->to_string(), "150");
    EXPECT_EQ(dec("0.1").times(dec("0.1"))->to_string(), "0.01");
    EXPECT_EQ(dec("1.25").rescaled(4)->to_string(), "1.2500");
    EXPECT_FALSE(dec("1.25").rescaled(1).has_value());  // would round
    EXPECT_FALSE(dec("9223372036854775807").plus(dec("1")).has_value());
    EXPECT_FALSE(dec("9223372036854775807").times(dec("2")).has_value());
    // Comparison across scales that overflow when aligned.
    EXPECT_GT(dec("9223372036854775807"), dec("0.000000000000000001"));
    EXPECT_LT(dec("-9223372036854775807"), dec("-0.000000000000000001"));
}

TEST(DecimalTest, FromDoubleRecoversTheIntendedDecimalOrRefuses) {
    EXPECT_EQ(Decimal::from_double(0.1, 2)->to_string(), "0.1");
    EXPECT_EQ(Decimal::from_double(150.0, 2)->to_string(), "150");
    EXPECT_EQ(Decimal::from_double(1234.56, 2)->to_string(), "1234.56");
    EXPECT_EQ(Decimal::from_double(-0.07, 2)->to_string(), "-0.07");
    EXPECT_FALSE(Decimal::from_double(0.125, 2).has_value());  // needs 3 digits
    // Large amounts keep their cents: no tolerance may absorb them.
    EXPECT_EQ(Decimal::from_double(12345678901.23, 2)->to_string(), "12345678901.23");
    EXPECT_EQ(Decimal::from_double(99999999999.99, 2)->to_string(), "99999999999.99");
    EXPECT_FALSE(Decimal::from_double(12345678901.23, 1).has_value());
    EXPECT_FALSE(Decimal::from_double(std::numeric_limits<double>::infinity(), 2).has_value());
    EXPECT_FALSE(Decimal::from_double(1e300, 2).has_value());
    std::mt19937_64 rng(3);
    for (int i = 0; i < 2'000; ++i) {
        const auto cents = static_cast<std::int64_t>(rng() % 100'000'000) - 50'000'000;
        const double d = static_cast<double>(cents) / 100.0;
        EXPECT_EQ(Decimal::from_double(d, 2), Decimal::of(cents, 2)) << d;
    }
}

TEST(MoneyTest, UsesTheCurrencysMinorUnitsExactly) {
    const CurrencyCode usd = *CurrencyCode::parse("USD");
    const CurrencyCode jpy = *CurrencyCode::parse("JPY");
    const CurrencyCode bhd = *CurrencyCode::parse("BHD");
    EXPECT_EQ(usd.minor_units(), 2);
    EXPECT_EQ(jpy.minor_units(), 0);
    EXPECT_EQ(bhd.minor_units(), 3);
    EXPECT_EQ(Money::of(dec("12.5"), usd)->minor_units(), 1250);
    EXPECT_EQ(Money::of(dec("12.5"), usd)->to_string(), "12.50 USD");
    EXPECT_FALSE(Money::of(dec("0.005"), usd).has_value());
    EXPECT_FALSE(Money::of(dec("1.5"), jpy).has_value());
    EXPECT_EQ(Money::of(dec("1.234"), bhd)->to_string(), "1.234 BHD");
    EXPECT_EQ(Money::of(dec("1"), usd)->plus(*Money::of(dec("2.25"), usd))->to_string(), "3.25 USD");
    EXPECT_FALSE(Money::of(dec("1"), usd)->plus(*Money::of(dec("1"), jpy)).has_value());
    for (const char* bad : {"usd", "US", "USDD", "XXX", "ABC", ""}) {
        EXPECT_FALSE(CurrencyCode::parse(bad).has_value()) << bad;
    }
    EXPECT_TRUE(CurrencyCode{}.is_none());
}

TEST(CountryCodeTest, AcceptsExactlyTheAssignedCodes) {
    EXPECT_EQ(CountryCode::assigned_count(), 249u);
    EXPECT_EQ(CountryCode::parse("de")->code(), "DE");
    for (const char* ok : {"US", "GB", "JP", "SS", "AX", "BQ", "CW", "SX", "TL", "ZW"}) {
        EXPECT_TRUE(CountryCode::parse(ok).has_value()) << ok;
    }
    // UK and EU are reserved, XK (Kosovo) and ZZ user-assigned: none is an assigned code.
    for (const char* bad : {"UK", "EU", "XK", "ZZ", "AA", "D", "DEU", "1A", ""}) {
        EXPECT_FALSE(CountryCode::parse(bad).has_value()) << bad;
    }
}

TEST(DateTest, ValidatesTheCalendarAndRoundTripsFormats) {
    EXPECT_TRUE(Date::make(2024, 2, 29).has_value());
    EXPECT_FALSE(Date::make(2023, 2, 29).has_value());
    EXPECT_FALSE(Date::make(1900, 2, 29).has_value());
    EXPECT_TRUE(Date::make(2000, 2, 29).has_value());
    EXPECT_FALSE(Date::make(2024, 13, 1).has_value());
    EXPECT_FALSE(Date::make(2024, 4, 31).has_value());
    EXPECT_EQ(Date::parse_compact("20240301")->iso(), "2024-03-01");
    EXPECT_EQ(Date::parse_separated("2024/03/01", '/')->compact(), "20240301");
    EXPECT_FALSE(Date::parse_iso("2024-3-01").has_value());
    EXPECT_FALSE(Date::parse_iso("2024-03-01T").has_value());
    EXPECT_FALSE(Date::parse_compact("2024030").has_value());
    EXPECT_EQ(Date{}.iso(), "1970-01-01");
    for (std::int64_t days : {-719'468LL, -1LL, 0LL, 19'723LL, 2'932'896LL}) {
        EXPECT_EQ(Date::from_days(days).days_since_epoch(), days);
    }
}

TEST(TimestampTest, ParsesOffsetsAndRefusesLocalTimes) {
    const Timestamp z = *Timestamp::parse_iso8601("2024-01-02T03:04:05Z");
    EXPECT_EQ(z.unix_ms(), 1'704'164'645'000);
    EXPECT_EQ(Timestamp::parse_iso8601("2024-01-02T04:04:05+01:00")->unix_ms(), z.unix_ms());
    EXPECT_EQ(Timestamp::parse_iso8601("2024-01-01T22:04:05.000-0500")->unix_ms(), z.unix_ms());  // Salesforce
    EXPECT_EQ(Timestamp::parse_iso8601("2024-01-02T03:04:05.1234567Z")->unix_ms(), z.unix_ms() + 123);
    EXPECT_EQ(z.iso(), "2024-01-02T03:04:05.000Z");
    EXPECT_EQ(Timestamp::from_unix_ms(-1).iso(), "1969-12-31T23:59:59.999Z");
    for (const char* bad : {"2024-01-02T03:04:05", "2024-01-02 03:04:05Z", "2024-01-02T24:00:00Z",
                            "2024-01-02T03:04:05+1", "2024-02-30T00:00:00Z", "2024-01-02T03:04:05.Z"}) {
        EXPECT_FALSE(Timestamp::parse_iso8601(bad).has_value()) << bad;
    }
    EXPECT_EQ(Timestamp::parse_odata_v2("/Date(1704164645000)/")->unix_ms(), z.unix_ms());
    EXPECT_EQ(Timestamp::parse_odata_v2("/Date(1704164645000+0060)/")->unix_ms(), z.unix_ms());
    EXPECT_EQ(Timestamp::parse_odata_v2("/Date(-86400000)/")->utc_date().iso(), "1969-12-31");
    EXPECT_FALSE(Timestamp::parse_odata_v2("/Date(abc)/").has_value());
    EXPECT_FALSE(Timestamp::parse_odata_v2("Date(1)").has_value());
}

TEST(EmailAddressTest, AcceptsAddressesAndLowercasesTheDomain) {
    EXPECT_EQ(EmailAddress::parse("Ap.Team+1@ACME.Example.COM")->value(), "Ap.Team+1@acme.example.com");
    for (const char* bad : {"plain", "a@b", "@acme.com", "a@@acme.com", "a@acme..com", ".a@acme.com", "a.@acme.com",
                            "a..b@acme.com", "a b@acme.com", "a@-acme.com", "a@acme-.com", "a@acme_x.com"}) {
        EXPECT_FALSE(EmailAddress::parse(bad).has_value()) << bad;
    }
}

TEST(UnitAndIdTest, Rec20CodesAndTaggedIds) {
    for (std::uint8_t u = 0; u <= kMaxUnitOfMeasure; ++u) {
        const auto unit = static_cast<UnitOfMeasure>(u);
        EXPECT_EQ(unit_from_rec20(rec20_code(unit)), unit);
    }
    EXPECT_FALSE(unit_from_rec20("PCE").has_value());
    EXPECT_TRUE(CustomerId::make("cus_123").has_value());
    EXPECT_FALSE(CustomerId::make("").has_value());
    EXPECT_FALSE(CustomerId::make("has space").has_value());
    EXPECT_FALSE(CustomerId::make(std::string(129, 'x')).has_value());
    static_assert(!std::is_convertible_v<CustomerId, SalesOrderId>);
}

}  // namespace
}  // namespace blackbox::adapters
