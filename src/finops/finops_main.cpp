// bb-finops: price sheets, ad-hoc pricing, and a live unit-economics demo on the real stack.
//
//   bb-finops prices FILE
//       Validates a price sheet and prints its rates.
//   bb-finops price FILE metric=N [metric=N ...]
//       Prices a usage vector exactly (metrics: cpu_ns, io_read_bytes, ..., completion_tokens).
//   bb-finops demo [--prices FILE] [--turns N] [--threads N] [--stream] [--prometheus] [--json FILE]
//       Builds a synthetic bb-lm checkpoint and an enterprise world (two tenants, policy,
//       NL-to-SQL, metered redo log), runs agent turns on bb-runtime inference over a thread
//       pool plus governed tool calls, streams one priced JSON line per finished transaction
//       (--stream), and prints the unit-economics report (and Prometheus exposition).
//
// Exit status: 0 ok, 1 runtime failure, 2 usage or input error.

#include "blackbox/agent/bridge.hpp"
#include "blackbox/agent/enterprise.hpp"
#include "blackbox/finops/finops.hpp"
#include "blackbox/policy/credentials.hpp"
#include "blackbox/policy/sql_guard.hpp"
#include "blackbox/runtime/thread_pool.hpp"
#include "blackbox/runtime/transformer.hpp"

#include <exception>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <mutex>
#include <sstream>
#include <string>
#include <vector>

namespace {

using namespace blackbox;

int usage() {
    std::cerr << "usage: bb-finops prices FILE\n"
                 "       bb-finops price FILE metric=N [metric=N ...]\n"
                 "       bb-finops demo [--prices FILE] [--turns N] [--threads N] [--stream] [--prometheus] "
                 "[--json FILE]\n";
    return 2;
}

std::optional<finops::PriceSheet> load_prices(const std::string& path) {
    std::ifstream in(path, std::ios::binary);
    if (!in) {
        std::cerr << "bb-finops: cannot open " << path << "\n";
        return std::nullopt;
    }
    std::ostringstream text;
    text << in.rdbuf();
    auto parsed = finops::PriceSheet::parse_json(text.str());
    if (const auto* e = std::get_if<std::string>(&parsed)) {
        std::cerr << "bb-finops: " << path << ": " << *e << "\n";
        return std::nullopt;
    }
    return std::get<finops::PriceSheet>(std::move(parsed));
}

/// The reference sheet shipped in finops/prices/reference.json.
finops::PriceSheet reference_prices() {
    auto parsed = finops::PriceSheet::parse_json(R"({"version": "reference-2026-12", "currency": "USD", "rates": {
        "cpu_second": "0.0000134", "io_read_gb": "0.0004", "io_write_gb": "0.0012",
        "io_read_million_ops": "0.20", "io_write_million_ops": "1.00", "io_million_syncs": "2.00",
        "net_rx_gb": "0.00", "net_tx_gb": "0.09",
        "prompt_million_tokens": "0.15", "completion_million_tokens": "0.60"}})");
    return std::get<finops::PriceSheet>(std::move(parsed));
}

bool parse_count(const std::string& text, std::uint64_t& out) {
    if (text.empty() || text.size() > 19 || text.find_first_not_of("0123456789") != std::string::npos) {
        return false;
    }
    out = std::stoull(text);
    return true;
}

int cmd_prices(const std::vector<std::string>& args) {
    if (args.size() != 2) {
        return usage();
    }
    const auto sheet = load_prices(args[1]);
    if (!sheet) {
        return 2;
    }
    std::cout << "price sheet " << (sheet->version.empty() ? "-" : sheet->version) << " (" << sheet->currency << ")\n";
    for (std::size_t i = 0; i < finops::kMetricCount; ++i) {
        const auto m = static_cast<finops::Metric>(i);
        const auto& rate = sheet->rate(m);
        std::cout << "  " << finops::PriceSheet::rate_key(m) << ": " << (rate ? rate->to_string() : "free") << "\n";
    }
    return 0;
}

int cmd_price(const std::vector<std::string>& args) {
    if (args.size() < 3) {
        return usage();
    }
    const auto sheet = load_prices(args[1]);
    if (!sheet) {
        return 2;
    }
    finops::Usage u;
    for (std::size_t i = 2; i < args.size(); ++i) {
        const std::size_t eq = args[i].find('=');
        const auto metric = eq == std::string::npos ? std::nullopt : finops::parse_metric(args[i].substr(0, eq));
        std::uint64_t n = 0;
        if (!metric || !parse_count(args[i].substr(eq + 1), n)) {
            std::cerr << "bb-finops: expected metric=N, got \"" << args[i] << "\"\n";
            return 2;
        }
        u[*metric] += n;
    }
    const finops::Bill bill = finops::price(u, *sheet);
    for (const finops::CostLine& line : bill.lines) {
        std::cout << finops::metric_name(line.metric) << " " << line.units << " -> " << line.cost.exact() << " "
                  << sheet->currency << "\n";
    }
    std::cout << "total " << bill.total.exact() << " " << sheet->currency << (bill.overflow ? " (OVERFLOW)" : "")
              << "\n";
    return bill.overflow ? 1 : 0;
}

constexpr std::string_view kDemoPolicy = R"json({
  "version": "finops-demo-1",
  "roles": {
    "buyer": {
      "grants": [
        {"actions": ["tool.invoke"], "resources": ["tool/*"]},
        {"actions": ["db.select"], "resources": ["table/suppliers", "table/cost_rates", "table/purchase_orders"]},
        {"actions": ["db.insert"], "resources": ["table/purchase_orders"]}
      ],
      "approval_limits": {"USD": "10000.00"}
    },
    "agent.procurement": {"grants": [{"actions": ["tool.invoke"], "resources": ["tool/*"]}]}
  },
  "financial": {"actions": ["tool.invoke", "db.insert"]}
})json";

std::vector<std::string> default_specials() {
    std::vector<std::string> names = {
        "<|pad|>",       "<|begin_of_text|>", "<|end_of_text|>",  "<|system|>", "<|user|>",
        "<|assistant|>", "<|tool|>",          "<|end_of_turn|>",  "<|tool_call|>", "<|/tool_call|>",
        "<|tool_sep|>",  "<|tool_result|>",   "<|/tool_result|>", "<|tools|>",  "<|/tools|>",
    };
    for (std::size_t i = names.size(); i < 64; ++i) {
        names.push_back("<|reserved_" + std::to_string(i) + "|>");
    }
    return names;
}

int cmd_demo(const std::vector<std::string>& args) {
    finops::PriceSheet sheet = reference_prices();
    std::uint64_t turns = 3;
    std::uint64_t threads = 4;
    bool stream = false;
    bool prom = false;
    std::string json_path;
    for (std::size_t i = 1; i < args.size(); ++i) {
        const std::string& a = args[i];
        if (a == "--prices" && i + 1 < args.size()) {
            auto s = load_prices(args[++i]);
            if (!s) {
                return 2;
            }
            sheet = std::move(*s);
        } else if (a == "--turns" && i + 1 < args.size() && parse_count(args[i + 1], turns) && turns >= 1 &&
                   turns <= 1000) {
            ++i;
        } else if (a == "--threads" && i + 1 < args.size() && parse_count(args[i + 1], threads) && threads >= 1 &&
                   threads <= 256) {
            ++i;
        } else if (a == "--stream") {
            stream = true;
        } else if (a == "--prometheus") {
            prom = true;
        } else if (a == "--json" && i + 1 < args.size()) {
            json_path = args[++i];
        } else {
            return usage();
        }
    }

    namespace sql = storage::sql;
    finops::Collector collector;
    std::mutex out_mutex;
    if (stream) {
        collector.add_listener([&](const finops::TransactionRecord& r) {
            const std::string line = finops::to_json(r, sheet);
            const std::lock_guard lock(out_mutex);
            std::cout << line << "\n" << std::flush;
        });
    }

    // Storage: a database whose redo log is metered (sync on commit, so syncs are real too).
    auto redo = std::make_shared<storage::MemoryLogStorage>();
    finops::MeteredLogStorage log(redo, &collector, "db.redo");
    sql::DatabaseOptions options;
    options.log = &log;
    options.sync_commits = true;
    auto opened = sql::Database::open(options);
    if (!opened.ok()) {
        std::cerr << "bb-finops: database: " << opened.error().message << "\n";
        return 1;
    }
    auto db = std::move(opened).value();
    {
        auto admin = db->connect();
        std::vector<std::string> setup = agent::enterprise_schema();
        setup.emplace_back("INSERT INTO suppliers VALUES (1, 'acme', 'Acme Steel', 'approved', 'DE'), "
                           "(2, 'globex', 'Globex Metals', 'approved', 'US')");
        setup.emplace_back("INSERT INTO cost_rates VALUES (1, 'acme', 'BOLT-M8', 'M8 bolt', 1, 0.25, 'USD'), "
                           "(2, 'globex', 'BOLT-M8', 'M8 bolt', 2, 0.21, 'USD')");
        for (const std::string& s : setup) {
            if (auto r = admin->execute(s); !r.ok()) {
                std::cerr << "bb-finops: setup: " << r.error().message << "\n";
                return 1;
            }
        }
    }

    // Policy, identity, NL-to-SQL.
    auto parsed = policy::PolicySet::parse_json(kDemoPolicy);
    policy::PolicyEngine engine(std::get<std::shared_ptr<const policy::PolicySet>>(parsed));
    policy::CredentialAuthority authority("k1");
    authority.add_key("k1", std::vector<std::byte>(32, std::byte{0x42}));
    auto catalog = std::make_shared<policy::TableResourceCatalog>();
    for (policy::TableResource& r : agent::enterprise_table_resources()) {
        catalog->add(std::move(r));
    }
    nl2sql::Compiler compiler(db->catalog(), agent::enterprise_annotations(), agent::enterprise_data_security());
    agent::ToolRegistry tools;
    agent::register_enterprise_tools(tools, agent::EnterpriseToolsConfig{&compiler, &db->catalog(), 50});

    // Model: a synthetic bb-lm checkpoint on the real runtime, on a thread pool.
    const std::filesystem::path dir =
        std::filesystem::temp_directory_path() / ("bb-finops-demo-" + std::to_string(finops::monotonic_ns()));
    std::filesystem::create_directories(dir);
    agent::Tokenizer tok(default_specials(), {}, agent::Normalization::nfc);
    runtime::ModelConfig mc;
    mc.vocab = tok.vocab_size();
    mc.dim = 256;
    mc.layers = 4;
    mc.heads = 8;
    mc.kv_heads = 4;
    mc.ffn = 768;
    mc.max_context = 4096;
    mc.tie_embeddings = true;
    runtime::write_synthetic_model(dir / "model.safetensors", mc, runtime::DType::BF16, 44);
    int status = 0;
    {
        runtime::ThreadPool pool(static_cast<unsigned>(threads));
        agent::RuntimeLanguageModel model(dir / "model.safetensors", &pool);
        agent::BridgeServices services{engine, authority, *db, catalog, nullptr, nullptr, policy::system_now_ms};
        services.finops = &collector;
        agent::BridgeLimits limits;
        limits.max_new_tokens = 32;
        limits.max_turns = 2;
        agent::AgentBridge bridge(model, tok, std::move(tools), services, limits);

        auto issue = [&](std::string subject, std::string tenant, std::vector<std::string> roles) {
            policy::Principal p;
            p.subject = std::move(subject);
            p.tenant = std::move(tenant);
            p.roles = std::move(roles);
            p.clearance = policy::Sensitivity::confidential;
            p.mfa = true;
            p.not_before_ms = policy::system_now_ms() - 60'000;
            p.expires_ms = policy::system_now_ms() + 3'600'000;
            return std::get<std::string>(authority.issue(p));
        };
        struct Tenant {
            std::string name;
            std::unique_ptr<agent::AgentSession> session;
        };
        std::vector<Tenant> tenants;
        for (const auto& [user, tenant] : {std::pair{"user:ann", "acme"}, std::pair{"user:gil", "globex"}}) {
            auto s = bridge.open_session(issue(user, tenant, {"buyer"}),
                                         issue(std::string("agent:") + tenant, tenant, {"agent.procurement"}),
                                         std::string(tenant) + "-session");
            if (const auto* e = std::get_if<std::string>(&s)) {
                std::cerr << "bb-finops: session: " << *e << "\n";
                return 1;
            }
            tenants.push_back({tenant, std::move(std::get<std::unique_ptr<agent::AgentSession>>(s))});
        }
        for (std::uint64_t t = 0; t < turns; ++t) {
            for (Tenant& tenant : tenants) {
                // A model turn (real inference), then the tool calls of a procurement workflow.
                (void)tenant.session->send("What would 400 M8 bolts cost us, and can you order them?");
                (void)tenant.session->mediate({"sql.query", R"({"question":"show suppliers"})"},
                                              "q" + std::to_string(t));
                (void)tenant.session->mediate(
                    {"procurement.create_purchase_order",
                     R"({"currency":"USD","justification":"restock for the Q1 build","quantity":400,"sku":"BOLT-M8","supplier_id":)" +
                         std::string(tenant.name == "acme" ? "1" : "2") + "}"},
                    "po" + std::to_string(t));
            }
        }
        const finops::EconomicsReport report = finops::economics(collector, sheet);
        {
            const std::lock_guard lock(out_mutex);
            std::cout << (stream ? "\n" : "") << finops::to_text(report);
            if (prom) {
                std::cout << "\n" << finops::prometheus(collector, sheet);
            }
        }
        if (!json_path.empty()) {
            std::ofstream out(json_path, std::ios::binary);
            out << finops::to_json(report) << "\n";
            if (!out) {
                std::cerr << "bb-finops: cannot write " << json_path << "\n";
                status = 1;
            }
        }
        if (report.overflow) {
            status = 1;
        }
    }
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
    return status;
}

}  // namespace

int main(int argc, char** argv) {
    const std::vector<std::string> args(argv + 1, argv + argc);
    if (args.empty()) {
        return usage();
    }
    try {
        if (args[0] == "prices") {
            return cmd_prices(args);
        }
        if (args[0] == "price") {
            return cmd_price(args);
        }
        if (args[0] == "demo") {
            return cmd_demo(args);
        }
    } catch (const std::exception& e) {
        std::cerr << "bb-finops: " << e.what() << "\n";
        return 1;
    }
    return usage();
}
