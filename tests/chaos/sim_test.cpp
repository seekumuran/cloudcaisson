#include "blackbox/chaos/plan.hpp"
#include "blackbox/chaos/sim.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <set>
#include <string>

namespace blackbox::chaos {
namespace {

ChaosPlan parse(const std::string& json) {
    ChaosPlan plan;
    std::string error;
    EXPECT_FALSE(parse_plan(json, plan, error)) << error;
    return plan;
}

std::string parse_error(const std::string& json) {
    ChaosPlan plan;
    std::string error;
    EXPECT_EQ(parse_plan(json, plan, error), make_error_code(ChaosErrc::invalid_plan)) << json;
    return error;
}

std::set<std::string> codes(const ChaosResult& r) {
    std::set<std::string> out;
    for (const ChaosViolation& v : r.violations) {
        out.insert(v.code);
    }
    return out;
}

std::string summary_of(const ChaosResult& r) { return r.trace.empty() ? "" : r.trace.back(); }

const char* kSplitBrain = R"({
  "seed": 11, "nodes": 5, "ticks": 900, "compact_every": 16,
  "network": {"drop_ppm": 10000, "min_delay": 1, "max_delay": 2},
  "sagas": {"count": 8, "first_start": 30, "start_every": 40},
  "faults": [
    {"at": 150, "kind": "partition_leader", "minority": 2, "worker": "minority"},
    {"at": 400, "kind": "heal"},
    {"at": 500, "kind": "crash_leader", "restart_after": 30},
    {"at": 600, "kind": "partition_leader", "worker": "majority"},
    {"at": 750, "kind": "heal"}
  ]})";

TEST(ChaosPlan, ParsesAndSortsFaults) {
    const ChaosPlan plan = parse(R"({"seed": 3, "nodes": 3, "faults": [
        {"at": 50, "kind": "heal"},
        {"at": 10, "kind": "partition", "groups": [[1], [2, 3, "worker"]]},
        {"at": 20, "kind": "failpoint", "node": "worker", "point": "saga.action.after", "action": "error",
         "skip": 2, "times": 0, "probability_ppm": 500000}],
        "bugs": ["forget_vote"]})");
    ASSERT_EQ(plan.faults.size(), 3u);
    EXPECT_EQ(plan.faults[0].kind, FaultKind::partition);
    EXPECT_EQ(plan.faults[0].groups[1], (std::vector<std::uint64_t>{2, 3, kWorker}));
    EXPECT_EQ(plan.faults[1].spec.action, FailAction::error);
    EXPECT_EQ(plan.faults[1].spec.skip, 2u);
    EXPECT_EQ(plan.faults[1].spec.probability_ppm, 500'000u);
    EXPECT_EQ(plan.faults[2].kind, FaultKind::heal);
    EXPECT_TRUE(plan.has(Bug::forget_vote));
}

TEST(ChaosPlan, RejectsMistakesInsteadOfIgnoringThem) {
    EXPECT_NE(parse_error(R"({"seeds": 1})").find("unknown key"), std::string::npos);
    EXPECT_NE(parse_error(R"({"faults": [{"at": 1, "kind": "explode"}]})").find("kind"), std::string::npos);
    EXPECT_NE(parse_error(R"({"faults": [{"kind": "heal"}]})").find("at"), std::string::npos);
    EXPECT_NE(parse_error(R"({"nodes": 3, "faults": [{"at": 1, "kind": "crash", "node": 4}]})").find("node id"),
              std::string::npos);
    EXPECT_NE(parse_error(R"({"faults": [{"at": 1, "kind": "failpoint", "node": 1, "point": "nope"}]})")
                  .find("unknown fail point"),
              std::string::npos);
    EXPECT_NE(parse_error(R"({"network": {"drop_ppm": 1000001}})").find("out of range"), std::string::npos);
    EXPECT_NE(parse_error(R"({"faults": [{"at": 1, "kind": "partition", "groups": [[1, 2], [2]]}]})")
                  .find("two groups"),
              std::string::npos);
    EXPECT_NE(parse_error(R"({"faults": [{"at": 1, "kind": "heal", "node": 1}]})").find("unknown key"),
              std::string::npos);
    EXPECT_NE(parse_error(R"({"bugs": ["all_of_them"]})").find("lying_fsync"), std::string::npos);
    EXPECT_NE(parse_error(R"({"heartbeat_ticks": 10, "election_ticks": 10})").find("heartbeat"), std::string::npos);
    EXPECT_FALSE(parse_error("{").empty());
}

TEST(ChaosPlan, KnownFailPointsAreUnique) {
    const auto& points = known_fail_points();
    const std::set<std::string_view> unique(points.begin(), points.end());
    EXPECT_EQ(unique.size(), points.size());
    EXPECT_GE(points.size(), 16u);
}

TEST(ChaosSim, FaultFreeRunSettlesAndPasses) {
    const ChaosResult r = run_chaos(parse(R"({"seed": 1, "nodes": 3, "ticks": 400,
        "sagas": {"count": 6, "first_start": 20, "start_every": 20}})"));
    EXPECT_TRUE(r.ok()) << summary_of(r);
    EXPECT_TRUE(r.stats.settled);
    EXPECT_EQ(r.stats.sagas_completed + r.stats.sagas_compensated, 6u);
    EXPECT_EQ(r.stats.leaders_elected, 1u);
    EXPECT_EQ(r.stats.node_crashes, 0u);
}

TEST(ChaosSim, SplitBrainElectionsStaySafe) {
    const ChaosResult r = run_chaos(parse(kSplitBrain));
    EXPECT_TRUE(r.ok()) << summary_of(r);
    EXPECT_GE(r.stats.max_concurrent_leaders, 2u) << "the deposed leader must still believe it leads";
    EXPECT_GT(r.stats.split_brain_ticks, 0u);
    EXPECT_GE(r.stats.leaders_elected, 3u);
    EXPECT_EQ(r.stats.sagas_completed + r.stats.sagas_compensated, 8u);
    EXPECT_GT(r.stats.messages_blocked, 0u);
    EXPECT_GT(r.stats.snapshots_sent + r.stats.compactions, 0u);
}

// Raft thesis §9.6: a follower cut off from a healthy majority times out again and again. Without
// Pre-Vote each timeout bumps its term, so when the partition heals its inflated term deposes the
// leader for nothing. With Pre-Vote it cannot even start an election (the majority still hears
// from its leader), its term stays put, and the leader survives the heal.
std::string isolated_follower_plan(bool pre_vote) {
    return std::string(R"({"seed": 5, "nodes": 5, "ticks": 600, "pre_vote": )") + (pre_vote ? "true" : "false") +
           R"(, "faults": [
        {"at": 100, "kind": "partition_leader", "minority": 4},
        {"at": 500, "kind": "heal"}
    ]})";
}

TEST(ChaosSim, PreVoteKeepsAHealedMinorityFromDeposingTheLeader) {
    const ChaosResult with = run_chaos(parse(isolated_follower_plan(true)));
    ASSERT_TRUE(with.ok()) << summary_of(with);
    EXPECT_TRUE(with.stats.settled);
    EXPECT_GT(with.stats.messages_blocked, 0u) << "the follower must really have been cut off";
    EXPECT_EQ(with.stats.leader_stepdowns, 0u) << "the healed follower deposed the leader";
    EXPECT_EQ(with.stats.leaders_elected, 1u) << "one leader for the whole run";

    // Control: the same run without Pre-Vote shows the disruption Pre-Vote prevents.
    const ChaosResult without = run_chaos(parse(isolated_follower_plan(false)));
    ASSERT_TRUE(without.ok()) << summary_of(without);
    EXPECT_GE(without.stats.leader_stepdowns, 1u) << "expected the inflated term to depose the leader";
    EXPECT_GE(without.stats.leaders_elected, 2u);
}

TEST(ChaosSim, SamePlanSameTraceByteForByte) {
    const ChaosPlan plan = parse(kSplitBrain);
    const ChaosResult a = run_chaos(plan);
    const ChaosResult b = run_chaos(plan);
    EXPECT_EQ(a.digest, b.digest);
    EXPECT_EQ(a.trace, b.trace);
    ChaosPlan other = plan;
    other.seed = 12;
    EXPECT_NE(run_chaos(other).digest, a.digest);
}

TEST(ChaosSim, WorkerCrashesMidSagaKeepEveryTransferAtomic) {
    const ChaosResult r = run_chaos(parse(R"({"seed": 5, "nodes": 3, "ticks": 1200,
        "network": {"drop_ppm": 20000, "duplicate_ppm": 20000, "min_delay": 1, "max_delay": 3},
        "sagas": {"count": 10, "fail_ppm": 400000, "first_start": 20, "start_every": 40},
        "faults": [
          {"at": 30, "kind": "failpoint", "node": "worker", "point": "saga.action.after", "times": 3},
          {"at": 200, "kind": "failpoint", "node": "worker", "point": "saga.compensation.after", "times": 2},
          {"at": 300, "kind": "failpoint", "node": "worker", "point": "saga.log.before_sync", "times": 2},
          {"at": 400, "kind": "failpoint", "node": "worker", "point": "saga.action.before", "action": "error",
           "times": 2},
          {"at": 500, "kind": "crash", "node": "worker", "restart_after": 50},
          {"at": 650, "kind": "partition", "groups": [[1], [2, 3, "worker"]]},
          {"at": 700, "kind": "crash_leader", "restart_after": 20},
          {"at": 800, "kind": "heal"}]})"));
    EXPECT_TRUE(r.ok()) << summary_of(r);
    EXPECT_GE(r.stats.worker_crashes, 5u);
    EXPECT_GT(r.stats.sagas_compensated, 0u);
    EXPECT_EQ(r.stats.sagas_completed + r.stats.sagas_compensated, 10u);
}

TEST(ChaosSim, DiskFaultsFailStopAndRecover) {
    const ChaosResult r = run_chaos(parse(R"({"seed": 8, "nodes": 5, "ticks": 1200, "compact_every": 12,
        "disk": {"write_error_ppm": 20000, "sync_error_ppm": 30000, "torn_write_ppm": 500000},
        "sagas": {"count": 8, "first_start": 20, "start_every": 60},
        "faults": [
          {"at": 100, "kind": "failpoint", "node": 2, "point": "raft.wal.before_sync", "times": 3},
          {"at": 200, "kind": "failpoint", "node": 3, "point": "raft.host.before_send", "times": 2},
          {"at": 300, "kind": "failpoint", "node": 4, "point": "disk.sync", "action": "error", "times": 2},
          {"at": 400, "kind": "disk", "node": 1, "sync_error_ppm": 200000}]})"));
    EXPECT_TRUE(r.ok()) << summary_of(r);
    EXPECT_GT(r.stats.disk_sync_errors, 0u);
    EXPECT_GT(r.stats.node_crashes, 5u);
    EXPECT_GE(r.stats.restarts, r.stats.node_crashes + r.stats.worker_crashes);  // + retried failed restarts
}

TEST(ChaosSim, OneWayLinksAndIsolation) {
    const ChaosResult r = run_chaos(parse(R"({"seed": 4, "nodes": 5, "ticks": 800,
        "sagas": {"count": 5, "first_start": 20, "start_every": 60},
        "faults": [
          {"at": 100, "kind": "link_down", "from": 1, "to": 2},
          {"at": 100, "kind": "link_down", "from": 3, "to": 1},
          {"at": 150, "kind": "isolate", "node": 4},
          {"at": 200, "kind": "isolate", "node": "worker"},
          {"at": 300, "kind": "link_up", "from": 1, "to": 2},
          {"at": 450, "kind": "heal"}]})"));
    EXPECT_TRUE(r.ok()) << summary_of(r);
}

// The checkers must catch real bugs. Each plan breaks the host in one way.

TEST(ChaosSim, DetectsANonIdempotentStateMachine) {
    ChaosPlan plan = parse(kSplitBrain);
    plan.bugs.insert(Bug::non_idempotent_apply);
    const ChaosResult r = run_chaos(plan);
    EXPECT_FALSE(r.ok());
    EXPECT_TRUE(codes(r).contains("exactly_once")) << summary_of(r);
    EXPECT_TRUE(codes(r).contains("conservation"));
}

TEST(ChaosSim, DetectsALyingFsync) {
    ChaosPlan plan = parse(R"({"seed": 6, "nodes": 3, "ticks": 1000, "compact_every": 20,
        "sagas": {"count": 10, "first_start": 20, "start_every": 50},
        "faults": [
          {"at": 200, "kind": "crash_leader", "restart_after": 5},
          {"at": 205, "kind": "crash", "node": 1, "restart_after": 5},
          {"at": 205, "kind": "crash", "node": 2, "restart_after": 5},
          {"at": 205, "kind": "crash", "node": 3, "restart_after": 5},
          {"at": 500, "kind": "crash", "node": 1, "restart_after": 3},
          {"at": 500, "kind": "crash", "node": 2, "restart_after": 3},
          {"at": 500, "kind": "crash", "node": 3, "restart_after": 3}],
        "bugs": ["lying_fsync"]})");
    const ChaosResult r = run_chaos(plan);
    EXPECT_FALSE(r.ok()) << summary_of(r);
    plan.bugs.clear();
    EXPECT_TRUE(run_chaos(plan).ok()) << "the same plan passes with an honest disk";
}

TEST(ChaosSim, TraceEndsWithASummaryCarryingTheDigest) {
    const ChaosResult r = run_chaos(parse(R"({"seed": 2, "nodes": 3, "ticks": 200})"));
    ASSERT_FALSE(r.trace.empty());
    EXPECT_NE(r.trace.back().find("\"ev\":\"summary\""), std::string::npos);
    EXPECT_NE(r.trace.back().find(r.digest), std::string::npos);
    EXPECT_EQ(r.digest.size(), 64u);
    EXPECT_NE(r.trace.front().find("\"ev\":\"plan\""), std::string::npos);
}

}  // namespace
}  // namespace blackbox::chaos
