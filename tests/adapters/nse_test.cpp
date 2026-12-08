// NSE bhavcopy parsing, loading and governed questions, on synthetic fixtures only
// (tests/adapters/fixtures/nse/README.md).

#include "blackbox/adapters/nse.hpp"
#include "blackbox/adapters/nse_platform.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace blackbox::adapters::nse {
namespace {

const std::filesystem::path kFixtures = std::filesystem::path(BLACKBOX_NSE_FIXTURES);
const std::string kUdiffName = "BhavCopy_NSE_CM_0_0_0_20250102_F_0000.csv";
const std::string kLegacyName = "cm03JAN2025bhav.csv";
const std::string kSecret(64, 'a');

std::string read(const std::filesystem::path& path) {
    std::ifstream in(path, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
}

void write(const std::filesystem::path& path, std::string_view text) {
    std::ofstream out(path, std::ios::binary);
    out << text;
}

SectorMap sectors() {
    Issues issues;
    SectorMap map = parse_constituents(read(kFixtures / "constituents.csv"), "constituents.csv", issues);
    EXPECT_TRUE(issues.empty());
    return map;
}

const EquityBar* find(const Bhavcopy& b, std::string_view symbol) {
    const auto it = std::find_if(b.rows.begin(), b.rows.end(), [&](const EquityBar& r) { return r.symbol == symbol; });
    return it == b.rows.end() ? nullptr : &*it;
}

bool has_issue(const Issues& issues, std::string_view code, std::string_view path_suffix) {
    return std::any_of(issues.begin(), issues.end(), [&](const Issue& i) {
        return i.code == code && i.path.ends_with(path_suffix);
    });
}

// --- parsing --------------------------------------------------------------------------------

TEST(NseBhavcopy, ParsesTheUdiffLayoutExactly) {
    const Bhavcopy b = parse_bhavcopy(read(kFixtures / kUdiffName), kUdiffName, sectors());
    ASSERT_EQ(b.layout, Layout::udiff);
    ASSERT_TRUE(b.trade_date);
    EXPECT_EQ(b.trade_date->iso(), "2025-01-02");
    EXPECT_TRUE(b.issues.empty()) << to_string(b.issues.front());
    ASSERT_EQ(b.rows.size(), 6u);
    const EquityBar* alpha = find(b, "ALPHA");
    ASSERT_NE(alpha, nullptr);
    EXPECT_EQ(alpha->series, "EQ");
    EXPECT_EQ(alpha->isin, "INE000A01011");
    EXPECT_EQ(alpha->sector, "Capital Goods");
    EXPECT_EQ(alpha->high.amount().to_string(), "110.50");
    EXPECT_EQ(alpha->high.minor_units(), 11050);  // paise, never floating point
    EXPECT_EQ(alpha->high.currency().code(), "INR");
    EXPECT_EQ(alpha->volume, 15'000'000);
    EXPECT_EQ(alpha->traded_value.minor_units(), 160'000'000'000);
    EXPECT_EQ(alpha->trades, 52'000);
    EXPECT_EQ(find(b, "DELTA")->sector, kUnclassified);  // not in the constituents list
    EXPECT_TRUE(std::is_sorted(b.rows.begin(), b.rows.end(),
                               [](const EquityBar& x, const EquityBar& y) { return x.symbol < y.symbol; }));
}

TEST(NseBhavcopy, ParsesTheLegacyLayoutAndItsDates) {
    const Bhavcopy b = parse_bhavcopy(read(kFixtures / kLegacyName), kLegacyName, sectors());
    ASSERT_EQ(b.layout, Layout::legacy);
    ASSERT_TRUE(b.trade_date);
    EXPECT_EQ(b.trade_date->iso(), "2025-01-03");
    EXPECT_TRUE(b.issues.empty());
    ASSERT_EQ(b.rows.size(), 6u);
    EXPECT_EQ(find(b, "CHARLIE")->close.amount().to_string(), "35.40");
    EXPECT_EQ(find(b, "CHARLIE")->sector, "Power");
}

TEST(NseBhavcopy, ReadsColumnsByNameNotPosition) {
    // Reverse every column of the legacy file: the same rows must come out.
    const std::string original = read(kFixtures / kLegacyName);
    std::string reversed;
    std::size_t start = 0;
    while (start < original.size()) {
        const std::size_t end = original.find('\n', start);
        std::string line = original.substr(start, end - start);
        start = end == std::string::npos ? original.size() : end + 1;
        std::vector<std::string> cells;
        std::size_t c = 0;
        while (true) {
            const std::size_t comma = line.find(',', c);
            cells.push_back(line.substr(c, comma - c));
            if (comma == std::string::npos) {
                break;
            }
            c = comma + 1;
        }
        std::reverse(cells.begin(), cells.end());
        for (std::size_t i = 0; i < cells.size(); ++i) {
            reversed += (i ? "," : "") + cells[i];
        }
        reversed += '\n';
    }
    const Bhavcopy a = parse_bhavcopy(original, "a", sectors());
    const Bhavcopy b = parse_bhavcopy(reversed, "b", sectors());
    EXPECT_TRUE(b.issues.empty());
    EXPECT_EQ(a.rows, b.rows);
}

TEST(NseBhavcopy, RejectsAnUnknownLayoutNamingTheMissingColumns) {
    const Bhavcopy b = parse_bhavcopy("TradDt,TckrSymb,SctySrs\n2025-01-02,ALPHA,EQ\n", "odd.csv", {});
    EXPECT_FALSE(b.layout);
    EXPECT_TRUE(b.rows.empty());
    ASSERT_EQ(b.issues.size(), 1u);
    EXPECT_EQ(b.issues[0].code, "unknown_layout");
    EXPECT_NE(b.issues[0].message.find("UDiFF"), std::string::npos);
    EXPECT_NE(b.issues[0].message.find("ClsPric"), std::string::npos);
    EXPECT_EQ(parse_bhavcopy("", "empty.csv", {}).issues.at(0).code, "unknown_layout");
}

TEST(NseBhavcopy, InvalidRowsBecomeIssuesWithFieldPathsAndTheRestLoads) {
    const std::string header = "SYMBOL,SERIES,OPEN,HIGH,LOW,CLOSE,LAST,PREVCLOSE,TOTTRDQTY,TOTTRDVAL,TIMESTAMP,TOTALTRADES,ISIN\n";
    const std::string text = header +
                             "GOOD,EQ,10.00,11.00,9.00,10.50,10.50,10.00,100,1050.00,03-JAN-2025,5,INE000A01078\n"  // line 2
                             "UPSIDE,EQ,10.00,9.00,11.00,10.00,10.00,10.00,100,1000.00,03-JAN-2025,5,\n"           // 3: high < low
                             "OUTSIDE,EQ,10.00,11.00,9.00,12.00,12.00,10.00,100,1200.00,03-JAN-2025,5,\n"          // 4: close > high
                             "NEGVOL,EQ,10.00,11.00,9.00,10.00,10.00,10.00,-5,1000.00,03-JAN-2025,5,\n"            // 5
                             "FLOATY,EQ,10.005,11.00,9.00,10.00,10.00,10.00,100,1000.00,03-JAN-2025,5,\n"          // 6: sub-paise
                             "BADDATE,EQ,10.00,11.00,9.00,10.00,10.00,10.00,100,1000.00,31-FEB-2025,5,\n"          // 7
                             "OTHERDAY,EQ,10.00,11.00,9.00,10.00,10.00,10.00,100,1000.00,04-JAN-2025,5,\n"         // 8
                             "GOOD,EQ,10.00,11.00,9.00,10.50,10.50,10.00,100,1050.00,03-JAN-2025,5,INE000A01078\n"  // 9: dup
                             "NOPRICE,EQ,10.00,,9.00,10.00,10.00,10.00,100,1000.00,03-JAN-2025,5,\n"               // 10
                             "TRADES,EQ,10.00,11.00,9.00,10.00,10.00,10.00,100,1000.00,03-JAN-2025,x,\n"           // 11
                             "SHORTISIN,EQ,10.00,11.00,9.00,10.00,10.00,10.00,100,1000.00,03-JAN-2025,5,INE00\n";  // 12
    const Bhavcopy b = parse_bhavcopy(text, "bad.csv", {});
    ASSERT_EQ(b.layout, Layout::legacy);
    ASSERT_EQ(b.rows.size(), 1u);
    EXPECT_EQ(b.rows[0].symbol, "GOOD");
    EXPECT_EQ(b.rejected_rows, 10u);
    EXPECT_TRUE(has_issue(b.issues, "invalid_range", "bad.csv:3:HIGH"));
    EXPECT_TRUE(has_issue(b.issues, "invalid_range", "bad.csv:4:CLOSE"));
    EXPECT_TRUE(has_issue(b.issues, "invalid_value", "bad.csv:5:TOTTRDQTY"));
    EXPECT_TRUE(has_issue(b.issues, "invalid_amount", "bad.csv:6:OPEN"));
    EXPECT_TRUE(has_issue(b.issues, "invalid_date", "bad.csv:7:TIMESTAMP"));
    EXPECT_TRUE(has_issue(b.issues, "mixed_dates", "bad.csv:8:TIMESTAMP"));
    EXPECT_TRUE(has_issue(b.issues, "duplicate_row", "bad.csv:9:SYMBOL"));
    EXPECT_TRUE(has_issue(b.issues, "missing_field", "bad.csv:10:HIGH"));
    EXPECT_TRUE(has_issue(b.issues, "invalid_value", "bad.csv:11:TOTALTRADES"));
    EXPECT_TRUE(has_issue(b.issues, "invalid_value", "bad.csv:12:ISIN"));
}

TEST(NseBhavcopy, ChangePercentIsExactAndRoundsHalfAwayFromZero) {
    EquityBar bar;
    const auto inr = *CurrencyCode::parse("INR");
    bar.prev_close = Money::of_minor(300, inr);  // 3.00
    bar.close = Money::of_minor(301, inr);       // +0.3333...% -> 3333 (e-4 %)
    EXPECT_EQ(change_pct_e4(bar), 3333);
    bar.close = Money::of_minor(299, inr);
    EXPECT_EQ(change_pct_e4(bar), -3333);
    bar.prev_close = Money::of_minor(16, inr);   // 1/16 = 6.25 % exactly -> 62500
    bar.close = Money::of_minor(17, inr);
    EXPECT_EQ(change_pct_e4(bar), 62500);
    bar.prev_close = Money::of_minor(320'000, inr);
    bar.close = Money::of_minor(320'001, inr);   // 0.0003125 % -> 3.125 e-4 -> 3
    EXPECT_EQ(change_pct_e4(bar), 3);
    bar.prev_close = Money::of_minor(200'000, inr);
    bar.close = Money::of_minor(200'001, inr);   // 0.0005 % = 5 e-4 exactly
    EXPECT_EQ(change_pct_e4(bar), 5);
    bar.prev_close = Money::of_minor(0, inr);
    EXPECT_FALSE(change_pct_e4(bar));
}

TEST(NseConstituents, MapsSymbolsAndIsinsAndReportsBadRows) {
    Issues issues;
    const SectorMap m = parse_constituents("\xEF\xBB\xBF" "Company Name,Industry,Symbol,Series,ISIN Code\n"
                                           "A Ltd.,Power,alpha,EQ,INE000A01011\n"
                                           "B Ltd.,,BRAVO,EQ,INE000A01029\n",
                                           "c.csv", issues);
    EXPECT_EQ(m.sector_of("ALPHA", ""), "Power");
    EXPECT_EQ(m.sector_of("RENAMED", "INE000A01011"), "Power");
    EXPECT_EQ(m.sector_of("BRAVO", ""), kUnclassified);
    ASSERT_EQ(issues.size(), 1u);
    EXPECT_EQ(issues[0].path, "c.csv:3");
}

// --- platform ------------------------------------------------------------------------------

class NsePlatform : public ::testing::Test {
protected:
    void SetUp() override {
        static std::atomic<int> counter{0};
        dir_ = std::filesystem::temp_directory_path() /
               ("bb-nse-" + std::string(::testing::UnitTest::GetInstance()->current_test_info()->name()) + "-" +
                std::to_string(counter++));
        std::filesystem::remove_all(dir_);
        ResetOptions o;
        o.state_dir = dir_ / "state";
        o.secret = kSecret;
        o.as_of_ms = now_;
        ASSERT_FALSE(reset_state(o, users_));
        open();
    }

    void TearDown() override {
        platform_.reset();
        std::error_code ec;
        std::filesystem::remove_all(dir_, ec);
    }

    void open() {
        platform_.reset();
        std::string error;
        platform_ = Platform::open(dir_ / "state", [this] { return now_; }, error);
        ASSERT_NE(platform_, nullptr) << error;
    }

    void load_both() {
        ASSERT_EQ(platform_->load_file(kFixtures / kUdiffName, sectors()).outcome, LoadReport::Outcome::loaded);
        ASSERT_EQ(platform_->load_file(kFixtures / kLegacyName, sectors()).outcome, LoadReport::Outcome::loaded);
    }

    policy::Principal who(std::string_view name) {
        for (const DemoUser& u : platform_->users()) {
            if (u.name == name) {
                std::string error;
                auto p = platform_->authenticate(u.token, error);
                EXPECT_TRUE(p) << error;
                return *p;
            }
        }
        ADD_FAILURE() << "no user " << name;
        return {};
    }

    std::string cdc() const { return read(dir_ / "state" / "cdc.jsonl"); }

    static std::vector<std::string> column(const Answer& a, std::string_view name) {
        std::vector<std::string> out;
        const auto it = std::find(a.columns.begin(), a.columns.end(), name);
        if (it == a.columns.end()) {
            ADD_FAILURE() << "no column " << name;
            return out;
        }
        const auto c = static_cast<std::size_t>(it - a.columns.begin());
        for (const auto& row : a.rows) {
            out.push_back(row[c].text);
        }
        return out;
    }

    static bool notice(const Answer& a, std::string_view text) {
        return std::any_of(a.notices.begin(), a.notices.end(),
                           [&](const std::string& n) { return n.find(text) != std::string::npos; });
    }

    std::filesystem::path dir_;
    std::int64_t now_{1'735'898'400'000};  // 2025-01-03T10:00:00Z
    std::vector<DemoUser> users_;
    std::unique_ptr<Platform> platform_;
};

TEST_F(NsePlatform, ResetIsDeterministicForTheSameSecretAndClock) {
    std::vector<DemoUser> again;
    ResetOptions o;
    o.state_dir = dir_ / "again";
    o.secret = kSecret;
    o.as_of_ms = now_;
    ASSERT_FALSE(reset_state(o, again));
    EXPECT_EQ(read(dir_ / "state" / "secrets.json"), read(dir_ / "again" / "secrets.json"));
    EXPECT_EQ(read(dir_ / "state" / "users.json"), read(dir_ / "again" / "users.json"));
    ASSERT_EQ(users_.size(), 3u);
    EXPECT_EQ(users_[0].name, "analyst");
    EXPECT_EQ(users_[1].roles, std::vector<std::string>{"intern"});
    o.secret = std::string(64, 'b');
    ASSERT_FALSE(reset_state(o, again));
    EXPECT_NE(users_[0].token, again[0].token);
    o.secret = "abc";
    EXPECT_TRUE(reset_state(o, again));
}

TEST_F(NsePlatform, LoadingIsIdempotentAndEmitsCdcAndAudit) {
    load_both();
    const std::string events = cdc();
    EXPECT_EQ(std::count(events.begin(), events.end(), '\n'), 24);  // 2 days x 6 rows x 2 tables
    EXPECT_NE(events.find("\"seq\":1,\"op\":\"insert\",\"table\":\"nse_eq\""), std::string::npos);
    bool verified = false;
    const auto audit = platform_->audit_lines(0, verified);
    EXPECT_TRUE(verified);
    ASSERT_EQ(audit.size(), 2u);
    EXPECT_NE(audit[0].find("bhavcopy loaded 2025-01-02 -> loaded"), std::string::npos);
    EXPECT_NE(audit[1].find("bhavcopy loaded 2025-01-03 -> loaded"), std::string::npos);

    // Reloading - also after a restart - changes nothing at all.
    open();
    const LoadReport r = platform_->load_file(kFixtures / kUdiffName, sectors());
    EXPECT_EQ(r.outcome, LoadReport::Outcome::unchanged);
    EXPECT_EQ(cdc(), events);
    EXPECT_EQ(platform_->audit_lines(0, verified).size(), 2u);

    // The same day in the other layout is the same content.
    std::string legacy = "SYMBOL,SERIES,OPEN,HIGH,LOW,CLOSE,LAST,PREVCLOSE,TOTTRDQTY,TOTTRDVAL,TIMESTAMP,TOTALTRADES,ISIN\n";
    const Bhavcopy day1 = parse_bhavcopy(read(kFixtures / kUdiffName), kUdiffName, {});
    for (const EquityBar& b : day1.rows) {
        legacy += b.symbol + "," + b.series + "," + b.open.amount().to_string() + "," + b.high.amount().to_string() +
                  "," + b.low.amount().to_string() + "," + b.close.amount().to_string() + "," +
                  b.last.amount().to_string() + "," + b.prev_close.amount().to_string() + "," +
                  std::to_string(b.volume) + "," + b.traded_value.amount().to_string() + ",02-JAN-2025," +
                  std::to_string(b.trades) + "," + b.isin + "\n";
    }
    write(dir_ / "cm02JAN2025bhav.csv", legacy);
    EXPECT_EQ(platform_->load_file(dir_ / "cm02JAN2025bhav.csv", sectors()).outcome, LoadReport::Outcome::unchanged);

    // A corrected file replaces the day in one transaction: deletes then inserts.
    const std::string before = "ALPHA,EQ,100.00,110.50,99.00,108.00,";
    const std::size_t at = legacy.find(before);
    ASSERT_NE(at, std::string::npos);
    legacy.replace(at, before.size(), "ALPHA,EQ,100.00,110.50,99.00,109.00,");
    write(dir_ / "cm02JAN2025bhav.csv", legacy);
    const LoadReport replaced = platform_->load_file(dir_ / "cm02JAN2025bhav.csv", sectors());
    EXPECT_EQ(replaced.outcome, LoadReport::Outcome::replaced);
    EXPECT_EQ(replaced.cdc_events, 24u);  // 6 rows x 2 tables deleted, then inserted
    const Answer a = platform_->ask(who("analyst"), "Show ALPHA closing price for the last 5 days");
    ASSERT_TRUE(a.ok) << a.error;
    EXPECT_EQ(column(a, "close_price"), (std::vector<std::string>{"111.00", "109.00"}));
}

TEST_F(NsePlatform, AnalystAnswersTheDemoQuestions) {
    load_both();
    const policy::Principal analyst = who("analyst");

    Answer a = platform_->ask(analyst, "Which sectors fell most last week?");
    ASSERT_TRUE(a.ok) << a.error;
    EXPECT_NE(a.sql.find("avg(t0.change_pct)"), std::string::npos);
    ASSERT_FALSE(a.rows.empty());
    EXPECT_EQ(a.rows[0][0].text, "Power");  // CHARLIE: -8.75 % then -3.0137 %
    EXPECT_EQ(a.rows[0][1].text, "-5.8819");  // avg(-8.7500, -3.0137) = -5.88185
    EXPECT_TRUE(notice(a, "Source: NSE end-of-day bhavcopy"));
    EXPECT_FALSE(notice(a, "Row-level security"));

    a = platform_->ask(analyst, "Top 3 gainers on 2025-01-02");
    ASSERT_TRUE(a.ok) << a.error;
    EXPECT_EQ(column(a, "symbol"), (std::vector<std::string>{"ALPHA", "DELTA", "ECHO"}));
    EXPECT_EQ(column(a, "change_pct"), (std::vector<std::string>{"8.0000", "5.0000", "5.0000"}));

    a = platform_->ask(analyst, "Which stocks traded more than 1 crore shares?");
    ASSERT_TRUE(a.ok) << a.error;
    EXPECT_EQ(column(a, "symbol"), (std::vector<std::string>{"CHARLIE", "CHARLIE", "ALPHA", "ALPHA"}));
    EXPECT_EQ(column(a, "volume")[0], "3,00,00,000");  // Indian grouping
    EXPECT_EQ(a.parameters, std::vector<std::string>{"10000000"});

    a = platform_->ask(analyst, "Show BRAVO closing price for the last 5 days");
    ASSERT_TRUE(a.ok) << a.error;
    EXPECT_EQ(column(a, "trade_date"), (std::vector<std::string>{"2025-01-03", "2025-01-02"}));
    EXPECT_EQ(column(a, "close_price"), (std::vector<std::string>{"245.00", "242.50"}));

    a = platform_->ask(analyst, "Total traded value by series");
    ASSERT_TRUE(a.ok) << a.error;
    EXPECT_EQ(column(a, "series"), (std::vector<std::string>{"EQ", "BE", "SM"}));
    EXPECT_EQ(column(a, "sum_traded_value")[1], "21,80,000.00");
    EXPECT_FALSE(notice(a, "Masked"));
}

TEST_F(NsePlatform, InternSeesEqOnlyWithSensitiveColumnsMasked) {
    load_both();
    const policy::Principal intern = who("intern");

    Answer a = platform_->ask(intern, "Total traded value by series");
    ASSERT_TRUE(a.ok) << a.error;
    EXPECT_EQ(column(a, "series"), std::vector<std::string>{"EQ"});
    ASSERT_EQ(a.rows.size(), 1u);
    EXPECT_TRUE(a.rows[0][1].masked);
    EXPECT_EQ(a.rows[0][1].text, "[masked]");
    EXPECT_TRUE(notice(a, "Masked for your role: traded_value"));
    EXPECT_TRUE(notice(a, "Row-level security: you see series EQ only"));
    EXPECT_TRUE(notice(a, "Source: NSE end-of-day bhavcopy"));

    a = platform_->ask(intern, "Top 3 gainers on 2025-01-02");
    ASSERT_TRUE(a.ok) << a.error;
    EXPECT_EQ(column(a, "symbol"), (std::vector<std::string>{"ALPHA", "FOXTROT", "BRAVO"}));  // no BE / SM

    // Closing prices are not sensitive: no masking notice, just the row filter.
    a = platform_->ask(intern, "Show ALPHA closing price for the last 5 days");
    ASSERT_TRUE(a.ok) << a.error;
    EXPECT_FALSE(notice(a, "Masked"));
    EXPECT_TRUE(notice(a, "Row-level security"));

    // A hand-phrased question through the general grammar is secured the same way.
    a = platform_->ask(intern, "show symbol and trades of stocks");
    ASSERT_TRUE(a.ok) << a.error;
    EXPECT_TRUE(std::all_of(a.rows.begin(), a.rows.end(), [](const auto& row) { return row[1].masked; }));
}

TEST_F(NsePlatform, RefusalsAreAuditedToo) {
    load_both();
    const Answer a = platform_->ask(who("analyst"), "delete all stocks");
    EXPECT_FALSE(a.ok);
    EXPECT_NE(a.error.find("mutation_blocked"), std::string::npos);
    bool verified = false;
    const auto audit = platform_->audit_lines(0, verified);
    EXPECT_TRUE(verified);
    ASSERT_EQ(audit.size(), 3u);
    EXPECT_NE(audit[2].find("query.run -> refused:mutation_blocked"), std::string::npos);
    EXPECT_NE(audit[2].find("signer=\"credential:nse-demo-1\""), std::string::npos);
}

TEST_F(NsePlatform, CredentialsAreVerifiedNotTrusted) {
    std::string token = users_[1].token;
    token[token.size() - 1] = token.back() == '0' ? '1' : '0';
    std::string error;
    EXPECT_FALSE(platform_->authenticate(token, error));
    EXPECT_NE(error.find("credential refused"), std::string::npos);
    now_ += 400LL * 24 * 3600 * 1000;  // past the token's validity
    EXPECT_FALSE(platform_->authenticate(users_[0].token, error));
}

TEST_F(NsePlatform, ApproverSignedUnmaskWorksOnceForThatQuestion) {
    load_both();
    const policy::Principal intern = who("intern");
    const policy::Principal approver = who("approver");
    const std::string q = "Total traded value by series";
    std::string error;
    const auto req = platform_->request_unmask(intern, q, error);
    ASSERT_TRUE(req) << error;

    EXPECT_FALSE(platform_->ask(intern, q, req->id).ok);  // not approved yet
    EXPECT_TRUE(platform_->approve(intern, req->id, true));      // interns cannot approve
    EXPECT_TRUE(platform_->approve(who("analyst"), req->id, true));
    ASSERT_FALSE(platform_->approve(approver, req->id, true));

    const Answer other = platform_->ask(intern, "Which stocks traded more than 1 crore shares?", req->id);
    EXPECT_FALSE(other.ok);  // (the gate's payload digest would refuse it too; this is the first check)
    EXPECT_NE(other.error.find("does not cover this question"), std::string::npos) << other.error;
    EXPECT_FALSE(platform_->ask(who("analyst"), q, req->id).ok);  // someone else's approval
    const Answer a = platform_->ask(intern, q, req->id);
    ASSERT_TRUE(a.ok) << a.error;
    EXPECT_FALSE(a.rows[0][1].masked);
    EXPECT_EQ(a.rows[0][1].text, "5,95,75,00,000.00");  // EQ only (RLS still applies): 327.05 + 268.70 crore
    EXPECT_TRUE(notice(a, "signed by user:approver"));
    const Answer replay = platform_->ask(intern, q, req->id);
    EXPECT_FALSE(replay.ok);
    EXPECT_NE(replay.error.find("consumed"), std::string::npos);

    bool verified = false;
    const auto audit = platform_->audit_lines(0, verified);
    EXPECT_TRUE(verified);
    EXPECT_TRUE(std::any_of(audit.begin(), audit.end(), [](const std::string& l) {
        return l.find("user:approver unmask.approve -> approved") != std::string::npos &&
               l.find("Ed25519") != std::string::npos;
    }));
}

TEST_F(NsePlatform, AStateDirectoryWithoutSecretsDoesNotOpen) {
    std::string error;
    EXPECT_EQ(Platform::open(dir_ / "nowhere", {}, error), nullptr);
    EXPECT_NE(error.find("secrets.json"), std::string::npos);
}

}  // namespace
}  // namespace blackbox::adapters::nse
