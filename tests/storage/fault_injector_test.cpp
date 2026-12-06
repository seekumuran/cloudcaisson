#include "blackbox/storage/fault_injection.hpp"

#include <gtest/gtest.h>

#include <cstdint>
#include <vector>

namespace blackbox::storage {
namespace {

WriteEvent event(std::uint64_t sequence, PageId page, WriteKind kind = WriteKind::data) {
    return WriteEvent{sequence, page, kind};
}

TEST(FaultDecision, Factories) {
    EXPECT_EQ(FaultDecision::proceed().action, FaultAction::proceed);
    EXPECT_FALSE(FaultDecision::proceed().crash);
    EXPECT_EQ(FaultDecision::torn_prefix(0).persisted_sectors, 0x0000u);
    EXPECT_EQ(FaultDecision::torn_prefix(3).persisted_sectors, 0x0007u);
    EXPECT_EQ(FaultDecision::torn_prefix(16).persisted_sectors, 0xFFFFu);
    EXPECT_EQ(FaultDecision::torn_prefix(99).persisted_sectors, 0xFFFFu);
    EXPECT_TRUE(FaultDecision::torn(0x00F0).crash);
    EXPECT_FALSE(FaultDecision::torn(0x00F0, false).crash);
    EXPECT_EQ(FaultDecision::fail().action, FaultAction::fail);
    EXPECT_FALSE(FaultDecision::fail().crash);
    EXPECT_TRUE(FaultDecision::crash_after_write().crash);
    EXPECT_EQ(FaultDecision::crash_after_write().action, FaultAction::proceed);
}

TEST(ScriptedFaultInjector, MatchesRulesInOrderAndCountsDown) {
    ScriptedFaultInjector injector;
    injector.at_write(2, FaultDecision::fail());
    injector.on_page(7, FaultDecision::torn_prefix(4, false), 2);
    injector.on_kind(WriteKind::header, FaultDecision::crash_after_write());

    EXPECT_EQ(injector.on_write(event(0, 5)), FaultDecision::proceed());
    EXPECT_EQ(injector.on_write(event(1, 7)), FaultDecision::torn_prefix(4, false));
    EXPECT_EQ(injector.on_write(event(2, 7)), FaultDecision::fail());  // sequence rule is first
    EXPECT_EQ(injector.on_write(event(3, 7)), FaultDecision::torn_prefix(4, false));
    EXPECT_EQ(injector.on_write(event(4, 7)), FaultDecision::proceed());  // page rule used up
    EXPECT_EQ(injector.on_write(event(5, 0, WriteKind::header)), FaultDecision::crash_after_write());
    EXPECT_EQ(injector.on_write(event(6, 0, WriteKind::header)), FaultDecision::proceed());
    EXPECT_EQ(injector.fired(), 4u);

    const auto history = injector.history();
    ASSERT_EQ(history.size(), 7u);
    EXPECT_EQ(history[2].event, event(2, 7));
    EXPECT_EQ(history[2].decision, FaultDecision::fail());
}

TEST(ScriptedFaultInjector, CombinedRuleNeedsEveryFieldToMatch) {
    ScriptedFaultInjector injector;
    ScriptedFaultInjector::Rule rule;
    rule.page = 3;
    rule.kind = WriteKind::bitmap;
    rule.decision = FaultDecision::fail();
    rule.times = 5;
    injector.add_rule(rule);
    EXPECT_EQ(injector.on_write(event(0, 3, WriteKind::data)), FaultDecision::proceed());
    EXPECT_EQ(injector.on_write(event(1, 4, WriteKind::bitmap)), FaultDecision::proceed());
    EXPECT_EQ(injector.on_write(event(2, 3, WriteKind::bitmap)), FaultDecision::fail());
}

TEST(ScriptedFaultInjector, SyncFaults) {
    ScriptedFaultInjector injector;
    injector.at_sync(1, SyncFault::fail);
    injector.at_sync(3, SyncFault::crash);
    EXPECT_EQ(injector.on_sync(0), SyncFault::proceed);
    EXPECT_EQ(injector.on_sync(1), SyncFault::fail);
    EXPECT_EQ(injector.on_sync(2), SyncFault::proceed);
    EXPECT_EQ(injector.on_sync(3), SyncFault::crash);
}

std::vector<FaultDecision> run_seeded(const SeededFaultInjector::Config& config, int writes) {
    SeededFaultInjector injector(config);
    std::vector<FaultDecision> decisions;
    for (int i = 0; i < writes; ++i) {
        decisions.push_back(injector.on_write(event(static_cast<std::uint64_t>(i), 2 + static_cast<PageId>(i % 9))));
    }
    return decisions;
}

TEST(SeededFaultInjector, SameSeedSameDecisions) {
    SeededFaultInjector::Config config;
    config.seed = 0xB1AC'CB0Bu;
    config.tear_per_million = 200'000;
    config.fail_per_million = 100'000;
    const auto a = run_seeded(config, 2000);
    const auto b = run_seeded(config, 2000);
    EXPECT_EQ(a, b);

    config.seed += 1;
    EXPECT_NE(run_seeded(config, 2000), a);
}

TEST(SeededFaultInjector, RatesAndPatterns) {
    SeededFaultInjector::Config config;
    config.seed = 42;
    config.tear_per_million = 250'000;
    config.fail_per_million = 250'000;
    config.pattern = SeededFaultInjector::TearPattern::random;
    SeededFaultInjector injector(config);
    int tears = 0;
    int fails = 0;
    for (std::uint64_t i = 0; i < 20'000; ++i) {
        const FaultDecision d = injector.on_write(event(i, 2));
        if (d.action == FaultAction::tear) {
            ++tears;
            EXPECT_NE(d.persisted_sectors, 0xFFFFu);
            EXPECT_FALSE(d.crash);
        } else if (d.action == FaultAction::fail) {
            ++fails;
        }
    }
    EXPECT_EQ(static_cast<std::uint64_t>(tears), injector.tears());
    EXPECT_EQ(static_cast<std::uint64_t>(fails), injector.failures());
    // 5000 expected each; the binomial standard deviation is ~61.
    EXPECT_NEAR(tears, 5000, 400);
    EXPECT_NEAR(fails, 5000, 400);
}

TEST(SeededFaultInjector, PrefixTearsArePrefixes) {
    SeededFaultInjector::Config config;
    config.seed = 7;
    config.tear_per_million = 1'000'000;
    config.crash_on_tear = true;
    SeededFaultInjector injector(config);
    for (std::uint64_t i = 0; i < 500; ++i) {
        const FaultDecision d = injector.on_write(event(i, 2));
        ASSERT_EQ(d.action, FaultAction::tear);
        EXPECT_TRUE(d.crash);
        const unsigned mask = d.persisted_sectors;
        EXPECT_EQ(mask & (mask + 1), 0u) << "not a prefix: " << mask;
        EXPECT_NE(mask, 0xFFFFu);
    }
}

TEST(SeededFaultInjector, DataPagesOnlyLeavesMetadataAloneWithoutShiftingTheStream) {
    SeededFaultInjector::Config config;
    config.seed = 99;
    config.tear_per_million = 500'000;
    config.data_pages_only = true;
    SeededFaultInjector filtered(config);
    config.data_pages_only = false;
    SeededFaultInjector unfiltered(config);
    for (std::uint64_t i = 0; i < 1000; ++i) {
        const WriteKind kind = i % 3 == 0 ? WriteKind::bitmap : WriteKind::data;
        const FaultDecision f = filtered.on_write(event(i, 1, kind));
        const FaultDecision u = unfiltered.on_write(event(i, 1, kind));
        if (kind == WriteKind::data) {
            EXPECT_EQ(f, u) << i;
        } else {
            EXPECT_EQ(f, FaultDecision::proceed()) << i;
        }
    }
}

}  // namespace
}  // namespace blackbox::storage
