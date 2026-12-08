// `blackbox nse`: the NSE end-of-day demo on the CloudCaisson stack.

#include "commands.hpp"

#include "blackbox/adapters/formats.hpp"
#include "blackbox/adapters/nse_platform.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <map>
#include <memory>
#include <optional>
#include <ostream>
#include <random>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

namespace blackbox::cli {

namespace {

namespace nse = adapters::nse;
namespace json = adapters::json;

constexpr std::string_view kDefaultState = "data/nse-state";
constexpr std::string_view kConstituents = "ind_nifty500list.csv";

struct NseArgs {
    std::string sub;
    std::vector<std::string> positionals;
    std::map<std::string, std::string, std::less<>> values;
    bool json{false};
    bool reject{false};
};

constexpr std::array<std::string_view, 8> kValueOptions{"--state", "--secret-file", "--at",   "--sectors",
                                                        "--token", "--user",        "--approval", "--from"};

int usage(const Streams& streams, const std::string& message) {
    streams.err << "blackbox nse: " << message << "\nRun 'blackbox help nse' for usage.\n";
    return kExitUsage;
}

std::optional<std::string> read_file(const std::filesystem::path& path) {
    std::ifstream in(path, std::ios::binary);
    if (!in) {
        return std::nullopt;
    }
    return std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
}

std::filesystem::path state_dir(const NseArgs& a) {
    const auto it = a.values.find("--state");
    return std::filesystem::path(it != a.values.end() ? it->second : std::string(kDefaultState));
}

/// --at: a fixed clock (ISO 8601 with offset), used for reproducible resets and loads.
std::optional<nse::Clock> clock_of(const NseArgs& a, const Streams& streams, bool& bad) {
    const auto it = a.values.find("--at");
    if (it == a.values.end()) {
        return std::nullopt;
    }
    const auto t = adapters::Timestamp::parse_iso8601(it->second);
    if (!t) {
        streams.err << "blackbox nse: --at needs an ISO 8601 time with an offset, e.g. 2026-12-07T15:30:00+05:30\n";
        bad = true;
        return std::nullopt;
    }
    const std::int64_t ms = t->unix_ms();
    return nse::Clock([ms] { return ms; });
}

std::unique_ptr<nse::Platform> open_platform(const NseArgs& a, const Streams& streams) {
    bool bad = false;
    auto clock = clock_of(a, streams, bad);
    if (bad) {
        return nullptr;
    }
    std::string error;
    auto platform = nse::Platform::open(state_dir(a), clock ? *clock : nse::Clock{}, error);
    if (!platform) {
        streams.err << "blackbox nse: " << error << '\n';
    }
    return platform;
}

/// The principal for --token, or for --user (a demo convenience that looks the token up in
/// users.json; it is verified exactly like a presented token).
std::optional<policy::Principal> principal(const NseArgs& a, const nse::Platform& platform, const Streams& streams) {
    std::string token;
    if (const auto t = a.values.find("--token"); t != a.values.end()) {
        token = t->second;
    } else if (const auto u = a.values.find("--user"); u != a.values.end()) {
        for (const nse::DemoUser& user : platform.users()) {
            if (user.name == u->second || user.subject == u->second) {
                token = user.token;
            }
        }
        if (token.empty()) {
            streams.err << "blackbox nse: no demo user '" << u->second << "'\n";
            return std::nullopt;
        }
    } else {
        streams.err << "blackbox nse: say who is asking with --token <credential> or --user <name>\n";
        return std::nullopt;
    }
    std::string error;
    auto who = platform.authenticate(token, error);
    if (!who) {
        streams.err << "blackbox nse: " << error << '\n';
    }
    return who;
}

std::string pad(const std::string& s, std::size_t width, bool right) {
    // Width in code points, so INR/Indian text lines up.
    std::size_t cps = 0;
    for (const char c : s) {
        cps += (static_cast<unsigned char>(c) & 0xC0) != 0x80 ? 1 : 0;
    }
    const std::string fill(width > cps ? width - cps : 0, ' ');
    return right ? fill + s : s + fill;
}

void print_table(const nse::Answer& a, std::ostream& out) {
    std::vector<std::size_t> width(a.columns.size(), 0);
    std::vector<bool> numeric(a.columns.size(), true);
    for (std::size_t c = 0; c < a.columns.size(); ++c) {
        width[c] = a.columns[c].size();
    }
    for (const auto& row : a.rows) {
        for (std::size_t c = 0; c < row.size() && c < width.size(); ++c) {
            width[c] = std::max(width[c], row[c].text.size());
            const std::string& t = row[c].text;
            if (!row[c].masked && t != "NULL" &&
                t.find_first_not_of("0123456789.,-") != std::string::npos) {
                numeric[c] = false;
            }
        }
    }
    std::string line;
    std::string rule;
    for (std::size_t c = 0; c < a.columns.size(); ++c) {
        line += (c ? "  " : "  ") + pad(a.columns[c], width[c], numeric[c]);
        rule += (c ? "  " : "  ") + std::string(width[c], '-');
    }
    out << line << '\n' << rule << '\n';
    for (const auto& row : a.rows) {
        line.clear();
        for (std::size_t c = 0; c < row.size() && c < width.size(); ++c) {
            line += "  " + pad(row[c].text, width[c], numeric[c]);
        }
        out << line << '\n';
    }
    out << "  (" << a.rows.size() << " row" << (a.rows.size() == 1 ? "" : "s") << ")\n";
}

int cmd_reset(const NseArgs& a, const Streams& streams) {
    const auto secret_it = a.values.find("--secret-file");
    const std::filesystem::path secret_file =
        secret_it != a.values.end() ? std::filesystem::path(secret_it->second) : std::filesystem::path("data/demo-secret.hex");
    std::string secret;
    if (const auto text = read_file(secret_file)) {
        secret = *text;
        while (!secret.empty() && (secret.back() == '\n' || secret.back() == '\r' || secret.back() == ' ')) {
            secret.pop_back();
        }
    } else {
        // First run on this machine: a fresh random secret, kept (git-ignored) so every later
        // reset reproduces the same keys and credentials.
        std::random_device rd;
        static constexpr char kHex[] = "0123456789abcdef";
        for (int i = 0; i < 64; ++i) {
            secret += kHex[rd() & 0xF];
        }
        std::error_code ec;
        if (secret_file.has_parent_path()) {
            std::filesystem::create_directories(secret_file.parent_path(), ec);
        }
        std::ofstream out(secret_file, std::ios::binary);
        out << secret << '\n';
        if (!out) {
            streams.err << "blackbox nse: cannot write " << secret_file.string() << '\n';
            return kExitFailure;
        }
        streams.out << "Created a new demo secret in " << secret_file.string() << " (git-ignored; keep it local).\n";
    }
    bool bad = false;
    const auto clock = clock_of(a, streams, bad);
    if (bad) {
        return kExitUsage;
    }
    nse::ResetOptions options;
    options.state_dir = state_dir(a);
    options.secret = secret;
    options.as_of_ms = clock ? (*clock)()
                             : static_cast<std::int64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
                                                             std::chrono::system_clock::now().time_since_epoch())
                                                             .count());
    std::vector<nse::DemoUser> users;
    if (const auto error = nse::reset_state(options, users)) {
        streams.err << "blackbox nse reset: " << *error << '\n';
        return kExitFailure;
    }
    streams.out << "State reset in " << options.state_dir.string() << ".\n\nDemo users (credentials are local only; never commit them):\n";
    for (const nse::DemoUser& u : users) {
        std::string roles;
        for (const std::string& r : u.roles) {
            roles += (roles.empty() ? "" : ",") + r;
        }
        streams.out << "  " << pad(u.name, 9, false) << " " << pad(u.subject, 14, false) << " roles=" << roles
                    << "\n    token: " << u.token << '\n';
    }
    return kExitSuccess;
}

int cmd_load(const NseArgs& a, const Streams& streams) {
    if (a.positionals.empty()) {
        return usage(streams, "load needs at least one bhavcopy file or folder");
    }
    auto platform = open_platform(a, streams);
    if (!platform) {
        return kExitFailure;
    }
    std::vector<std::filesystem::path> files;
    std::optional<std::filesystem::path> sectors_file;
    if (const auto it = a.values.find("--sectors"); it != a.values.end()) {
        sectors_file = it->second;
    }
    for (const std::string& p : a.positionals) {
        const std::filesystem::path path(p);
        std::error_code ec;
        if (std::filesystem::is_directory(path, ec)) {
            for (const auto& entry : std::filesystem::directory_iterator(path, ec)) {
                const std::string name = entry.path().filename().string();
                const bool udiff = name.starts_with("BhavCopy_NSE_CM_") && name.ends_with(".csv");
                const bool legacy = name.starts_with("cm") && name.ends_with("bhav.csv");
                if (entry.is_regular_file() && (udiff || legacy)) {
                    files.push_back(entry.path());
                }
            }
            if (!sectors_file && std::filesystem::exists(path / kConstituents)) {
                sectors_file = path / kConstituents;
            }
        } else if (std::filesystem::is_regular_file(path, ec)) {
            files.push_back(path);
        } else {
            streams.err << "blackbox nse load: no such file or folder: " << p << '\n';
            return kExitFailure;
        }
    }
    std::sort(files.begin(), files.end());
    if (files.empty()) {
        streams.err << "blackbox nse load: no bhavcopy files found\n";
        return kExitFailure;
    }
    adapters::Issues sector_issues;
    nse::SectorMap sectors;
    if (sectors_file) {
        const auto text = read_file(*sectors_file);
        if (!text) {
            streams.err << "blackbox nse load: cannot read " << sectors_file->string() << '\n';
            return kExitFailure;
        }
        sectors = nse::parse_constituents(*text, sectors_file->filename().string(), sector_issues);
        streams.out << "Sectors: " << sectors.by_symbol.size() << " symbols from " << sectors_file->filename().string()
                    << '\n';
        for (const adapters::Issue& i : sector_issues) {
            streams.err << "  " << adapters::to_string(i) << '\n';
        }
    } else {
        streams.out << "Sectors: no constituents list given; every security is " << nse::kUnclassified << ".\n";
    }
    bool failed = false;
    for (const auto& file : files) {
        const nse::LoadReport r = platform->load_file(file, sectors);
        streams.out << "  " << (r.trade_date ? r.trade_date->iso() : std::string("(no date)")) << "  "
                    << pad(std::string(nse::to_string(r.outcome)), 9, false) << " " << r.source;
        if (r.layout) {
            streams.out << "  [" << nse::to_string(*r.layout) << "] " << r.rows << " rows";
        }
        if (r.rejected_rows) {
            streams.out << ", " << r.rejected_rows << " rejected";
        }
        if (r.cdc_events) {
            streams.out << ", " << r.cdc_events << " CDC events";
        }
        streams.out << '\n';
        std::size_t shown = 0;
        for (const adapters::Issue& i : r.issues) {
            if (++shown > 10) {
                streams.err << "    ... " << (r.issues.size() - 10) << " more issues\n";
                break;
            }
            streams.err << "    " << adapters::to_string(i) << '\n';
        }
        failed = failed || r.outcome == nse::LoadReport::Outcome::rejected;
    }
    streams.out << nse::kSourceNotice << ".\n";
    return failed ? kExitFailure : kExitSuccess;
}

int cmd_ask(const NseArgs& a, const Streams& streams) {
    if (a.positionals.size() != 1) {
        return usage(streams, "ask takes one question (quote it)");
    }
    auto platform = open_platform(a, streams);
    if (!platform) {
        return kExitFailure;
    }
    const auto who = principal(a, *platform, streams);
    if (!who) {
        return kExitFailure;
    }
    const auto approval = a.values.find("--approval");
    const nse::Answer ans =
        platform->ask(*who, a.positionals.front(), approval != a.values.end() ? approval->second : std::string_view{});
    if (a.json) {
        json::Value doc = json::Value::object();
        doc.set("ok", json::Value::boolean(ans.ok))
            .set("question", json::Value::string(ans.question))
            .set("subject", json::Value::string(ans.subject))
            .set("intent", json::Value::string(ans.intent))
            .set("sql", json::Value::string(ans.sql));
        json::Value params = json::Value::array();
        for (const std::string& p : ans.parameters) {
            params.push(json::Value::string(p));
        }
        doc.set("parameters", std::move(params));
        json::Value cols = json::Value::array();
        for (const std::string& c : ans.columns) {
            cols.push(json::Value::string(c));
        }
        doc.set("columns", std::move(cols));
        json::Value rows = json::Value::array();
        for (const auto& row : ans.rows) {
            json::Value r = json::Value::array();
            for (const nse::Cell& c : row) {
                r.push(json::Value::string(c.text));
            }
            rows.push(std::move(r));
        }
        doc.set("rows", std::move(rows));
        json::Value notices = json::Value::array();
        for (const std::string& n : ans.notices) {
            notices.push(json::Value::string(n));
        }
        doc.set("notices", std::move(notices))
            .set("error", json::Value::string(ans.error))
            .set("ledger_index", json::Value::integer(static_cast<std::int64_t>(ans.ledger_index)))
            .set("source", json::Value::string(nse::kSourceNotice));
        streams.out << doc.dump() << '\n';
        return ans.ok ? kExitSuccess : kExitFailure;
    }
    std::string roles;
    for (const std::string& r : who->roles) {
        roles += (roles.empty() ? "" : ",") + r;
    }
    streams.out << "Q: " << ans.question << "\nAs: " << ans.subject << " (roles: " << roles << ")\n";
    if (!ans.intent.empty()) {
        streams.out << "Intent: " << ans.intent << '\n';
    }
    if (!ans.sql.empty()) {
        streams.out << "SQL: " << ans.sql << '\n';
        if (!ans.parameters.empty()) {
            std::string list;
            for (std::size_t i = 0; i < ans.parameters.size(); ++i) {
                list += (i ? ", " : "") + std::string("$") + std::to_string(i + 1) + " = " + ans.parameters[i];
            }
            streams.out << "Parameters: " << list << '\n';
        }
    }
    if (ans.ok) {
        streams.out << '\n';
        print_table(ans, streams.out);
        streams.out << '\n';
        for (const std::string& n : ans.notices) {
            streams.out << "Note: " << n << '\n';
        }
    } else {
        streams.out << "\nRefused: " << ans.error << '\n' << "Note: " << nse::kSourceNotice << ".\n";
    }
    streams.out << "Audit: ledger entry #" << ans.ledger_index << " (query.run, " << (ans.ok ? "permit" : "refused")
                << ")\n";
    return ans.ok ? kExitSuccess : kExitFailure;
}

int cmd_request_unmask(const NseArgs& a, const Streams& streams) {
    if (a.positionals.size() != 1) {
        return usage(streams, "request-unmask takes the question (quoted)");
    }
    auto platform = open_platform(a, streams);
    if (!platform) {
        return kExitFailure;
    }
    const auto who = principal(a, *platform, streams);
    if (!who) {
        return kExitFailure;
    }
    std::string error;
    const auto req = platform->request_unmask(*who, a.positionals.front(), error);
    if (!req) {
        streams.err << "blackbox nse: " << error << '\n';
        return kExitFailure;
    }
    streams.out << "Approval request " << req->id << " filed: " << req->summary << "\nAn approver signs it with:\n"
                << "  blackbox nse approve --user approver " << req->id << '\n';
    return kExitSuccess;
}

int cmd_approve(const NseArgs& a, const Streams& streams) {
    if (a.positionals.size() != 1) {
        return usage(streams, "approve takes one request id");
    }
    auto platform = open_platform(a, streams);
    if (!platform) {
        return kExitFailure;
    }
    const auto who = principal(a, *platform, streams);
    if (!who) {
        return kExitFailure;
    }
    if (const auto error = platform->approve(*who, a.positionals.front(), !a.reject)) {
        streams.err << "blackbox nse approve: " << *error << '\n';
        return kExitFailure;
    }
    streams.out << (a.reject ? "Rejected " : "Approved ") << a.positionals.front() << " (Ed25519 signature by "
                << who->subject << ").\n";
    return kExitSuccess;
}

int cmd_audit(const NseArgs& a, const Streams& streams) {
    auto platform = open_platform(a, streams);
    if (!platform) {
        return kExitFailure;
    }
    std::uint64_t from = 0;
    if (const auto it = a.values.find("--from"); it != a.values.end()) {
        from = std::stoull(it->second);
    }
    bool verified = false;
    for (const std::string& line : platform->audit_lines(from, verified)) {
        streams.out << line << '\n';
    }
    streams.out << "Ledger verification: " << (verified ? "OK" : "FAILED") << '\n';
    return verified ? kExitSuccess : kExitFailure;
}

int cmd_status(const NseArgs& a, const Streams& streams) {
    auto platform = open_platform(a, streams);
    if (!platform) {
        return kExitFailure;
    }
    for (const std::string& line : platform->status_lines()) {
        streams.out << line << '\n';
    }
    streams.out << nse::kSourceNotice << ".\n";
    return kExitSuccess;
}

int cmd_users(const NseArgs& a, const Streams& streams) {
    auto platform = open_platform(a, streams);
    if (!platform) {
        return kExitFailure;
    }
    for (const nse::DemoUser& u : platform->users()) {
        std::string roles;
        for (const std::string& r : u.roles) {
            roles += (roles.empty() ? "" : ",") + r;
        }
        streams.out << pad(u.name, 9, false) << " " << pad(u.subject, 14, false) << " roles=" << roles << '\n';
    }
    return kExitSuccess;
}

}  // namespace

int run_nse(std::span<const std::string> args, const Streams& streams) {
    if (args.empty() || args.front() == "-h" || args.front() == "--help") {
        (args.empty() ? streams.err : streams.out) << kNseHelp;
        return args.empty() ? kExitUsage : kExitSuccess;
    }
    NseArgs a;
    a.sub = args.front();
    for (std::size_t i = 1; i < args.size(); ++i) {
        const std::string& arg = args[i];
        if (arg == "-h" || arg == "--help") {
            streams.out << kNseHelp;
            return kExitSuccess;
        }
        if (arg.empty() || arg.front() != '-' || arg == "-") {
            a.positionals.push_back(arg);
            continue;
        }
        if (arg == "--json" || arg == "--format=json") {
            a.json = true;
            continue;
        }
        if (arg == "--reject") {
            a.reject = true;
            continue;
        }
        const std::size_t eq = arg.find('=');
        const std::string name = arg.substr(0, eq);
        if (std::find(kValueOptions.begin(), kValueOptions.end(), name) == kValueOptions.end()) {
            return usage(streams, "unknown option '" + name + "'");
        }
        if (eq != std::string::npos) {
            a.values[name] = arg.substr(eq + 1);
        } else if (i + 1 < args.size()) {
            a.values[name] = args[++i];
        } else {
            return usage(streams, "option '" + name + "' needs a value");
        }
        if (a.values[name].empty()) {
            return usage(streams, "option '" + name + "' needs a non-empty value");
        }
    }
    if (a.sub == "reset") {
        return cmd_reset(a, streams);
    }
    if (a.sub == "load") {
        return cmd_load(a, streams);
    }
    if (a.sub == "ask") {
        return cmd_ask(a, streams);
    }
    if (a.sub == "request-unmask") {
        return cmd_request_unmask(a, streams);
    }
    if (a.sub == "approve") {
        return cmd_approve(a, streams);
    }
    if (a.sub == "audit") {
        return cmd_audit(a, streams);
    }
    if (a.sub == "status") {
        return cmd_status(a, streams);
    }
    if (a.sub == "users") {
        return cmd_users(a, streams);
    }
    return usage(streams, "unknown subcommand '" + a.sub + "'");
}

}  // namespace blackbox::cli
