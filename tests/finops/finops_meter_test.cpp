// bb-finops: the metering core (thread CPU clocks, attribution switching, scopes, the
// collector), exact pricing and unit economics, exporters and the metered I/O decorators.

#include "blackbox/contracts/document.hpp"
#include "blackbox/finops/finops.hpp"
#include "blackbox/runtime/thread_pool.hpp"
#include "blackbox/runtime/transformer.hpp"
#include "blackbox/runtime/weight_streamer.hpp"
#include "blackbox/storage/sql/database.hpp"

#include <gtest/gtest.h>

#include <chrono>
#include <filesystem>
#include <random>
#include <stdexcept>
#include <thread>

namespace {

using namespace blackbox;
using namespace blackbox::finops;

constexpr std::uint64_t kMs = 1'000'000;

/// Burns exactly-at-least `ns` of this thread's CPU.
void spin(std::uint64_t ns) {
    const std::uint64_t start = thread_cpu_ns();
    volatile std::uint64_t sink = 0;
    while (thread_cpu_ns() - start < ns) {
        for (int i = 0; i < 1000; ++i) {
            sink = sink + static_cast<std::uint64_t>(i);
        }
    }
}

const TransactionRecord* find(const std::vector<TransactionRecord>& records, std::string_view kind) {
    for (const TransactionRecord& r : records) {
        if (r.kind == kind) {
            return &r;
        }
    }
    return nullptr;
}

// ---------------------------------------------------------------------------------- clocks & scopes

TEST(FinOpsClock, ThreadCpuCountsWorkNotSleep) {
    const std::uint64_t a = thread_cpu_ns();
    spin(30 * kMs);
    const std::uint64_t b = thread_cpu_ns();
    std::this_thread::sleep_for(std::chrono::milliseconds(60));
    const std::uint64_t c = thread_cpu_ns();
    EXPECT_GE(b - a, 30 * kMs);
    EXPECT_LT(b - a, 60 * kMs);
    EXPECT_LT(c - b, 5 * kMs) << "sleeping must cost no CPU";
    EXPECT_GE(process_cpu_ns(), b - a);
}

TEST(FinOpsScope, ChargesTheThreadsCpuInsideTheScopeOnly) {
    Collector collector;
    spin(10 * kMs);  // before: not charged
    const std::uint64_t before = thread_cpu_ns();
    std::optional<TransactionRecord> record;
    {
        TransactionScope tx(&collector, "batch", "nightly", "acme", "svc:etl");
        spin(20 * kMs);
        EXPECT_GE(tx.usage()[Metric::cpu_ns], 20 * kMs);
        record = tx.finish();
    }
    const std::uint64_t after = thread_cpu_ns();
    spin(10 * kMs);  // after: not charged
    ASSERT_TRUE(record.has_value());
    EXPECT_GE(record->self[Metric::cpu_ns], 20 * kMs);
    EXPECT_LE(record->self[Metric::cpu_ns], after - before);
    EXPECT_EQ(record->self, record->inclusive);
    EXPECT_EQ(record->tenant, "acme");
    EXPECT_EQ(record->principal, "svc:etl");
    EXPECT_EQ(record->parent, 0u);
    EXPECT_EQ(record->root, record->id);
    EXPECT_EQ(collector.snapshot().finished, 1u);
    EXPECT_TRUE(collector.snapshot().unattributed.empty());
}

TEST(FinOpsScope, NestedScopesNeverDoubleCount) {
    Collector collector;
    const std::uint64_t before = thread_cpu_ns();
    {
        TransactionScope parent(&collector, "agent.turn", "s1", "acme", "user:ann");
        spin(15 * kMs);
        {
            TransactionScope child(&collector, "agent.tool", "sql.query");
            spin(15 * kMs);
            charge(Metric::io_read_bytes, 4096);
        }
        spin(15 * kMs);
        charge(Metric::prompt_tokens, 37);
    }
    const std::uint64_t total = thread_cpu_ns() - before;
    const auto records = collector.recent();
    ASSERT_EQ(records.size(), 2u);
    const TransactionRecord& child = records[0];   // finishes first
    const TransactionRecord& parent = records[1];
    EXPECT_EQ(child.kind, "agent.tool");
    EXPECT_EQ(child.parent, parent.id);
    EXPECT_EQ(child.root, parent.id);
    EXPECT_EQ(child.depth, 1u);
    EXPECT_EQ(child.tenant, "acme");        // inherited
    EXPECT_EQ(child.principal, "user:ann");
    EXPECT_GE(child.self[Metric::cpu_ns], 15 * kMs);
    EXPECT_GE(parent.self[Metric::cpu_ns], 30 * kMs);
    EXPECT_LE(child.self[Metric::cpu_ns] + parent.self[Metric::cpu_ns], total);
    EXPECT_EQ(child.self[Metric::io_read_bytes], 4096u);
    EXPECT_EQ(parent.self[Metric::io_read_bytes], 0u);
    EXPECT_EQ(parent.self[Metric::prompt_tokens], 37u);
    EXPECT_EQ(parent.inclusive, parent.self + child.inclusive);
    // Rollups sum self usage, so kinds add up without double counting.
    const auto rollups = collector.rollups();
    Usage sum;
    for (const auto& [key, r] : rollups) {
        sum += r.self;
    }
    EXPECT_EQ(sum, parent.inclusive);
    EXPECT_EQ(rollups.at(RollupKey{"acme", "agent.turn"}).roots, 1u);
    EXPECT_EQ(rollups.at(RollupKey{"acme", "agent.tool"}).roots, 0u);
    EXPECT_EQ(rollups.at(RollupKey{"acme", "agent.turn"}).inclusive_roots, parent.inclusive);
}

TEST(FinOpsScope, ConcurrentTransactionsAreIsolated) {
    Collector collector;
    std::thread busy([&] {
        TransactionScope tx(&collector, "busy", "b", "acme");
        spin(40 * kMs);
    });
    std::thread idle([&] {
        TransactionScope tx(&collector, "idle", "i", "globex");
        std::this_thread::sleep_for(std::chrono::milliseconds(60));
        charge(Metric::completion_tokens, 5);
    });
    busy.join();
    idle.join();
    const auto records = collector.recent();
    const TransactionRecord* b = find(records, "busy");
    const TransactionRecord* i = find(records, "idle");
    ASSERT_NE(b, nullptr);
    ASSERT_NE(i, nullptr);
    EXPECT_GE(b->self[Metric::cpu_ns], 40 * kMs);
    EXPECT_LT(i->self[Metric::cpu_ns], 5 * kMs);
    EXPECT_GE(i->wall_ns, 60 * kMs);
    EXPECT_EQ(i->self[Metric::completion_tokens], 5u);
    EXPECT_EQ(b->self[Metric::completion_tokens], 0u);
}

TEST(FinOpsScope, ThreadPoolWorkersChargeTheCallersTransaction) {
    Collector collector;
    runtime::ThreadPool pool(4);
    constexpr std::size_t kChunks = 8;
    std::optional<TransactionRecord> record;
    {
        TransactionScope tx(&collector, "inference", "batch", "acme");
        pool.parallel_for(kChunks, 1, [](std::size_t begin, std::size_t end) {
            for (std::size_t c = begin; c < end; ++c) {
                spin(10 * kMs);
            }
        });
        record = tx.finish();
    }
    ASSERT_TRUE(record.has_value());
    // Every chunk's CPU lands on the transaction, whichever thread ran it.
    EXPECT_GE(record->self[Metric::cpu_ns], kChunks * 10 * kMs);
    EXPECT_LT(record->self[Metric::cpu_ns], kChunks * 10 * kMs + 60 * kMs);
    // Outside any transaction, pool work is charged to nobody.
    pool.parallel_for(kChunks, 1, [](std::size_t, std::size_t) { spin(2 * kMs); });
    const CollectorSnapshot s = collector.snapshot();
    EXPECT_EQ(s.finished_self[Metric::cpu_ns], record->self[Metric::cpu_ns]);
    EXPECT_TRUE(s.unattributed.empty());
}

TEST(FinOpsScope, PoolSynchronizationCpuIsAttributedToo) {
    // Thousands of tiny parallel_fors: most worker CPU is waiting for and waking into jobs.
    // That CPU is caused by the transaction's fan-out and must be billed to it.
    runtime::ThreadPool pool(6);
    pool.parallel_for(64, 1, [](std::size_t, std::size_t) {});  // warm up outside the window
    Collector collector;
    const std::uint64_t process_before = process_cpu_ns();
    std::optional<TransactionRecord> record;
    {
        TransactionScope tx(&collector, "fanout", "tiny-jobs", "acme");
        for (int i = 0; i < 3000; ++i) {
            pool.parallel_for(64, 1, [](std::size_t begin, std::size_t end) {
                volatile std::size_t sink = 0;
                for (std::size_t k = begin; k < end; ++k) {
                    sink = sink + k;
                }
            });
        }
        record = tx.finish();
    }
    const std::uint64_t process_used = process_cpu_ns() - process_before;
    ASSERT_TRUE(record.has_value());
    EXPECT_LE(record->self[Metric::cpu_ns], process_used);
    // Process CPU also counts the runtime's own threads (sanitizer, allocator), which nobody
    // can attribute: 98 % locally, 89 % on a busy sanitized CI runner. Without the pool's
    // wait/wake attribution it was 66 %, which this floor still catches.
    EXPECT_GE(record->self[Metric::cpu_ns] * 100, process_used * 80)
        << "attributed " << record->self[Metric::cpu_ns] << " of " << process_used << " ns";
}

TEST(FinOpsScope, NullCollectorAndUnscopedChargesCostNothing) {
    Collector collector;
    {
        TransactionScope off(nullptr, "x", "y");
        EXPECT_FALSE(off.active());
        EXPECT_FALSE(current());
        charge(Metric::io_write_bytes, 10);                         // dropped
        charge(Metric::io_write_bytes, 7, &collector, "compaction");  // unattributed
    }
    const CollectorSnapshot s = collector.snapshot();
    EXPECT_EQ(s.finished, 0u);
    ASSERT_EQ(s.unattributed.size(), 1u);
    EXPECT_EQ(s.unattributed.at("compaction")[Metric::io_write_bytes], 7u);
    EXPECT_EQ(s.total(true)[Metric::io_write_bytes], 7u);
    EXPECT_EQ(s.total(false)[Metric::io_write_bytes], 0u);
}

TEST(FinOpsCollector, LiveRecentListenersAndReset) {
    CollectorOptions options;
    options.recent_capacity = 3;
    Collector collector(options);
    std::vector<std::string> streamed;
    const auto id = collector.add_listener([&](const TransactionRecord& r) { streamed.push_back(r.name); });
    collector.add_listener([](const TransactionRecord&) { throw std::runtime_error("exporter down"); });
    {
        TransactionScope tx(&collector, "rpc", "pending", "acme");
        charge(Metric::net_rx_bytes, 100);
        const CollectorSnapshot s = collector.snapshot();
        EXPECT_EQ(s.live, 1u);
        EXPECT_EQ(s.live_self[Metric::net_rx_bytes], 100u);
        const auto live = collector.live();
        ASSERT_EQ(live.size(), 1u);
        EXPECT_EQ(live[0].name, "pending");
        tx.set_name("treasury.Transfer");
        tx.set_outcome("ok");
    }
    for (int i = 0; i < 4; ++i) {
        TransactionScope tx(&collector, "rpc", "n" + std::to_string(i));
    }
    EXPECT_EQ(collector.snapshot().live, 0u);
    EXPECT_EQ(streamed, (std::vector<std::string>{"treasury.Transfer", "n0", "n1", "n2", "n3"}));
    const auto recent = collector.recent();
    ASSERT_EQ(recent.size(), 3u);
    EXPECT_EQ(recent[0].name, "n1");
    EXPECT_EQ(recent[2].name, "n3");
    collector.remove_listener(id);
    { TransactionScope tx(&collector, "rpc", "quiet"); }
    EXPECT_EQ(streamed.size(), 5u);
    collector.reset();
    EXPECT_EQ(collector.snapshot().finished, 0u);
    EXPECT_TRUE(collector.rollups().empty());
}

// ---------------------------------------------------------------------------------- money

TEST(FinOpsMoney, ExactDecimalsAndHalfEvenRounding) {
    EXPECT_EQ(Cost::parse("12.5")->exact(), "12.50");
    EXPECT_EQ(Cost::parse("0.000000000000000000001")->exact(), "0.000000000000000000001");
    EXPECT_FALSE(Cost::parse("0.0000000000000000000001").has_value());  // 22 places
    EXPECT_FALSE(Cost::parse("-1").has_value());
    EXPECT_FALSE(Cost::parse("1e3").has_value());
    EXPECT_FALSE(Cost::parse(".5").has_value());
    EXPECT_EQ(Cost::parse("1.005")->rounded(2), "1.00");
    EXPECT_EQ(Cost::parse("1.015")->rounded(2), "1.02");
    EXPECT_EQ(Cost::parse("1.025")->rounded(2), "1.02");
    EXPECT_EQ(Cost::parse("1.0251")->rounded(2), "1.03");
    EXPECT_EQ(Cost::parse("7")->rounded(0), "7");
    EXPECT_EQ(Cost::parse("7")->exact(0), "7");
    EXPECT_EQ(Cost::from_units(0, 5).divide_rounded(2), Cost::from_units(0, 2));
    EXPECT_EQ(Cost::from_units(0, 7).divide_rounded(2), Cost::from_units(0, 4));
    EXPECT_EQ(Cost::from_units(0, 7).divide_rounded(0), Cost::from_units(0, 7));
    Cost big = Cost::from_units(~0ull, ~0ull);
    EXPECT_FALSE(big.add(Cost::from_units(0, 1)));
    EXPECT_EQ(big, Cost::from_units(~0ull, ~0ull));
    const auto [share, remainder] = Cost::from_units(0, 10).scale(1, 3);
    EXPECT_EQ(share, Cost::from_units(0, 3));
    EXPECT_EQ(remainder, 1u);
    // A share of a 128-bit amount.
    const auto [half, r2] = Cost::from_units(1, 0).scale(1, 2);
    EXPECT_EQ(half, Cost::from_units(0, 1ull << 63));
    EXPECT_EQ(r2, 0u);
}

PriceSheet sheet() {
    auto parsed = PriceSheet::parse_json(R"({"version": "test-1", "currency": "USD", "rates": {
        "cpu_second": "0.0000134", "io_read_gb": "0.01", "io_write_gb": "0.02",
        "io_write_million_ops": "0.5", "net_tx_gb": "0.09",
        "prompt_million_tokens": "0.15", "completion_million_tokens": "0.60"}})");
    if (const auto* e = std::get_if<std::string>(&parsed)) {
        ADD_FAILURE() << *e;
        return {};
    }
    return std::get<PriceSheet>(parsed);
}

TEST(FinOpsPricing, PricesAreExactPerQuantum) {
    const PriceSheet s = sheet();
    Usage u;
    u[Metric::prompt_tokens] = 1;
    EXPECT_EQ(price(u, s).total.exact(), "0.00000015");
    u = {};
    u[Metric::cpu_ns] = 1;
    EXPECT_EQ(price(u, s).total.exact(), "0.0000000000000134");
    EXPECT_EQ(price(u, s).total.rounded(12), "0.000000000000");
    u = {};
    u[Metric::cpu_ns] = 3'600'000'000'000;  // one vCPU-hour
    u[Metric::completion_tokens] = 1'000'000;
    u[Metric::io_write_bytes] = 500'000'000;
    u[Metric::io_read_ops] = 1'000'000;      // no rate: free
    const Bill b = price(u, s);
    ASSERT_EQ(b.lines.size(), 3u);
    EXPECT_EQ(b.lines[0].metric, Metric::cpu_ns);
    EXPECT_EQ(b.lines[0].cost.exact(), "0.04824");
    EXPECT_EQ(b.lines[1].cost.exact(), "0.01");
    EXPECT_EQ(b.lines[2].cost.exact(), "0.60");
    EXPECT_EQ(b.total.exact(), "0.65824");
    EXPECT_FALSE(b.overflow);
    u = {};
    u[Metric::completion_tokens] = ~0ull;
    PriceSheet expensive = s;
    expensive.set_rate(Metric::completion_tokens, Rate{~0ull, 0});
    EXPECT_TRUE(price(u, expensive).overflow);
}

TEST(FinOpsPricing, CostOfSumsEqualsSumOfCosts) {
    const PriceSheet s = sheet();
    std::mt19937_64 rng(44);
    for (int i = 0; i < 500; ++i) {
        Usage a;
        Usage b;
        for (std::size_t m = 0; m < kMetricCount; ++m) {
            a.values[m] = rng() >> 24;
            b.values[m] = rng() >> 24;
        }
        Cost sum = price(a, s).total;
        ASSERT_TRUE(sum.add(price(b, s).total));
        ASSERT_EQ(sum, price(a + b, s).total) << i;
    }
}

TEST(FinOpsPricing, PriceSheetsAreStrict) {
    auto error = [](std::string_view json) {
        auto r = PriceSheet::parse_json(json);
        return std::holds_alternative<std::string>(r) ? std::get<std::string>(r) : std::string("<accepted>");
    };
    EXPECT_NE(error(R"({"currency": "USD", "extra": 1})").find("unknown key"), std::string::npos);
    EXPECT_NE(error(R"({"rates": {"gpu_hour": "1"}})").find("unknown rate"), std::string::npos);
    EXPECT_NE(error(R"({"rates": {"cpu_second": "-1"}})").find("non-negative"), std::string::npos);
    EXPECT_NE(error(R"({"rates": {"cpu_second": 1}})").find("decimal string"), std::string::npos);
    EXPECT_NE(error(R"({"rates": {"cpu_second": "0.0000000000001"}})").find("12 fractional"), std::string::npos);
    EXPECT_EQ(error(R"({"rates": {"prompt_million_tokens": "0.000000000000001"}})"), "<accepted>");
    EXPECT_NE(error(R"({"rates": {"prompt_million_tokens": "1e-3"}})").find("non-negative"), std::string::npos);
    EXPECT_NE(error(R"({"currency": "usd"})").find("ISO 4217"), std::string::npos);
    EXPECT_NE(error("[").find("price sheet"), std::string::npos);
}

// ---------------------------------------------------------------------------------- economics

TEST(FinOpsEconomics, UnattributedCostIsAllocatedExactlyByCpu) {
    Collector collector;
    for (int i = 0; i < 3; ++i) {
        TransactionScope tx(&collector, "agent.turn", "a" + std::to_string(i), "acme");
        spin(6 * kMs);
        charge(Metric::prompt_tokens, 1000);
    }
    {
        TransactionScope tx(&collector, "agent.turn", "g", "globex");
        spin(3 * kMs);
        charge(Metric::completion_tokens, 333);
    }
    collector.charge_unattributed("model.weights", Metric::io_read_bytes, 777'777'777);
    collector.charge_unattributed("compaction", Metric::io_write_bytes, 123'456'789);
    const EconomicsReport r = economics(collector, sheet());
    ASSERT_EQ(r.tenants.size(), 2u);
    const TenantEconomics& acme = r.tenants[0];
    const TenantEconomics& globex = r.tenants[1];
    EXPECT_EQ(acme.tenant, "acme");
    EXPECT_EQ(acme.roots, 3u);
    EXPECT_EQ(acme.direct[Metric::prompt_tokens], 3000u);
    // Shares add up to the unattributed cost to the last 10^-21.
    Cost allocated = acme.allocated_cost;
    ASSERT_TRUE(allocated.add(globex.allocated_cost));
    EXPECT_EQ(allocated, r.unattributed_cost);
    EXPECT_TRUE(r.unallocated_cost.zero());
    EXPECT_GT(acme.allocated_cost, globex.allocated_cost);  // more CPU, bigger share
    Cost loaded = acme.direct_cost;
    loaded.add(acme.allocated_cost);
    EXPECT_EQ(loaded, acme.fully_loaded);
    EXPECT_EQ(acme.per_root, acme.fully_loaded.divide_rounded(3));
    // The total is direct + unattributed, and equals pricing all usage at once.
    const CollectorSnapshot snap = collector.snapshot();
    EXPECT_EQ(r.total_cost, price(snap.total(true), sheet()).total);
    // 777,777,777 B read at 0.01/GB + 123,456,789 B written at 0.02/GB.
    EXPECT_EQ(r.unattributed_cost.exact(), "0.01024691355");
    EXPECT_LE(r.attributed_cpu_ns, r.process_cpu_ns);
    EXPECT_NE(r.coverage().find('%'), std::string::npos);
    ASSERT_EQ(r.rows.size(), 2u);
    EXPECT_EQ(r.rows[0].per_transaction, r.rows[0].self_cost.divide_rounded(3));
}

TEST(FinOpsEconomics, WithoutAnyCpuTheSharedCostStaysUnallocated) {
    Collector collector;
    collector.charge_unattributed("compaction", Metric::io_write_bytes, 1'000'000'000);
    const EconomicsReport r = economics(collector, sheet());
    EXPECT_EQ(r.unallocated_cost.exact(), "0.02");
    EXPECT_TRUE(r.tenants.empty());
    EXPECT_EQ(r.total_cost.exact(), "0.02");
}

TEST(FinOpsExport, JsonLinesTextAndPrometheus) {
    Collector collector;
    {
        TransactionScope tx(&collector, "rpc", "treasury.Transfer", "a\"cme\\x");
        charge(Metric::net_tx_bytes, 1'000'000'000);
        tx.set_outcome("ok");
    }
    const TransactionRecord rec = collector.recent().at(0);
    const std::string line = to_json(rec, sheet());
    EXPECT_EQ(line.find('\n'), std::string::npos);
    const contracts::DocumentResult doc = contracts::parse_json(line);
    ASSERT_TRUE(doc.root.has_value());
    EXPECT_EQ(doc.root->find("tenant")->as_string(), "a\"cme\\x");
    EXPECT_EQ(doc.root->find("outcome")->as_string(), "ok");
    EXPECT_EQ(doc.root->find("self")->find("net_tx_bytes")->as_integer(), 1'000'000'000);
    const std::string self_cost = doc.root->find("cost")->find("self")->as_string();
    EXPECT_EQ(self_cost.substr(0, 4), "0.09");  // 1 GB out + a few ns of CPU

    const std::string prom = prometheus(collector, sheet());
    EXPECT_NE(prom.find("# TYPE blackbox_finops_usage_total counter"), std::string::npos);
    EXPECT_NE(prom.find(R"(blackbox_finops_transactions_total{tenant="a\"cme\\x",kind="rpc"} 1)"), std::string::npos)
        << prom;
    EXPECT_NE(prom.find(R"(metric="net_tx_bytes"} 1000000000)"), std::string::npos);
    EXPECT_NE(prom.find("blackbox_finops_live_transactions 0"), std::string::npos);

    const EconomicsReport report = economics(collector, sheet());
    const contracts::DocumentResult rdoc = contracts::parse_json(to_json(report));
    ASSERT_TRUE(rdoc.root.has_value());
    EXPECT_EQ(rdoc.root->find("currency")->as_string(), "USD");
    EXPECT_EQ(rdoc.root->find("rows")->items().size(), 1u);
    const std::string text = to_text(report);
    EXPECT_NE(text.find("unit economics (USD, price sheet test-1)"), std::string::npos);
    EXPECT_NE(text.find("cpu coverage:"), std::string::npos);
}

// ---------------------------------------------------------------------------------- I/O decorators

TEST(FinOpsIo, DatabaseRedoLogBytesAreChargedExactly) {
    Collector collector;
    auto raw = std::make_shared<storage::MemoryLogStorage>();
    MeteredLogStorage log(raw, &collector, "db.redo");
    storage::sql::DatabaseOptions options;
    options.log = &log;
    options.sync_commits = true;
    auto opened = storage::sql::Database::open(options);
    ASSERT_TRUE(opened.ok());
    auto db = std::move(opened).value();
    auto session = db->connect();
    ASSERT_TRUE(session->execute("CREATE TABLE t (id INT PRIMARY KEY, v TEXT)").ok());  // unscoped
    std::uint64_t before = 0;
    ASSERT_FALSE(raw->size(before));
    std::optional<TransactionRecord> record;
    {
        TransactionScope tx(&collector, "sql", "insert", "acme");
        ASSERT_TRUE(session->execute("INSERT INTO t VALUES (1, 'hello'), (2, 'world')").ok());
        record = tx.finish();
    }
    std::uint64_t after = 0;
    ASSERT_FALSE(raw->size(after));
    ASSERT_GT(after, before);
    EXPECT_EQ(record->self[Metric::io_write_bytes], after - before);
    EXPECT_GE(record->self[Metric::io_write_ops], 1u);
    EXPECT_GE(record->self[Metric::io_syncs], 1u);
    // The DDL ran outside any transaction: charged to the account.
    const CollectorSnapshot s = collector.snapshot();
    EXPECT_EQ(s.unattributed.at("db.redo")[Metric::io_write_bytes], before);
    // Reads are charged too, with the bytes actually returned.
    std::vector<std::byte> buffer(after + 100);
    std::size_t read = 0;
    {
        TransactionScope tx(&collector, "replay", "scan");
        ASSERT_FALSE(log.read_at(0, buffer, read));
        record = tx.finish();
    }
    EXPECT_EQ(read, after);
    EXPECT_EQ(record->self[Metric::io_read_bytes], after);
    EXPECT_EQ(record->self[Metric::io_read_ops], 1u);
}

TEST(FinOpsIo, FileSystemAndPageStoreDecorators) {
    Collector collector;
    storage::lsm::MemoryFileSystem memory;
    MeteredFileSystem fs(memory, &collector, "lsm");
    std::shared_ptr<storage::LogStorage> file;
    ASSERT_FALSE(fs.open("a.sst", true, file));
    const std::vector<std::byte> data(1000, std::byte{7});
    std::optional<TransactionRecord> record;
    {
        TransactionScope tx(&collector, "flush", "a.sst");
        ASSERT_FALSE(file->write_at(0, data));
        ASSERT_FALSE(file->write_at(1000, data));
        ASSERT_FALSE(file->sync());
        record = tx.finish();
    }
    EXPECT_EQ(record->self[Metric::io_write_bytes], 2000u);
    EXPECT_EQ(record->self[Metric::io_write_ops], 2u);
    EXPECT_EQ(record->self[Metric::io_syncs], 1u);
    EXPECT_EQ(memory.bytes_written(), 2000u);
    EXPECT_TRUE(fs.exists("a.sst"));
    // A write the device refuses moved no bytes and is not billed.
    memory.set_write_budget(0);
    {
        TransactionScope tx(&collector, "flush", "full-disk");
        EXPECT_TRUE(file->write_at(2000, data));
        record = tx.finish();
    }
    EXPECT_EQ(record->self[Metric::io_write_bytes], 0u);
    EXPECT_EQ(record->self[Metric::io_write_ops], 0u);
    memory.set_write_budget(-1);

    storage::MemoryPageStore pages;
    MeteredPageStore metered(pages, &collector, "pages");
    storage::PageId id = 0;
    ASSERT_FALSE(metered.allocate_page(id));
    std::vector<std::byte> page(storage::kPageSize, std::byte{1});
    {
        TransactionScope tx(&collector, "checkpoint", "p");
        ASSERT_FALSE(metered.write_page(id, storage::ConstPageSpan(page.data(), storage::kPageSize)));
        ASSERT_FALSE(metered.read_page(id, storage::PageSpan(page.data(), storage::kPageSize)));
        record = tx.finish();
    }
    EXPECT_EQ(record->self[Metric::io_write_bytes], storage::kPageSize);
    EXPECT_EQ(record->self[Metric::io_read_bytes], storage::kPageSize);
}

TEST(FinOpsIo, StreamedWeightsAreChargedToTheirAccount) {
    const std::filesystem::path dir = std::filesystem::temp_directory_path() / "bb_finops_stream";
    std::filesystem::create_directories(dir);
    runtime::ModelConfig c;
    c.vocab = 64;
    c.dim = 32;
    c.layers = 3;
    c.heads = 4;
    c.kv_heads = 2;
    c.ffn = 64;
    c.max_context = 32;
    runtime::write_synthetic_model(dir / "m.safetensors", c, runtime::DType::F32, 3);
    {
        const runtime::SafetensorsFile file = runtime::SafetensorsFile::open(dir / "m.safetensors");
        Collector collector;
        runtime::AsyncFileReader reader = runtime::AsyncFileReader::open(dir / "m.safetensors", {});
        MeteredBlockReader metered(reader, &collector, "model.weights");
        auto weights = std::make_unique<runtime::StreamedWeights>(file, c, metered, runtime::StreamingConfig{});
        runtime::KvCacheConfig k;
        k.layers = c.layers;
        k.kv_heads = c.kv_heads;
        k.head_dim = c.head_dim();
        k.block_tokens = 8;
        k.num_blocks = 16;
        k.max_sequences = 1;
        k.max_blocks_per_sequence = 4;
        runtime::PagedKvCache cache(k);
        runtime::Transformer model(c, file, cache, nullptr, 8);
        runtime::SeqId seq = 0;
        ASSERT_FALSE(cache.create(seq));
        std::vector<float> logits(c.vocab);
        const std::uint32_t prompt[] = {1, 2, 3, 4};
        {
            TransactionScope tx(&collector, "inference", "prefill", "acme");
            ASSERT_FALSE(model.forward(seq, prompt, *weights, logits));
            charge(Metric::prompt_tokens, 4);
        }
        weights.reset();  // joins the loader thread: every read it issued has been charged
        const CollectorSnapshot s = collector.snapshot();
        // The loader thread works for no transaction: the bytes land on the account, exactly.
        ASSERT_TRUE(s.unattributed.contains("model.weights"));
        EXPECT_EQ(s.unattributed.at("model.weights")[Metric::io_read_bytes], reader.bytes_read());
        EXPECT_GT(reader.bytes_read(), 0u);
        EXPECT_EQ(s.finished_self[Metric::prompt_tokens], 4u);
        EXPECT_GT(s.finished_self[Metric::cpu_ns], 0u);
    }
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
}

}  // namespace
