// NSE platform: bhavcopy loading (SQL + CDC + audit ledger), demo identities, governed
// plain-English questions and HITL unmask approvals. See nse_platform.hpp.

#include "blackbox/adapters/nse_platform.hpp"

#include "blackbox/adapters/formats.hpp"
#include "blackbox/contracts/document.hpp"
#include "blackbox/hitl/ed25519.hpp"
#include "blackbox/hitl/gate.hpp"
#include "blackbox/ledger/ledger.hpp"
#include "blackbox/nl2sql/compiler.hpp"
#include "blackbox/saga/idempotency.hpp"
#include "blackbox/storage/file_log_storage.hpp"
#include "blackbox/storage/lsm/file_system.hpp"
#include "blackbox/storage/sql/database.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <charconv>
#include <chrono>
#include <fstream>
#include <iterator>
#include <map>
#include <regex>
#include <set>
#include <sstream>
#include <system_error>
#include <utility>

namespace blackbox::adapters::nse {

namespace sql = storage::sql;

namespace {

constexpr std::string_view kTenant = "nse-demo";
constexpr std::string_view kCredentialKeyId = "nse-demo-1";
constexpr std::string_view kApproverKeyId = "approver-ed25519-1";
constexpr std::string_view kUnmaskRole = "unmask-approved";
constexpr std::string_view kMaskedText = "[masked]";
constexpr std::size_t kInsertBatch = 64;

// --- small utilities ------------------------------------------------------------------------

std::string hex_of(std::span<const std::byte> bytes) {
    static constexpr char kDigits[] = "0123456789abcdef";
    std::string out;
    out.reserve(bytes.size() * 2);
    for (const std::byte b : bytes) {
        out += kDigits[std::to_integer<unsigned>(b) >> 4];
        out += kDigits[std::to_integer<unsigned>(b) & 0xF];
    }
    return out;
}

std::optional<std::vector<std::byte>> unhex(std::string_view text) {
    if (text.size() % 2 != 0) {
        return std::nullopt;
    }
    std::vector<std::byte> out;
    out.reserve(text.size() / 2);
    for (std::size_t i = 0; i < text.size(); i += 2) {
        unsigned v = 0;
        const auto [end, ec] = std::from_chars(text.data() + i, text.data() + i + 2, v, 16);
        if (ec != std::errc{} || end != text.data() + i + 2) {
            return std::nullopt;
        }
        out.push_back(static_cast<std::byte>(v));
    }
    return out;
}

std::span<const std::byte> as_bytes(std::string_view s) noexcept {
    return std::as_bytes(std::span<const char>(s.data(), s.size()));
}

std::array<std::byte, 32> derive(std::span<const std::byte> secret, std::string_view label) {
    return saga::hmac_sha256(secret, as_bytes(std::string("cloudcaisson/nse-demo/") + std::string(label)));
}

std::string lower(std::string_view s) {
    std::string out(s);
    std::transform(out.begin(), out.end(), out.begin(),
                   [](char c) { return static_cast<char>(std::tolower(static_cast<unsigned char>(c))); });
    return out;
}

std::optional<std::string> read_text(const std::filesystem::path& path) {
    std::ifstream in(path, std::ios::binary);
    if (!in) {
        return std::nullopt;
    }
    return std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
}

bool write_text(const std::filesystem::path& path, std::string_view text) {
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    out.write(text.data(), static_cast<std::streamsize>(text.size()));
    return static_cast<bool>(out);
}

sql::Value decimal_value(const Money& m) {
    return sql::Value{sql::Decimal{m.minor_units(), m.currency().minor_units()}};
}

sql::Value date_value(const Date& d) {
    return sql::Value{sql::Date{static_cast<std::int32_t>(d.days_since_epoch())}};
}

std::string cell_text(const sql::Value& v) {
    if (sql::is_null(v)) {
        return "NULL";
    }
    if (const auto* s = std::get_if<std::string>(&v)) {
        return *s;
    }
    if (const auto* d = std::get_if<sql::Date>(&v)) {
        return sql::format_date(*d);
    }
    if (const auto* d = std::get_if<sql::Decimal>(&v)) {
        return sql::format_decimal(*d);
    }
    if (const auto* d = std::get_if<double>(&v)) {
        // Only aggregates (avg) produce doubles here; stored values are exact decimals.
        std::array<char, 64> buf{};
        const auto r = std::to_chars(buf.data(), buf.data() + buf.size(), *d, std::chars_format::fixed, 4);
        return std::string(buf.data(), r.ptr);
    }
    return sql::format_value(v);
}

/// Indian digit grouping for whole numbers in answers: 1,23,45,678.
std::string group_indian(std::string_view digits) {
    std::string sign;
    if (!digits.empty() && digits.front() == '-') {
        sign = "-";
        digits.remove_prefix(1);
    }
    const auto dot = digits.find('.');
    std::string_view whole = digits.substr(0, dot);
    const std::string_view frac = dot == std::string_view::npos ? std::string_view{} : digits.substr(dot);
    if (whole.size() <= 3) {
        return sign + std::string(whole) + std::string(frac);
    }
    std::string head(whole.substr(0, whole.size() - 3));
    std::string out;
    while (head.size() > 2) {
        out = "," + head.substr(head.size() - 2) + out;
        head.resize(head.size() - 2);
    }
    return sign + head + out + "," + std::string(whole.substr(whole.size() - 3)) + std::string(frac);
}

// --- the demo's data security ----------------------------------------------------------------

nl2sql::DataSecurityPolicy data_security() {
    nl2sql::DataSecurityPolicy p;
    const std::vector<std::string> full{"analyst", "approver"};
    p.row_filters = {
        {"nse_eq", "series", nl2sql::RowFilterSource::constant, full, "EQ"},
        {"nse_daily_change", "series", nl2sql::RowFilterSource::constant, full, "EQ"},
    };
    std::vector<std::string> unmasked = full;
    unmasked.emplace_back(kUnmaskRole);
    p.masks = {
        {"nse_eq", "traded_value", nl2sql::MaskMethod::redact, 4, unmasked},
        {"nse_eq", "trades", nl2sql::MaskMethod::redact, 4, unmasked},
    };
    p.unrestricted_tables = {"nse_loads"};
    return p;
}

nl2sql::Annotations annotations() {
    nl2sql::Annotations a;
    a.table_synonyms["nse_eq"] = {"stocks", "stock", "equities", "securities", "bhavcopy"};
    a.table_synonyms["nse_daily_change"] = {"daily change", "daily changes", "movers"};
    a.table_synonyms["nse_loads"] = {"loads", "loaded days"};
    a.column_synonyms["nse_eq.close_price"] = {"closing price", "close"};
    a.column_synonyms["nse_eq.volume"] = {"shares traded", "traded quantity"};
    a.column_synonyms["nse_eq.traded_value"] = {"turnover"};
    a.column_synonyms["nse_eq.trades"] = {"number of trades"};
    a.column_synonyms["nse_daily_change.change_pct"] = {"percent change", "change percent", "change"};
    a.time_columns["nse_eq"] = "trade_date";
    a.time_columns["nse_daily_change"] = "trade_date";
    a.time_columns["nse_loads"] = "trade_date";
    return a;
}

constexpr std::string_view kSchema[] = {
    "CREATE TABLE nse_eq (trade_date DATE NOT NULL, symbol VARCHAR(40) NOT NULL, series VARCHAR(4) NOT NULL, "
    "isin VARCHAR(12), sector VARCHAR(80) NOT NULL, open_price DECIMAL(18,2) NOT NULL, "
    "high_price DECIMAL(18,2) NOT NULL, low_price DECIMAL(18,2) NOT NULL, close_price DECIMAL(18,2) NOT NULL, "
    "last_price DECIMAL(18,2) NOT NULL, prev_close DECIMAL(18,2) NOT NULL, volume BIGINT NOT NULL, "
    "traded_value DECIMAL(18,2) NOT NULL, trades BIGINT NOT NULL, PRIMARY KEY (trade_date, symbol, series))",
    "CREATE TABLE nse_daily_change (trade_date DATE NOT NULL, symbol VARCHAR(40) NOT NULL, "
    "series VARCHAR(4) NOT NULL, sector VARCHAR(80) NOT NULL, close_price DECIMAL(18,2) NOT NULL, "
    "prev_close DECIMAL(18,2) NOT NULL, price_change DECIMAL(18,2) NOT NULL, change_pct DECIMAL(18,4), "
    "PRIMARY KEY (trade_date, symbol, series))",
    "CREATE TABLE nse_loads (trade_date DATE PRIMARY KEY, source VARCHAR(200) NOT NULL, "
    "layout VARCHAR(8) NOT NULL, row_count BIGINT NOT NULL, digest VARCHAR(64) NOT NULL)",
};

// --- secrets and users ------------------------------------------------------------------------

struct Secrets {
    std::vector<std::byte> credential_key;
    hitl::ed25519::Seed ledger_seed{};
    hitl::ed25519::Seed approver_seed{};
};

std::optional<Secrets> load_secrets(const std::filesystem::path& dir, std::string& error) {
    const auto text = read_text(dir / "secrets.json");
    if (!text) {
        error = "no secrets.json in " + dir.string() + " (run 'blackbox nse reset' first)";
        return std::nullopt;
    }
    const contracts::DocumentResult doc = contracts::parse_json(*text);
    if (!doc.root) {
        error = "secrets.json is not valid JSON";
        return std::nullopt;
    }
    const auto field = [&](std::string_view key) -> std::optional<std::vector<std::byte>> {
        const contracts::Node* n = doc.root->find(key);
        if (n == nullptr || !n->is(contracts::NodeKind::string)) {
            return std::nullopt;
        }
        return unhex(n->as_string());
    };
    const auto cred = field("credential_key");
    const auto ledger = field("ledger_seed");
    const auto approver = field("approver_seed");
    if (!cred || cred->size() < 32 || !ledger || ledger->size() != 32 || !approver || approver->size() != 32) {
        error = "secrets.json is missing or has malformed keys";
        return std::nullopt;
    }
    Secrets s;
    s.credential_key = *cred;
    std::copy(ledger->begin(), ledger->end(), s.ledger_seed.begin());
    std::copy(approver->begin(), approver->end(), s.approver_seed.begin());
    return s;
}

std::vector<DemoUser> parse_users(std::string_view text, std::string& error) {
    std::vector<DemoUser> users;
    const contracts::DocumentResult doc = contracts::parse_json(text);
    if (!doc.root || !doc.root->is(contracts::NodeKind::sequence)) {
        error = "users.json must be a JSON array";
        return users;
    }
    for (const contracts::Node& u : doc.root->items()) {
        const contracts::Node* name = u.find("name");
        const contracts::Node* subject = u.find("subject");
        const contracts::Node* roles = u.find("roles");
        const contracts::Node* token = u.find("token");
        if (name == nullptr || subject == nullptr || roles == nullptr || token == nullptr ||
            !roles->is(contracts::NodeKind::sequence)) {
            error = "users.json has an incomplete user entry";
            return {};
        }
        DemoUser user{name->as_string(), subject->as_string(), {}, token->as_string()};
        for (const contracts::Node& r : roles->items()) {
            user.roles.push_back(r.as_string());
        }
        users.push_back(std::move(user));
    }
    return users;
}

std::string iso_of_ms(std::int64_t ms) {
    return Timestamp::from_unix_ms(ms).iso();
}

// --- question front end -----------------------------------------------------------------------

/// A vocabulary phrase as the nl2sql lexicon spells catalog names: lower case, '_' as space.
nl2sql::Phrase phrase(std::string text) {
    std::replace(text.begin(), text.end(), '_', ' ');
    return nl2sql::Phrase{lower(text), {}};
}

nl2sql::IntentValue value(std::string text) {
    return nl2sql::IntentValue{std::move(text), true, {}};
}

struct Planned {
    nl2sql::Intent intent;
    std::string description;  ///< What the answer shows, for the header.
};

/// The demo's question shapes, matched case-insensitively. nullopt: not one of them.
std::optional<Planned> plan(std::string_view question, std::string& error) {
    const std::string q = lower(question);
    std::smatch m;
    const auto icase = std::regex::ECMAScript | std::regex::icase;

    // "Which sectors fell most last week?" / "... rose most in the last 10 days"
    static const std::regex sectors(
        R"(^\s*which\s+sectors?\s+(fell|dropped|declined|lost|rose|gained|climbed)\s+(?:the\s+)?most\s+(last\s+week|this\s+week|in\s+the\s+last\s+(\d{1,3})\s+(?:trading\s+)?days?)\s*\??\s*$)",
        icase);
    if (std::regex_match(q, m, sectors)) {
        const bool fell = m[1] == "fell" || m[1] == "dropped" || m[1] == "declined" || m[1] == "lost";
        std::uint32_t days = 7;
        if (m[3].matched) {
            days = static_cast<std::uint32_t>(std::stoul(m[3].str()));
            if (days == 0) {
                error = "the period must be at least one day";
                return std::nullopt;
            }
        }
        Planned p;
        p.intent.entity = phrase("nse_daily_change");
        p.intent.fields = {phrase("sector")};
        p.intent.measures = {nl2sql::Measure{nl2sql::Aggregate::avg, phrase("change_pct"), {}},
                             nl2sql::Measure{nl2sql::Aggregate::count, std::nullopt, {}}};
        nl2sql::TimeRange t;
        t.kind = nl2sql::TimeRange::Kind::last;
        t.count = days;
        t.unit = nl2sql::TimeUnit::day;
        p.intent.time = t;
        p.intent.sort = {nl2sql::Sort{std::nullopt, 0, false, !fell}};
        p.intent.limit = 10;
        p.description = std::string("Sectors by average daily % change over the last ") + std::to_string(days) +
                        " calendar days to the latest trade date (" + (fell ? "biggest fall" : "biggest rise") +
                        " first)";
        return p;
    }

    // "Top 5 gainers on 2026-12-04" / "top 10 losers" (latest day)
    static const std::regex movers(
        R"(^\s*(?:show\s+(?:me\s+)?)?(?:the\s+)?top\s+(\d{1,3})\s+(gainers|losers)(?:\s+on\s+(\d{4}-\d{2}-\d{2}))?\s*\??\s*$)",
        icase);
    if (std::regex_match(q, m, movers)) {
        const bool gainers = m[2] == "gainers";
        Planned p;
        p.intent.entity = phrase("nse_daily_change");
        p.intent.fields = {phrase("trade_date"), phrase("symbol"), phrase("series"), phrase("sector"),
                           phrase("prev_close"), phrase("close_price"), phrase("change_pct")};
        if (m[3].matched) {
            nl2sql::TimeRange t;
            t.kind = nl2sql::TimeRange::Kind::on;
            t.from = m[3].str();
            p.intent.time = t;
        } else {
            nl2sql::TimeRange t;
            t.kind = nl2sql::TimeRange::Kind::today;
            p.intent.time = t;
        }
        p.intent.filters = {nl2sql::Filter{phrase("change_pct"), nl2sql::CompareOp::is_not_null, {}, {}}};
        p.intent.sort = {nl2sql::Sort{phrase("change_pct"), std::nullopt, false, gainers},
                         nl2sql::Sort{phrase("symbol"), std::nullopt, false, false}};
        p.intent.limit = std::stoull(m[1].str());
        p.description = std::string("Top ") + m[1].str() + (gainers ? " gainers" : " losers") + " by % change on " +
                        (m[3].matched ? m[3].str() : std::string("the latest trade date"));
        return p;
    }

    // "Which stocks traded more than 1 crore shares?"
    static const std::regex volume(
        R"(^\s*which\s+(?:stocks|securities|symbols)\s+traded\s+(?:more\s+than|over|above)\s+([0-9]+(?:\.[0-9]+)?)\s*(crore|lakh|million|thousand)?\s+shares(?:\s+on\s+(\d{4}-\d{2}-\d{2}))?\s*\??\s*$)",
        icase);
    if (std::regex_match(q, m, volume)) {
        const std::optional<Decimal> n = Decimal::parse(m[1].str());
        const std::string unit = m[2].matched ? m[2].str() : "";
        const std::int64_t factor = unit == "crore"      ? 10'000'000
                                    : unit == "lakh"     ? 100'000
                                    : unit == "million"  ? 1'000'000
                                    : unit == "thousand" ? 1'000
                                                         : 1;
        const std::optional<Decimal> shares = n ? n->times(Decimal::from_integer(factor)) : std::nullopt;
        const std::optional<Decimal> whole = shares ? shares->rescaled(0) : std::nullopt;
        if (!whole) {
            error = "'" + m[1].str() + " " + unit + "' is not a whole number of shares";
            return std::nullopt;
        }
        Planned p;
        p.intent.entity = phrase("nse_eq");
        p.intent.fields = {phrase("trade_date"), phrase("symbol"), phrase("series"), phrase("volume")};
        p.intent.filters = {nl2sql::Filter{phrase("volume"), nl2sql::CompareOp::gt, {value(whole->to_string())}, {}}};
        if (m[3].matched) {
            nl2sql::TimeRange t;
            t.kind = nl2sql::TimeRange::Kind::on;
            t.from = m[3].str();
            p.intent.time = t;
        }
        p.intent.sort = {nl2sql::Sort{phrase("volume"), std::nullopt, false, true},
                         nl2sql::Sort{phrase("trade_date"), std::nullopt, false, true},
                         nl2sql::Sort{phrase("symbol"), std::nullopt, false, false}};
        p.description = "Securities with more than " + group_indian(whole->to_string()) +
                        " shares traded in a day, across the loaded trade dates";
        return p;
    }

    // "Show RELIANCE closing price for the last 5 days"
    static const std::regex closing(
        R"(^\s*(?:show\s+(?:me\s+)?)?([a-z0-9&\-]+)\s+clos(?:ing|e)\s+prices?\s+(?:for|over)\s+the\s+last\s+(\d{1,3})\s+(?:trading\s+)?days?\s*\??\s*$)",
        icase);
    if (std::regex_match(q, m, closing)) {
        std::string symbol = m[1].str();
        std::transform(symbol.begin(), symbol.end(), symbol.begin(),
                       [](char c) { return static_cast<char>(std::toupper(static_cast<unsigned char>(c))); });
        Planned p;
        p.intent.entity = phrase("nse_eq");
        p.intent.fields = {phrase("trade_date"), phrase("symbol"), phrase("series"), phrase("close_price")};
        p.intent.filters = {nl2sql::Filter{phrase("symbol"), nl2sql::CompareOp::eq, {value(symbol)}, {}}};
        p.intent.sort = {nl2sql::Sort{phrase("trade_date"), std::nullopt, false, true},
                         nl2sql::Sort{phrase("series"), std::nullopt, false, false}};
        p.intent.limit = std::stoull(m[2].str());
        p.description = symbol + " closing price, last " + m[2].str() + " trading days (newest first)";
        return p;
    }

    // "Total traded value by series"
    static const std::regex by_series(
        R"(^\s*(?:show\s+(?:me\s+)?)?(?:the\s+)?total\s+(traded\s+value|turnover|volume|trades)\s+by\s+(series|sector)\s*\??\s*$)",
        icase);
    if (std::regex_match(q, m, by_series)) {
        const std::string what = m[1].str();
        const std::string column = what == "volume" ? "volume" : what == "trades" ? "trades" : "traded_value";
        Planned p;
        p.intent.entity = phrase("nse_eq");
        p.intent.fields = {phrase(m[2].str())};
        p.intent.measures = {nl2sql::Measure{nl2sql::Aggregate::sum, phrase(column), {}},
                             nl2sql::Measure{nl2sql::Aggregate::count, std::nullopt, {}}};
        p.intent.sort = {nl2sql::Sort{std::nullopt, 0, false, true},
                         nl2sql::Sort{phrase(m[2].str()), std::nullopt, false, false}};
        p.description = "Total " + column + " by " + m[2].str() + ", all loaded trade dates";
        return p;
    }
    return std::nullopt;
}

}  // namespace

std::string_view to_string(LoadReport::Outcome outcome) noexcept {
    switch (outcome) {
        case LoadReport::Outcome::loaded: return "loaded";
        case LoadReport::Outcome::replaced: return "replaced";
        case LoadReport::Outcome::unchanged: return "unchanged";
        case LoadReport::Outcome::rejected: return "rejected";
    }
    return "rejected";
}

// --- reset --------------------------------------------------------------------------------------

std::optional<std::string> reset_state(const ResetOptions& options, std::vector<DemoUser>& users) {
    const auto secret = unhex(options.secret);
    if (!secret || secret->size() < 32) {
        return "the demo secret must be at least 64 hex digits";
    }
    std::error_code ec;
    std::filesystem::remove_all(options.state_dir, ec);
    if (ec) {
        return "cannot clear " + options.state_dir.string() + ": " + ec.message();
    }
    std::filesystem::create_directories(options.state_dir, ec);
    if (ec) {
        return "cannot create " + options.state_dir.string() + ": " + ec.message();
    }
    const auto cred = derive(*secret, "credential-key");
    const auto ledger = derive(*secret, "ledger-seed");
    const auto approver = derive(*secret, "approver-seed");
    json::Value s = json::Value::object();
    s.set("note", json::Value::string("Local demo keys derived from the demo secret. Never commit."));
    s.set("credential_key_id", json::Value::string(kCredentialKeyId));
    s.set("credential_key", json::Value::string(hex_of(cred)));
    s.set("ledger_seed", json::Value::string(hex_of(ledger)));
    s.set("approver_seed", json::Value::string(hex_of(approver)));
    if (!write_text(options.state_dir / "secrets.json", s.dump() + "\n")) {
        return "cannot write secrets.json";
    }

    policy::CredentialAuthority authority{std::string(kCredentialKeyId)};
    authority.add_key(std::string(kCredentialKeyId), std::vector<std::byte>(cred.begin(), cred.end()));
    users.clear();
    json::Value list = json::Value::array();
    for (const auto& [name, roles] : std::vector<std::pair<std::string, std::vector<std::string>>>{
             {"analyst", {"analyst"}}, {"intern", {"intern"}}, {"approver", {"approver"}}}) {
        policy::Principal p;
        p.subject = "user:" + name;
        p.tenant = std::string(kTenant);
        p.roles = roles;
        p.mfa = true;
        p.not_before_ms = options.as_of_ms - 24LL * 3600 * 1000;
        p.expires_ms = options.as_of_ms + options.token_ttl_ms;
        auto token = authority.issue(p);
        if (const auto* e = std::get_if<std::error_code>(&token)) {
            return "cannot issue a credential for " + name + ": " + e->message();
        }
        DemoUser user{name, p.subject, roles, std::get<std::string>(token)};
        json::Value r = json::Value::array();
        for (const std::string& role : roles) {
            r.push(json::Value::string(role));
        }
        list.push(json::Value::object()
                      .set("name", json::Value::string(user.name))
                      .set("subject", json::Value::string(user.subject))
                      .set("roles", std::move(r))
                      .set("token", json::Value::string(user.token)));
        users.push_back(std::move(user));
    }
    if (!write_text(options.state_dir / "users.json", list.dump() + "\n")) {
        return "cannot write users.json";
    }
    return std::nullopt;
}

// --- Platform -------------------------------------------------------------------------------

struct Platform::Impl {
    std::filesystem::path dir;
    Clock clock;
    Secrets secrets;
    std::vector<DemoUser> users;
    policy::CredentialAuthority authority{std::string(kCredentialKeyId)};
    std::unique_ptr<storage::FileLogStorage> wal;
    std::unique_ptr<sql::Database> db;
    std::unique_ptr<sql::Session> session;  ///< The loader's (unrestricted) session.
    std::unique_ptr<storage::lsm::DirectoryFileSystem> audit_fs;
    std::unique_ptr<ledger::AuditLedger> ledger;
    hitl::ApproverDirectory approvers;
    std::unique_ptr<hitl::ApprovalGate> gate;
    std::unique_ptr<nl2sql::Compiler> compiler;
    std::uint64_t cdc_seq{0};

    std::optional<std::string> exec(std::string_view text, const std::vector<sql::Value>& params = {}) {
        auto r = session->execute(text, params);
        if (!r.ok()) {
            return r.error().message;
        }
        return std::nullopt;
    }

    std::optional<sql::QueryResult> query(std::string_view text, const std::vector<sql::Value>& params,
                                          std::string& error) {
        auto r = session->execute(text, params);
        if (!r.ok()) {
            error = r.error().message;
            return std::nullopt;
        }
        return std::move(r).value();
    }

    /// The latest loaded trade date (days since epoch), if any.
    std::optional<std::int32_t> latest_day() {
        std::string error;
        const auto r = query("SELECT MAX(trade_date) FROM nse_loads", {}, error);
        if (!r || r->rows.empty() || sql::is_null(r->rows[0][0])) {
            return std::nullopt;
        }
        if (const auto* d = std::get_if<sql::Date>(&r->rows[0][0])) {
            return d->days;
        }
        return std::nullopt;
    }

    void audit(ledger::Entry entry, std::uint64_t* index = nullptr) {
        // An audit failure must not be silent: it is reported by the ledger's stats and the
        // caller's next verify; the demo surfaces it through `nse audit`.
        (void)ledger->append(std::move(entry), index);
    }

    std::string signer_of(const policy::Principal&) const {
        return "credential:" + std::string(kCredentialKeyId);
    }

    void append_cdc(const std::vector<std::string>& lines) {
        std::ofstream out(dir / "cdc.jsonl", std::ios::binary | std::ios::app);
        for (const std::string& line : lines) {
            out << line << '\n';
        }
    }
};

Platform::Platform(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}
Platform::~Platform() = default;

std::unique_ptr<Platform> Platform::open(const std::filesystem::path& state_dir, Clock clock, std::string& error) {
    auto impl = std::make_unique<Impl>();
    impl->dir = state_dir;
    impl->clock = clock ? std::move(clock) : Clock([] {
        return static_cast<std::int64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
                                             std::chrono::system_clock::now().time_since_epoch())
                                             .count());
    });
    auto secrets = load_secrets(state_dir, error);
    if (!secrets) {
        return nullptr;
    }
    impl->secrets = std::move(*secrets);
    const auto users_text = read_text(state_dir / "users.json");
    if (!users_text) {
        error = "no users.json in " + state_dir.string();
        return nullptr;
    }
    impl->users = parse_users(*users_text, error);
    if (impl->users.empty()) {
        if (error.empty()) {
            error = "users.json lists no users";
        }
        return nullptr;
    }
    impl->authority.add_key(std::string(kCredentialKeyId), impl->secrets.credential_key);

    std::error_code ec;
    impl->wal = storage::FileLogStorage::open(state_dir / "sql.wal", ec);
    if (!impl->wal) {
        error = "cannot open sql.wal: " + ec.message();
        return nullptr;
    }
    sql::DatabaseOptions options;
    options.log = impl->wal.get();
    options.sync_commits = true;
    auto db = sql::Database::open(options);
    if (!db.ok()) {
        error = "cannot open the database: " + db.error().message;
        return nullptr;
    }
    impl->db = std::move(db).value();
    impl->session = impl->db->connect();
    impl->session->set_actor("svc:nse-loader");
    for (const std::string_view ddl : kSchema) {
        const std::string name(ddl.substr(13, ddl.find(' ', 13) - 13));
        if (!impl->db->catalog().find_table(name)) {
            if (auto e = impl->exec(ddl)) {
                error = "cannot create " + name + ": " + *e;
                return nullptr;
            }
        }
    }

    impl->audit_fs = std::make_unique<storage::lsm::DirectoryFileSystem>(state_dir / "audit");
    ledger::LedgerOptions lo;
    lo.log_id = "cloudcaisson-nse-demo";
    if (const auto e = ledger::AuditLedger::open(impl->audit_fs.get(), impl->secrets.ledger_seed, lo, impl->clock,
                                                 impl->ledger)) {
        error = "cannot open the audit ledger: " + e.message();
        return nullptr;
    }

    hitl::Approver approver;
    approver.id = "user:approver";
    approver.key_id = std::string(kApproverKeyId);
    approver.tenant = std::string(kTenant);
    approver.roles = {"approver"};
    approver.key = hitl::ed25519::public_key(impl->secrets.approver_seed);
    impl->approvers.add(approver);
    hitl::GatePolicy gate_policy;
    hitl::GateRule rule;
    rule.id = "nse-unmask";
    rule.action_pattern = "nse:unmask";
    rule.risk = hitl::RiskLevel::medium;
    rule.requirement.approver_roles = {"approver"};
    rule.ttl_ms = 24LL * 3600 * 1000;
    gate_policy.rules.push_back(rule);
    if (const auto e = hitl::ApprovalGate::open(impl->audit_fs.get(), impl->approvers, gate_policy, impl->clock, {},
                                                impl->gate)) {
        error = "cannot open the approval gate: " + e.message();
        return nullptr;
    }

    impl->compiler = std::make_unique<nl2sql::Compiler>(impl->db->catalog(), annotations(), data_security());
    if (const auto text = read_text(state_dir / "cdc.jsonl")) {
        impl->cdc_seq = static_cast<std::uint64_t>(std::count(text->begin(), text->end(), '\n'));
    }
    return std::unique_ptr<Platform>(new Platform(std::move(impl)));
}

const std::vector<DemoUser>& Platform::users() const noexcept {
    return impl_->users;
}

std::optional<policy::Principal> Platform::authenticate(std::string_view token, std::string& error) const {
    auto verified = impl_->authority.verify(token, impl_->clock());
    if (const auto* e = std::get_if<std::error_code>(&verified)) {
        error = "credential refused: " + e->message();
        return std::nullopt;
    }
    return std::get<policy::Principal>(std::move(verified));
}

LoadReport Platform::load_file(const std::filesystem::path& file, const SectorMap& sectors) {
    Impl& s = *impl_;
    LoadReport report;
    report.source = file.filename().string();
    const auto text = read_text(file);
    if (!text) {
        add_error(report.issues, "unreadable", report.source, "cannot read " + file.string());
        return report;
    }
    Bhavcopy parsed = parse_bhavcopy(*text, report.source, sectors);
    report.layout = parsed.layout;
    report.trade_date = parsed.trade_date;
    report.rejected_rows = parsed.rejected_rows;
    report.issues = std::move(parsed.issues);
    if (!parsed.layout || !parsed.trade_date || parsed.rows.empty()) {
        if (!has_errors(report.issues)) {
            add_error(report.issues, "empty", report.source, "no valid rows");
        }
        return report;
    }
    report.rows = parsed.rows.size();

    // Canonical content digest: what the day's rows say, independent of file name or layout.
    std::string canonical;
    for (const EquityBar& b : parsed.rows) {
        canonical += b.trade_date.iso() + '|' + b.symbol + '|' + b.series + '|' + b.isin + '|' + b.sector + '|' +
                     b.open.amount().to_string() + '|' + b.high.amount().to_string() + '|' +
                     b.low.amount().to_string() + '|' + b.close.amount().to_string() + '|' +
                     b.last.amount().to_string() + '|' + b.prev_close.amount().to_string() + '|' +
                     std::to_string(b.volume) + '|' + b.traded_value.amount().to_string() + '|' +
                     std::to_string(b.trades) + '\n';
    }
    report.digest = hex_of(saga::sha256(as_bytes(canonical)));
    const sql::Value day = date_value(*parsed.trade_date);

    std::string error;
    const auto existing = s.query("SELECT digest FROM nse_loads WHERE trade_date = ?", {day}, error);
    if (!existing) {
        add_error(report.issues, "storage", report.source, error);
        return report;
    }
    const bool had = !existing->rows.empty();
    if (had && cell_text(existing->rows[0][0]) == report.digest) {
        report.outcome = LoadReport::Outcome::unchanged;
        return report;
    }
    std::vector<std::string> cdc;
    if (had) {
        const auto old = s.query("SELECT symbol, series FROM nse_eq WHERE trade_date = ? ORDER BY symbol, series",
                                 {day}, error);
        if (!old) {
            add_error(report.issues, "storage", report.source, error);
            return report;
        }
        for (const auto& row : old->rows) {
            for (const std::string_view table : {"nse_eq", "nse_daily_change"}) {
                cdc.push_back(json::Value::object()
                                  .set("op", json::Value::string("delete"))
                                  .set("table", json::Value::string(table))
                                  .set("key", json::Value::object()
                                                  .set("trade_date", json::Value::string(parsed.trade_date->iso()))
                                                  .set("symbol", json::Value::string(cell_text(row[0])))
                                                  .set("series", json::Value::string(cell_text(row[1]))))
                                  .dump());
            }
        }
    }

    const auto fail = [&](const std::string& what) {
        (void)s.exec("ROLLBACK");
        add_error(report.issues, "storage", report.source, what);
        report.outcome = LoadReport::Outcome::rejected;
        return report;
    };
    if (auto e = s.exec("BEGIN")) {
        return fail(*e);
    }
    if (had) {
        if (auto e = s.exec("DELETE FROM nse_eq WHERE trade_date = ?", {day})) {
            return fail(*e);
        }
        if (auto e = s.exec("DELETE FROM nse_daily_change WHERE trade_date = ?", {day})) {
            return fail(*e);
        }
        if (auto e = s.exec("DELETE FROM nse_loads WHERE trade_date = ?", {day})) {
            return fail(*e);
        }
    }
    for (std::size_t from = 0; from < parsed.rows.size(); from += kInsertBatch) {
        const std::size_t to = std::min(parsed.rows.size(), from + kInsertBatch);
        std::string eq = "INSERT INTO nse_eq VALUES ";
        std::string ch = "INSERT INTO nse_daily_change VALUES ";
        std::vector<sql::Value> eq_params;
        std::vector<sql::Value> ch_params;
        for (std::size_t i = from; i < to; ++i) {
            const EquityBar& b = parsed.rows[i];
            eq += (i == from ? "" : ", ") + std::string("(?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?)");
            ch += (i == from ? "" : ", ") + std::string("(?, ?, ?, ?, ?, ?, ?, ?)");
            eq_params.insert(eq_params.end(),
                             {day, sql::Value{b.symbol}, sql::Value{b.series},
                              b.isin.empty() ? sql::Value{sql::NullValue{}} : sql::Value{b.isin}, sql::Value{b.sector},
                              decimal_value(b.open), decimal_value(b.high), decimal_value(b.low),
                              decimal_value(b.close), decimal_value(b.last), decimal_value(b.prev_close),
                              sql::Value{b.volume}, decimal_value(b.traded_value), sql::Value{b.trades}});
            const std::optional<std::int64_t> pct = change_pct_e4(b);
            ch_params.insert(ch_params.end(),
                             {day, sql::Value{b.symbol}, sql::Value{b.series}, sql::Value{b.sector},
                              decimal_value(b.close), decimal_value(b.prev_close),
                              sql::Value{sql::Decimal{b.close.minor_units() - b.prev_close.minor_units(), 2}},
                              pct ? sql::Value{sql::Decimal{*pct, 4}} : sql::Value{sql::NullValue{}}});
            json::Value after = json::Value::object();
            after.set("isin", json::Value::string(b.isin))
                .set("sector", json::Value::string(b.sector))
                .set("open_price", json::Value::number_text(b.open.amount().to_string()))
                .set("high_price", json::Value::number_text(b.high.amount().to_string()))
                .set("low_price", json::Value::number_text(b.low.amount().to_string()))
                .set("close_price", json::Value::number_text(b.close.amount().to_string()))
                .set("last_price", json::Value::number_text(b.last.amount().to_string()))
                .set("prev_close", json::Value::number_text(b.prev_close.amount().to_string()))
                .set("volume", json::Value::integer(b.volume))
                .set("traded_value", json::Value::number_text(b.traded_value.amount().to_string()))
                .set("trades", json::Value::integer(b.trades));
            cdc.push_back(json::Value::object()
                              .set("op", json::Value::string("insert"))
                              .set("table", json::Value::string("nse_eq"))
                              .set("key", json::Value::object()
                                              .set("trade_date", json::Value::string(b.trade_date.iso()))
                                              .set("symbol", json::Value::string(b.symbol))
                                              .set("series", json::Value::string(b.series)))
                              .set("after", std::move(after))
                              .dump());
            cdc.push_back(json::Value::object()
                              .set("op", json::Value::string("insert"))
                              .set("table", json::Value::string("nse_daily_change"))
                              .set("key", json::Value::object()
                                              .set("trade_date", json::Value::string(b.trade_date.iso()))
                                              .set("symbol", json::Value::string(b.symbol))
                                              .set("series", json::Value::string(b.series)))
                              .set("after", json::Value::object().set(
                                                "change_pct", pct ? json::Value::number_text(sql::format_decimal(
                                                                        sql::Decimal{*pct, 4}))
                                                                  : json::Value::null()))
                              .dump());
        }
        if (auto e = s.exec(eq, eq_params)) {
            return fail(*e);
        }
        if (auto e = s.exec(ch, ch_params)) {
            return fail(*e);
        }
    }
    if (auto e = s.exec("INSERT INTO nse_loads VALUES (?, ?, ?, ?, ?)",
                        {day, sql::Value{report.source}, sql::Value{std::string(to_string(*parsed.layout))},
                         sql::Value{static_cast<std::int64_t>(report.rows)}, sql::Value{report.digest}})) {
        return fail(*e);
    }
    if (auto e = s.exec("COMMIT")) {
        return fail(*e);
    }

    // Publish only what committed: CDC (numbered in order), then the audit entry.
    std::vector<std::string> lines;
    lines.reserve(cdc.size());
    for (std::string& event : cdc) {
        // Prefix the sequence number: {"seq":N,...}
        lines.push_back("{\"seq\":" + std::to_string(++s.cdc_seq) + "," + event.substr(1));
    }
    s.append_cdc(lines);
    report.cdc_events = lines.size();
    report.outcome = had ? LoadReport::Outcome::replaced : LoadReport::Outcome::loaded;
    ledger::Entry entry;
    entry.kind = ledger::EntryKind::custom;
    entry.source = "bb-nse";
    entry.actor = "svc:nse-loader";
    entry.action = "bhavcopy loaded " + parsed.trade_date->iso();
    entry.target = "table/nse_eq";
    entry.outcome = std::string(to_string(report.outcome));
    entry.details = {{"source_file", report.source},
                     {"layout", std::string(to_string(*parsed.layout))},
                     {"rows", std::to_string(report.rows)},
                     {"rejected_rows", std::to_string(report.rejected_rows)},
                     {"digest", report.digest},
                     {"cdc_events", std::to_string(report.cdc_events)},
                     {"attribution", std::string(kSourceNotice)}};
    s.audit(std::move(entry));
    return report;
}

Answer Platform::ask(const policy::Principal& who, std::string_view question, std::string_view approval) {
    Impl& s = *impl_;
    Answer a;
    a.question = std::string(question);
    a.subject = who.subject;
    nl2sql::SecurityContext viewer{who.subject, who.tenant, who.roles};

    const auto record = [&](std::string outcome, std::map<std::string, std::string> details) {
        ledger::Entry entry;
        entry.kind = ledger::EntryKind::sql_query;
        entry.source = "bb-nse";
        entry.actor = who.subject;
        entry.action = "query.run";
        entry.target = "table/nse_eq";
        entry.outcome = std::move(outcome);
        details["question"] = a.question;
        details["signer"] = s.signer_of(who);
        std::string roles;
        for (const std::string& r : who.roles) {
            roles += (roles.empty() ? "" : ",") + r;
        }
        details["roles"] = roles;
        if (!a.sql.empty()) {
            details["sql"] = a.sql;
        }
        entry.details = std::move(details);
        s.audit(std::move(entry), &a.ledger_index);
    };

    std::map<std::string, std::string> extra;
    if (!approval.empty()) {
        const auto rec = s.gate->find(approval);
        if (!rec || rec->request.requester != who.subject || rec->request.action != "nse:unmask" ||
            rec->request.summary != "Unmask: " + a.question) {
            a.error = "approval " + std::string(approval) + " does not cover this question for " + who.subject;
            record("denied:approval_mismatch", {{"approval", std::string(approval)}});
            return a;
        }
        // One answer per approval: the gate lets the same consumer re-claim (an idempotent
        // retry), so anything but a freshly approved request is refused here.
        if (rec->state != hitl::RequestState::approved) {
            a.error = "approval " + std::string(approval) + " is " + std::string(hitl::to_string(rec->state)) +
                      ", not approved and unused";
            record("denied:approval_" + std::string(hitl::to_string(rec->state)), {{"approval", std::string(approval)}});
            return a;
        }
        const hitl::Digest payload = hitl::payload_digest(as_bytes(a.question));
        if (const auto e = s.gate->consume(approval, payload, who.subject)) {
            a.error = "approval " + std::string(approval) + " cannot be used: " + e.message();
            record("denied:" + e.message(), {{"approval", std::string(approval)}});
            return a;
        }
        viewer.roles.emplace_back(kUnmaskRole);
        extra["approval"] = std::string(approval);
        for (const hitl::SignedDecision& d : rec->decisions) {
            extra["approved_by"] = d.approver + " (" + d.key_id + ")";
        }
    }

    const std::optional<std::int32_t> latest = s.latest_day();
    const sql::Timestamp now{(static_cast<std::int64_t>(latest.value_or(0)) * 86'400 + 43'200) * 1'000'000};
    std::string plan_error;
    const std::optional<Planned> planned = plan(question, plan_error);
    if (!plan_error.empty()) {
        a.error = plan_error;
        record("refused:invalid_value", extra);
        return a;
    }
    nl2sql::Result<nl2sql::CompiledQuery> compiled =
        planned ? s.compiler->compile_intent(planned->intent, viewer, now)
                : s.compiler->compile_question(question, viewer, now);
    if (const auto* d = std::get_if<nl2sql::Diagnostic>(&compiled)) {
        a.error = std::string(nl2sql::to_string(d->code)) + ": " + d->message;
        record("refused:" + std::string(nl2sql::to_string(d->code)), extra);
        return a;
    }
    const nl2sql::CompiledQuery& q = std::get<nl2sql::CompiledQuery>(compiled);
    a.sql = q.sql;
    for (const sql::Value& p : q.parameters) {
        a.parameters.push_back(sql::format_value(p));
    }
    if (planned) {
        a.notices.push_back(planned->description + ".");
    }
    if (planned) {
        a.intent = nl2sql::to_string(planned->intent);
    } else if (auto parsed = s.compiler->parse_question(question);
               const auto* intent = std::get_if<nl2sql::Intent>(&parsed)) {
        a.intent = nl2sql::to_string(*intent);
    }

    // Which sensitive columns does this query touch, and are they masked for this viewer?
    const auto holds = [&](const std::vector<std::string>& roles) {
        return std::any_of(roles.begin(), roles.end(), [&](const std::string& r) {
            return std::find(viewer.roles.begin(), viewer.roles.end(), r) != viewer.roles.end();
        });
    };
    const nl2sql::DataSecurityPolicy policy = data_security();
    std::set<std::string> masked_columns;
    for (const nl2sql::MaskRule& rule : policy.masks) {
        // The secured derived table lists every column; only the outer query's own references
        // (t0.<column>, t1.<column>, ...) mean the answer actually uses a masked value.
        const std::regex used("\\bt[0-9]+\\." + rule.column + "\\b");
        if (!holds(rule.unmasked_roles) && std::regex_search(a.sql, used)) {
            masked_columns.insert(rule.column);
        }
    }
    bool filtered = false;
    for (const nl2sql::RowFilter& f : policy.row_filters) {
        if (!holds(f.bypass_roles) && a.sql.find(f.table) != std::string::npos) {
            filtered = true;
        }
    }

    std::unique_ptr<sql::Session> session = s.db->connect();
    session->set_actor(who.subject);
    auto executed = nl2sql::execute(*session, s.db->catalog(), q);
    if (const auto* d = std::get_if<nl2sql::Diagnostic>(&executed)) {
        a.error = std::string(nl2sql::to_string(d->code)) + ": " + d->message;
        record("error:" + std::string(nl2sql::to_string(d->code)), extra);
        return a;
    }
    const sql::QueryResult& result = std::get<sql::QueryResult>(executed);
    for (const sql::OutputColumn& c : result.columns) {
        a.columns.push_back(c.name);
    }
    for (const auto& row : result.rows) {
        std::vector<Cell> cells;
        for (std::size_t c = 0; c < row.size(); ++c) {
            const std::string& name = c < a.columns.size() ? a.columns[c] : std::string();
            const bool masked = sql::is_null(row[c]) && std::any_of(masked_columns.begin(), masked_columns.end(),
                                                                    [&](const std::string& m) {
                                                                        return name.find(m) != std::string::npos;
                                                                    });
            std::string text = masked ? std::string(kMaskedText) : cell_text(row[c]);
            if (!masked && (std::holds_alternative<std::int64_t>(row[c]) || std::holds_alternative<sql::Decimal>(row[c]))) {
                text = group_indian(text);
            }
            cells.push_back(Cell{std::move(text), masked});
        }
        a.rows.push_back(std::move(cells));
    }
    if (!masked_columns.empty()) {
        std::string list;
        for (const std::string& m : masked_columns) {
            list += (list.empty() ? "" : ", ") + m;
        }
        a.notices.push_back("Masked for your role: " + list +
                            " (sensitive; shown as [masked]). An approver can grant a one-time unmasked answer.");
    }
    if (filtered) {
        a.notices.push_back("Row-level security: you see series EQ only; other series are filtered out.");
    }
    if (!approval.empty()) {
        a.notices.push_back("Unmasked once under approval " + std::string(approval) + ", signed by " +
                            extra["approved_by"] + ".");
    }
    a.notices.push_back(std::string(kSourceNotice) + ".");
    a.ok = true;
    extra["rows"] = std::to_string(a.rows.size());
    extra["fingerprint"] = q.fingerprint;
    extra["masked"] = masked_columns.empty() ? "none" : *masked_columns.begin();
    extra["row_filter"] = filtered ? "series=EQ" : "none";
    record("permit", extra);
    return a;
}

std::optional<UnmaskRequest> Platform::request_unmask(const policy::Principal& who, std::string_view question,
                                                      std::string& error) {
    hitl::ApprovalDraft draft;
    draft.origin = hitl::Origin::other;
    draft.tenant = who.tenant;
    draft.requester = who.subject;
    draft.action = "nse:unmask";
    draft.payload.assign(as_bytes(question).begin(), as_bytes(question).end());
    draft.summary = "Unmask: " + std::string(question);
    draft.attributes = {{"columns", "traded_value,trades"}, {"table", "nse_eq"}};
    // The gate derives the request id from the draft; the filing time makes each request its
    // own (asking again later is a new request, not the consumed one).
    draft.correlation = "unmask:" + who.subject + "@" + std::to_string(impl_->clock());
    hitl::Ticket ticket;
    if (const auto e = impl_->gate->require(draft, ticket)) {
        error = "cannot file the request: " + e.message();
        return std::nullopt;
    }
    ledger::Entry entry;
    entry.kind = ledger::EntryKind::approval;
    entry.source = "bb-nse";
    entry.actor = who.subject;
    entry.action = "unmask.requested";
    entry.target = "approval/" + ticket.request_id;
    entry.outcome = "pending";
    entry.details = {{"question", std::string(question)}};
    impl_->audit(std::move(entry));
    return UnmaskRequest{ticket.request_id, draft.summary, ticket.expires_at_ms};
}

std::optional<std::string> Platform::approve(const policy::Principal& approver, std::string_view request_id,
                                             bool approve) {
    Impl& s = *impl_;
    if (std::find(approver.roles.begin(), approver.roles.end(), "approver") == approver.roles.end()) {
        return approver.subject + " does not hold the approver role";
    }
    const auto rec = s.gate->find(request_id);
    if (!rec) {
        return "no approval request " + std::string(request_id);
    }
    if (approver.subject != "user:approver") {
        return "no signing key is registered for " + approver.subject;
    }
    const hitl::SignedDecision decision =
        hitl::sign_decision(s.secrets.approver_seed, rec->request, approve ? hitl::Verdict::approve : hitl::Verdict::reject,
                            approver.subject, std::string(kApproverKeyId), s.clock());
    hitl::RequestState state{};
    const auto e = s.gate->decide(decision, &state);
    ledger::Entry entry;
    entry.kind = ledger::EntryKind::approval;
    entry.source = "bb-hitl";
    entry.actor = approver.subject;
    entry.action = approve ? "unmask.approve" : "unmask.reject";
    entry.target = "approval/" + std::string(request_id);
    entry.outcome = e ? "refused:" + e.message() : std::string(hitl::to_string(state));
    entry.details = {{"signer", approver.subject + " (" + std::string(kApproverKeyId) + ", Ed25519)"},
                     {"signature", hex_of(decision.signature)}};
    s.audit(std::move(entry));
    if (e) {
        return "the gate refused the decision: " + e.message();
    }
    return std::nullopt;
}

std::vector<std::string> Platform::audit_lines(std::uint64_t from, bool& verified) const {
    std::vector<std::string> out;
    const ledger::VerificationReport report = impl_->ledger->verify();
    verified = report.ok;
    const std::uint64_t size = impl_->ledger->size();
    for (const ledger::Entry& e : impl_->ledger->entries(std::min(from, size), size)) {
        std::string line = "#" + std::to_string(from++) + " " + iso_of_ms(e.timestamp_ms) + " " + e.actor + " " +
                           e.action + " -> " + e.outcome;
        for (const auto& [k, v] : e.details) {
            if (k == "question" || k == "signer" || k == "approval" || k == "rows" || k == "source_file") {
                line += " " + k + "=" + json::quote(v);
            }
        }
        out.push_back(std::move(line));
    }
    return out;
}

std::vector<std::string> Platform::status_lines() const {
    Impl& s = *impl_;
    std::vector<std::string> out;
    std::string error;
    for (const char* table : {"nse_eq", "nse_daily_change", "nse_loads"}) {
        const auto r = s.query(std::string("SELECT COUNT(*) FROM ") + table, {}, error);
        out.push_back(std::string(table) + ": " + (r ? cell_text(r->rows[0][0]) : "error: " + error) + " rows");
    }
    const auto loads = s.query("SELECT trade_date, source, row_count, digest FROM nse_loads ORDER BY trade_date", {}, error);
    if (loads) {
        for (const auto& row : loads->rows) {
            out.push_back("  " + cell_text(row[0]) + "  " + cell_text(row[2]) + " rows  " + cell_text(row[1]) +
                          "  sha256:" + cell_text(row[3]).substr(0, 16));
        }
    }
    out.push_back("ledger: " + std::to_string(s.ledger->size()) + " entries, root " +
                  hex_of(s.ledger->root()).substr(0, 16));
    out.push_back("cdc: " + std::to_string(s.cdc_seq) + " events");
    return out;
}

}  // namespace blackbox::adapters::nse
