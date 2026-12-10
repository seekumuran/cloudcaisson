// `blackbox metrics demo`: end to end over the sample files in examples/metrics-demo.

#include "cli_test_support.hpp"

#include <gtest/gtest.h>

namespace {

using namespace blackbox::cli;
using namespace blackbox::cli::testing;

const std::string kDemo = std::string(BLACKBOX_EXAMPLES_DIR) + "/metrics-demo";

std::vector<std::string> demo_args() {
    return {"metrics",         "demo",
            "--bhavcopy",      kDemo + "/bhavcopy.csv",
            "--dividends",     kDemo + "/dividends.csv",
            "--symbol",        "TCS",
            "--sensor",        kDemo + "/sensors.csv",
            "--sensor-metric", "temperature_c",
            "--lower",         "50",
            "--upper",         "90"};
}

TEST(CliMetrics, DemoPrintsBothMetricsAuditAndVerifiesLedger) {
    const CliResult r = run_cli(demo_args());
    EXPECT_EQ(r.status, kExitSuccess) << r.err;
    EXPECT_TRUE(contains(r.out, "dividend_yield_bps_TCS = 279")) << r.out;
    EXPECT_TRUE(contains(r.out, "anomaly_count_temperature_c = 2")) << r.out;
    EXPECT_TRUE(contains(r.out, "audit ledger (2 entries)")) << r.out;
    EXPECT_TRUE(contains(r.out, "ledger verification: ok")) << r.out;
}

TEST(CliMetrics, MissingFileFails) {
    std::vector<std::string> args = demo_args();
    args[3] = kDemo + "/nope.csv";
    const CliResult r = run_cli(args);
    EXPECT_EQ(r.status, kExitFailure);
    EXPECT_TRUE(contains(r.err, "cannot read"));
}

TEST(CliMetrics, MissingArgumentIsUsageError) {
    const CliResult r = run_cli({"metrics", "demo"});
    EXPECT_EQ(r.status, kExitUsage);
    EXPECT_TRUE(contains(r.err, "is required"));
}

TEST(CliMetrics, HelpIsAvailable) {
    const CliResult r = run_cli({"help", "metrics"});
    EXPECT_EQ(r.status, kExitSuccess);
    EXPECT_TRUE(contains(r.out, "Usage: blackbox metrics demo"));
}

}  // namespace
