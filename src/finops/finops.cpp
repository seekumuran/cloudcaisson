// bb-finops economics: exact money, price sheets, unit-economics reports and exporters.

#include "blackbox/finops/finops.hpp"

#include "blackbox/contracts/document.hpp"

#include <algorithm>
#include <limits>
#include <numeric>

namespace blackbox::finops {

namespace {

__extension__ using u128 = unsigned __int128;

constexpr u128 kMax = ~u128{0};

u128 to128(const Cost& c) noexcept { return (static_cast<u128>(c.hi()) << 64) | c.lo(); }
Cost from128(u128 v) noexcept {
    return Cost::from_units(static_cast<std::uint64_t>(v >> 64), static_cast<std::uint64_t>(v));
}

u128 pow10(std::uint32_t e) noexcept {
    u128 v = 1;
    for (std::uint32_t i = 0; i < e; ++i) {
        v *= 10;
    }
    return v;
}

std::string decimal(u128 v) {
    if (v == 0) {
        return "0";
    }
    std::string s;
    while (v != 0) {
        s.push_back(static_cast<char>('0' + static_cast<int>(v % 10)));
        v /= 10;
    }
    std::reverse(s.begin(), s.end());
    return s;
}

/// Exact decimal of `v` * 10^-scale with `places` fractional digits (v already rounded).
std::string fixed(u128 v, std::uint32_t scale) {
    const u128 unit = pow10(scale);
    std::string out = decimal(v / unit);
    if (scale > 0) {
        std::string frac = decimal(v % unit);
        out += '.';
        out.append(scale - frac.size(), '0');
        out += frac;
    }
    return out;
}

/// "123.4500" -> (12345, 2) with at most `max_scale` fractional digits.
std::optional<std::pair<u128, std::uint32_t>> parse_decimal(std::string_view s, std::uint32_t max_scale) {
    if (s.empty() || s.size() > 60) {
        return std::nullopt;
    }
    u128 v = 0;
    std::uint32_t scale = 0;
    bool dot = false;
    bool digits = false;
    for (std::size_t i = 0; i < s.size(); ++i) {
        const char c = s[i];
        if (c == '.') {
            if (dot || !digits || i + 1 == s.size()) {
                return std::nullopt;
            }
            dot = true;
            continue;
        }
        if (c < '0' || c > '9') {
            return std::nullopt;
        }
        digits = true;
        if (dot && ++scale > max_scale) {
            return std::nullopt;
        }
        if (v > (kMax - 9) / 10) {
            return std::nullopt;
        }
        v = v * 10 + static_cast<u128>(c - '0');
    }
    if (!digits) {
        return std::nullopt;
    }
    return std::make_pair(v, scale);
}

constexpr std::array<std::string_view, kMetricCount> kRateKeys = {
    "cpu_second",          "io_read_gb",           "io_write_gb",          "io_read_million_ops",
    "io_write_million_ops", "io_million_syncs",    "net_rx_gb",            "net_tx_gb",
    "prompt_million_tokens", "completion_million_tokens",
};

}  // namespace

// ---------------------------------------------------------------------------------- Cost

Cost Cost::from_units(std::uint64_t hi, std::uint64_t lo) noexcept {
    Cost c;
    c.hi_ = hi;
    c.lo_ = lo;
    return c;
}

std::optional<Cost> Cost::parse(std::string_view text) noexcept {
    const auto d = parse_decimal(text, kScale);
    if (!d) {
        return std::nullopt;
    }
    const u128 factor = pow10(kScale - d->second);
    if (d->first > kMax / factor) {
        return std::nullopt;
    }
    return from128(d->first * factor);
}

bool Cost::add(const Cost& other) noexcept {
    const u128 a = to128(*this);
    const u128 b = to128(other);
    if (a > kMax - b) {
        return false;
    }
    *this = from128(a + b);
    return true;
}

std::pair<Cost, std::uint64_t> Cost::scale(std::uint64_t numerator, std::uint64_t denominator) const noexcept {
    const u128 v = to128(*this);
    const u128 q = v / denominator;
    const u128 r = v % denominator;  // < 2^64
    const u128 tail = r * numerator;  // < 2^128
    return {from128(q * numerator + tail / denominator), static_cast<std::uint64_t>(tail % denominator)};
}

Cost Cost::divide_rounded(std::uint64_t n) const noexcept {
    if (n == 0) {
        return *this;
    }
    const u128 v = to128(*this);
    u128 q = v / n;
    const u128 r = v % n;
    if (2 * r > n || (2 * r == n && (q & 1) != 0)) {
        ++q;
    }
    return from128(q);
}

std::string Cost::exact(std::uint32_t min_places) const {
    std::string s = fixed(to128(*this), kScale);
    const std::size_t dot = s.find('.');
    std::size_t keep = s.size();
    while (keep > dot + 1 + min_places && s[keep - 1] == '0') {
        --keep;
    }
    if (keep == dot + 1) {
        --keep;  // min_places == 0 and an integer: drop the dot
    }
    return s.substr(0, keep);
}

std::string Cost::rounded(std::uint32_t places) const {
    places = std::min(places, kScale);
    const u128 unit = pow10(kScale - places);
    const u128 v = to128(*this);
    u128 q = v / unit;
    const u128 r = v % unit;
    if (unit > 1 && (r > unit / 2 || (r == unit / 2 && (q & 1) != 0))) {
        ++q;
    }
    return fixed(q, places);
}

std::string Rate::to_string() const { return fixed(unscaled, scale); }

// ---------------------------------------------------------------------------------- PriceSheet

std::string_view PriceSheet::rate_key(Metric metric) noexcept { return kRateKeys[static_cast<std::size_t>(metric)]; }

std::uint32_t PriceSheet::quantum_exponent(Metric metric) noexcept {
    switch (metric) {
        case Metric::cpu_ns:
        case Metric::io_read_bytes:
        case Metric::io_write_bytes:
        case Metric::net_rx_bytes:
        case Metric::net_tx_bytes: return 9;
        case Metric::io_read_ops:
        case Metric::io_write_ops:
        case Metric::io_syncs:
        case Metric::prompt_tokens:
        case Metric::completion_tokens: return 6;
    }
    return 9;
}

void PriceSheet::set_rate(Metric metric, Rate rate) { rates_[static_cast<std::size_t>(metric)] = rate; }

std::variant<PriceSheet, std::string> PriceSheet::parse_json(std::string_view text) {
    using contracts::NodeKind;
    const contracts::DocumentResult doc = contracts::parse_json(text);
    if (!doc.root) {
        return "price sheet: " + (doc.diagnostics.empty() ? std::string("invalid JSON") : doc.diagnostics[0].message);
    }
    const contracts::Node& root = *doc.root;
    if (!root.is(NodeKind::mapping)) {
        return std::string("price sheet: expected an object");
    }
    PriceSheet sheet;
    for (const contracts::Member& m : root.members()) {
        if (m.key == "version" || m.key == "currency") {
            if (!m.value.is(NodeKind::string)) {
                return "price sheet: \"" + m.key + "\" must be a string";
            }
            (m.key == "version" ? sheet.version : sheet.currency) = m.value.as_string();
        } else if (m.key == "rates") {
            if (!m.value.is(NodeKind::mapping)) {
                return std::string("price sheet: \"rates\" must be an object");
            }
            for (const contracts::Member& r : m.value.members()) {
                const auto it = std::find(kRateKeys.begin(), kRateKeys.end(), r.key);
                if (it == kRateKeys.end()) {
                    return "price sheet: unknown rate \"" + r.key + "\"";
                }
                const auto metric = static_cast<Metric>(it - kRateKeys.begin());
                if (!r.value.is(NodeKind::string)) {
                    return "price sheet: rate \"" + r.key + "\" must be a decimal string";
                }
                const std::uint32_t max_scale = Cost::kScale - quantum_exponent(metric);
                const auto d = parse_decimal(r.value.as_string(), max_scale);
                if (!d || d->first > std::numeric_limits<std::uint64_t>::max()) {
                    return "price sheet: rate \"" + r.key + "\" must be a non-negative decimal with at most " +
                           std::to_string(max_scale) + " fractional digits";
                }
                sheet.set_rate(metric, Rate{static_cast<std::uint64_t>(d->first), d->second});
            }
        } else {
            return "price sheet: unknown key \"" + m.key + "\"";
        }
    }
    if (sheet.currency.size() != 3 ||
        !std::all_of(sheet.currency.begin(), sheet.currency.end(), [](char c) { return c >= 'A' && c <= 'Z'; })) {
        return std::string("price sheet: currency must be an ISO 4217 code");
    }
    return sheet;
}

Bill price(const Usage& usage, const PriceSheet& sheet) {
    Bill bill;
    for (std::size_t i = 0; i < kMetricCount; ++i) {
        const auto metric = static_cast<Metric>(i);
        const std::optional<Rate>& rate = sheet.rate(metric);
        const std::uint64_t units = usage[metric];
        if (!rate || units == 0) {
            continue;
        }
        const std::uint32_t shift = Cost::kScale - PriceSheet::quantum_exponent(metric) - rate->scale;
        const u128 base = static_cast<u128>(units) * rate->unscaled;  // < 2^128
        const u128 factor = pow10(shift);
        CostLine line;
        line.metric = metric;
        line.units = units;
        if (base != 0 && base > kMax / factor) {
            bill.overflow = true;
            line.cost = from128(kMax);
        } else {
            line.cost = from128(base * factor);
        }
        if (!bill.total.add(line.cost)) {
            bill.overflow = true;
        }
        bill.lines.push_back(line);
    }
    return bill;
}

// ---------------------------------------------------------------------------------- economics

std::string EconomicsReport::coverage() const {
    if (process_cpu_ns == 0) {
        return "n/a";
    }
    // Percentage with 2 places, rounded half-even, exact integer arithmetic.
    const u128 scaled = static_cast<u128>(attributed_cpu_ns) * 10000u;
    u128 q = scaled / process_cpu_ns;
    const u128 r = scaled % process_cpu_ns;
    if (2 * r > process_cpu_ns || (2 * r == process_cpu_ns && (q & 1) != 0)) {
        ++q;
    }
    return fixed(q, 2) + "%";
}

EconomicsReport economics(const Collector& collector, const PriceSheet& sheet) {
    EconomicsReport report;
    report.currency = sheet.currency;
    report.price_version = sheet.version;
    const CollectorSnapshot snap = collector.snapshot();
    const std::map<RollupKey, Rollup> rollups = collector.rollups();

    auto priced = [&](const Usage& u) {
        const Bill b = price(u, sheet);
        report.overflow = report.overflow || b.overflow;
        return b.total;
    };

    std::map<std::string, TenantEconomics> tenants;
    for (const auto& [key, rollup] : rollups) {
        EconomicsRow row;
        row.key = key;
        row.rollup = rollup;
        row.self_cost = priced(rollup.self);
        row.per_transaction = row.self_cost.divide_rounded(rollup.transactions);
        row.root_cost = priced(rollup.inclusive_roots);
        row.per_root = row.root_cost.divide_rounded(rollup.roots);
        report.rows.push_back(row);
        TenantEconomics& t = tenants[key.tenant];
        t.tenant = key.tenant;
        t.roots += rollup.roots;
        t.direct += rollup.self;
    }

    Usage unattributed;
    for (const auto& [account, usage] : snap.unattributed) {
        unattributed += usage;
    }
    report.unattributed = snap.unattributed;
    report.unattributed_cost = priced(unattributed);

    // Allocate the unattributed cost by direct CPU time: floor shares, then the leftover units
    // one each to the largest remainders (ties: tenant name order). Exact: shares sum to it.
    std::uint64_t driver_total = 0;
    for (auto& [name, t] : tenants) {
        t.direct_cost = priced(t.direct);
        driver_total += t.direct[Metric::cpu_ns];
    }
    if (driver_total == 0) {
        report.unallocated_cost = report.unattributed_cost;
    } else {
        std::vector<std::pair<std::uint64_t, TenantEconomics*>> remainders;
        u128 handed = 0;
        for (auto& [name, t] : tenants) {
            const auto [share, remainder] = report.unattributed_cost.scale(t.direct[Metric::cpu_ns], driver_total);
            t.allocated_cost = share;
            handed += to128(share);
            remainders.emplace_back(remainder, &t);
        }
        u128 leftover = to128(report.unattributed_cost) - handed;
        std::stable_sort(remainders.begin(), remainders.end(),
                         [](const auto& a, const auto& b) { return a.first > b.first; });
        for (std::size_t i = 0; leftover > 0 && i < remainders.size(); ++i, --leftover) {
            remainders[i].second->allocated_cost.add(Cost::from_units(0, 1));
        }
    }
    for (auto& [name, t] : tenants) {
        t.fully_loaded = t.direct_cost;
        if (!t.fully_loaded.add(t.allocated_cost)) {
            report.overflow = true;
        }
        t.per_root = t.fully_loaded.divide_rounded(t.roots);
        if (!report.total_cost.add(t.direct_cost)) {
            report.overflow = true;
        }
        report.attributed_cpu_ns += t.direct[Metric::cpu_ns];
        report.tenants.push_back(t);
    }
    if (!report.total_cost.add(report.unattributed_cost)) {
        report.overflow = true;
    }
    report.live = snap.live_self;
    report.attributed_cpu_ns += snap.live_self[Metric::cpu_ns];
    report.process_cpu_ns = snap.process_cpu_ns;
    return report;
}

// ---------------------------------------------------------------------------------- exporters

namespace {

void json_string(std::string& out, std::string_view s) {
    out += '"';
    for (const char ch : s) {
        const auto c = static_cast<unsigned char>(ch);
        if (c == '"' || c == '\\') {
            out += '\\';
            out += ch;
        } else if (c < 0x20) {
            static const char* hex = "0123456789abcdef";
            out += "\\u00";
            out += hex[c >> 4];
            out += hex[c & 0xF];
        } else {
            out += ch;
        }
    }
    out += '"';
}

void json_usage(std::string& out, const Usage& u) {
    out += '{';
    for (std::size_t i = 0; i < kMetricCount; ++i) {
        out += i ? "," : "";
        json_string(out, metric_name(static_cast<Metric>(i)));
        out += ':' + std::to_string(u.values[i]);
    }
    out += '}';
}

std::string label_value(std::string_view s) {
    std::string out;
    for (const char c : s) {
        if (c == '\\' || c == '"') {
            out += '\\';
            out += c;
        } else if (c == '\n') {
            out += "\\n";
        } else {
            out += c;
        }
    }
    return out;
}

std::string pad(std::string s, std::size_t width) {
    if (s.size() < width) {
        s.append(width - s.size(), ' ');
    }
    return s;
}

}  // namespace

std::string to_json(const TransactionRecord& r, const PriceSheet& sheet) {
    std::string out = "{\"cost\":{\"inclusive\":";
    json_string(out, price(r.inclusive, sheet).total.exact());
    out += ",\"self\":";
    json_string(out, price(r.self, sheet).total.exact());
    out += "},\"currency\":";
    json_string(out, sheet.currency);
    out += ",\"depth\":" + std::to_string(r.depth) + ",\"id\":" + std::to_string(r.id) + ",\"inclusive\":";
    json_usage(out, r.inclusive);
    out += ",\"kind\":";
    json_string(out, r.kind);
    out += ",\"name\":";
    json_string(out, r.name);
    out += ",\"outcome\":";
    json_string(out, r.outcome);
    out += ",\"parent\":" + std::to_string(r.parent) + ",\"principal\":";
    json_string(out, r.principal);
    out += ",\"root\":" + std::to_string(r.root) + ",\"self\":";
    json_usage(out, r.self);
    out += ",\"start_ns\":" + std::to_string(r.start_ns) + ",\"tenant\":";
    json_string(out, r.tenant);
    out += ",\"wall_ns\":" + std::to_string(r.wall_ns) + "}";
    return out;
}

std::string to_json(const EconomicsReport& report) {
    std::string out = "{\"attributed_cpu_ns\":" + std::to_string(report.attributed_cpu_ns) + ",\"coverage\":";
    json_string(out, report.coverage());
    out += ",\"currency\":";
    json_string(out, report.currency);
    out += ",\"live\":";
    json_usage(out, report.live);
    out += ",\"overflow\":";
    out += report.overflow ? "true" : "false";
    out += ",\"price_version\":";
    json_string(out, report.price_version);
    out += ",\"process_cpu_ns\":" + std::to_string(report.process_cpu_ns) + ",\"rows\":[";
    for (std::size_t i = 0; i < report.rows.size(); ++i) {
        const EconomicsRow& r = report.rows[i];
        out += i ? "," : "";
        out += "{\"cost_per_root\":";
        json_string(out, r.per_root.exact());
        out += ",\"cost_per_transaction\":";
        json_string(out, r.per_transaction.exact());
        out += ",\"inclusive_roots\":";
        json_usage(out, r.rollup.inclusive_roots);
        out += ",\"kind\":";
        json_string(out, r.key.kind);
        out += ",\"root_cost\":";
        json_string(out, r.root_cost.exact());
        out += ",\"roots\":" + std::to_string(r.rollup.roots) + ",\"self\":";
        json_usage(out, r.rollup.self);
        out += ",\"self_cost\":";
        json_string(out, r.self_cost.exact());
        out += ",\"tenant\":";
        json_string(out, r.key.tenant);
        out += ",\"transactions\":" + std::to_string(r.rollup.transactions) +
               ",\"wall_ns\":" + std::to_string(r.rollup.wall_ns) + "}";
    }
    out += "],\"tenants\":[";
    for (std::size_t i = 0; i < report.tenants.size(); ++i) {
        const TenantEconomics& t = report.tenants[i];
        out += i ? "," : "";
        out += "{\"allocated_cost\":";
        json_string(out, t.allocated_cost.exact());
        out += ",\"cost_per_root\":";
        json_string(out, t.per_root.exact());
        out += ",\"direct\":";
        json_usage(out, t.direct);
        out += ",\"direct_cost\":";
        json_string(out, t.direct_cost.exact());
        out += ",\"fully_loaded\":";
        json_string(out, t.fully_loaded.exact());
        out += ",\"roots\":" + std::to_string(t.roots) + ",\"tenant\":";
        json_string(out, t.tenant);
        out += "}";
    }
    out += "],\"total_cost\":";
    json_string(out, report.total_cost.exact());
    out += ",\"unallocated_cost\":";
    json_string(out, report.unallocated_cost.exact());
    out += ",\"unattributed\":{";
    bool first = true;
    for (const auto& [account, usage] : report.unattributed) {
        out += first ? "" : ",";
        first = false;
        json_string(out, account);
        out += ':';
        json_usage(out, usage);
    }
    out += "},\"unattributed_cost\":";
    json_string(out, report.unattributed_cost.exact());
    out += "}";
    return out;
}

std::string to_text(const EconomicsReport& report) {
    std::string out = "unit economics (" + report.currency + ", price sheet " +
                      (report.price_version.empty() ? std::string("-") : report.price_version) + ")\n\n";
    out += pad("tenant", 10) + pad("kind", 14) + pad("txns", 7) + pad("cpu_ms", 11) + pad("io_bytes", 11) +
           pad("tokens", 9) + pad("cost", 22) + "cost/txn\n";
    for (const EconomicsRow& r : report.rows) {
        const Usage& u = r.rollup.self;
        const std::uint64_t io = u[Metric::io_read_bytes] + u[Metric::io_write_bytes];
        const std::uint64_t tokens = u[Metric::prompt_tokens] + u[Metric::completion_tokens];
        out += pad(r.key.tenant.empty() ? "-" : r.key.tenant, 10) + pad(r.key.kind, 14) +
               pad(std::to_string(r.rollup.transactions), 7) +
               pad(fixed(u[Metric::cpu_ns] / 1000, 3), 11) +
               pad(std::to_string(io), 11) + pad(std::to_string(tokens), 9) + pad(r.self_cost.rounded(12), 22) +
               r.per_transaction.rounded(12) + "\n";
    }
    out += "\n" + pad("tenant", 10) + pad("roots", 7) + pad("direct", 22) + pad("allocated", 22) +
           pad("fully loaded", 22) + "per business txn\n";
    for (const TenantEconomics& t : report.tenants) {
        out += pad(t.tenant.empty() ? "-" : t.tenant, 10) + pad(std::to_string(t.roots), 7) +
               pad(t.direct_cost.rounded(12), 22) + pad(t.allocated_cost.rounded(12), 22) +
               pad(t.fully_loaded.rounded(12), 22) + t.per_root.rounded(12) + "\n";
    }
    out += "\nunattributed: " + report.unattributed_cost.rounded(12) + " " + report.currency;
    for (const auto& [account, usage] : report.unattributed) {
        out += "  [" + account + ": io " + std::to_string(usage[Metric::io_read_bytes] + usage[Metric::io_write_bytes]) +
               " B]";
    }
    out += "\ntotal:        " + report.total_cost.exact() + " " + report.currency +
           "\ncpu coverage: " + report.coverage() + " of process CPU attributed to transactions\n";
    if (report.overflow) {
        out += "WARNING: cost arithmetic overflowed\n";
    }
    return out;
}

std::string prometheus(const Collector& collector, const PriceSheet& sheet) {
    const CollectorSnapshot snap = collector.snapshot();
    const auto rollups = collector.rollups();
    std::string out;
    out += "# HELP blackbox_finops_usage_total Resource usage charged to finished transactions (self).\n"
           "# TYPE blackbox_finops_usage_total counter\n";
    for (const auto& [key, r] : rollups) {
        for (std::size_t i = 0; i < kMetricCount; ++i) {
            out += "blackbox_finops_usage_total{tenant=\"" + label_value(key.tenant) + "\",kind=\"" +
                   label_value(key.kind) + "\",metric=\"" + std::string(metric_name(static_cast<Metric>(i))) +
                   "\"} " + std::to_string(r.self.values[i]) + "\n";
        }
    }
    out += "# HELP blackbox_finops_transactions_total Finished transactions.\n"
           "# TYPE blackbox_finops_transactions_total counter\n";
    for (const auto& [key, r] : rollups) {
        out += "blackbox_finops_transactions_total{tenant=\"" + label_value(key.tenant) + "\",kind=\"" +
               label_value(key.kind) + "\"} " + std::to_string(r.transactions) + "\n";
    }
    out += "# HELP blackbox_finops_cost_total Cost of finished transactions (self), 12 decimal places.\n"
           "# TYPE blackbox_finops_cost_total counter\n";
    for (const auto& [key, r] : rollups) {
        out += "blackbox_finops_cost_total{tenant=\"" + label_value(key.tenant) + "\",kind=\"" +
               label_value(key.kind) + "\",currency=\"" + label_value(sheet.currency) + "\"} " +
               price(r.self, sheet).total.rounded(12) + "\n";
    }
    out += "# HELP blackbox_finops_unattributed_total Usage no transaction was working for.\n"
           "# TYPE blackbox_finops_unattributed_total counter\n";
    for (const auto& [account, usage] : snap.unattributed) {
        for (std::size_t i = 0; i < kMetricCount; ++i) {
            if (usage.values[i] != 0) {
                out += "blackbox_finops_unattributed_total{account=\"" + label_value(account) + "\",metric=\"" +
                       std::string(metric_name(static_cast<Metric>(i))) + "\"} " + std::to_string(usage.values[i]) +
                       "\n";
            }
        }
    }
    out += "# HELP blackbox_finops_live_transactions Transactions in flight.\n"
           "# TYPE blackbox_finops_live_transactions gauge\n"
           "blackbox_finops_live_transactions " +
           std::to_string(snap.live) +
           "\n"
           "# HELP blackbox_finops_process_cpu_ns_total Process CPU since the collector started.\n"
           "# TYPE blackbox_finops_process_cpu_ns_total counter\n"
           "blackbox_finops_process_cpu_ns_total " +
           std::to_string(snap.process_cpu_ns) + "\n";
    return out;
}

// ---------------------------------------------------------------------------------- decorators

MeteredLogStorage::MeteredLogStorage(std::shared_ptr<storage::LogStorage> inner, Collector* fallback,
                                     std::string account)
    : inner_(std::move(inner)), fallback_(fallback), account_(std::move(account)) {}

std::error_code MeteredLogStorage::read_at(std::uint64_t offset, std::span<std::byte> out, std::size_t& read) {
    read = 0;
    const std::error_code ec = inner_->read_at(offset, out, read);
    charge(Metric::io_read_ops, 1, fallback_, account_);
    charge(Metric::io_read_bytes, read, fallback_, account_);
    return ec;
}

std::error_code MeteredLogStorage::write_at(std::uint64_t offset, std::span<const std::byte> data) {
    const std::error_code ec = inner_->write_at(offset, data);
    if (!ec) {
        charge(Metric::io_write_ops, 1, fallback_, account_);
        charge(Metric::io_write_bytes, data.size(), fallback_, account_);
    }
    return ec;
}

std::error_code MeteredLogStorage::size(std::uint64_t& out) { return inner_->size(out); }
std::error_code MeteredLogStorage::truncate(std::uint64_t size) { return inner_->truncate(size); }

std::error_code MeteredLogStorage::sync() {
    const std::error_code ec = inner_->sync();
    charge(Metric::io_syncs, 1, fallback_, account_);
    return ec;
}

MeteredFileSystem::MeteredFileSystem(storage::lsm::FileSystem& inner, Collector* fallback, std::string account)
    : inner_(inner), fallback_(fallback), account_(std::move(account)) {}

std::error_code MeteredFileSystem::open(const std::string& name, bool create, std::shared_ptr<storage::LogStorage>& out) {
    std::shared_ptr<storage::LogStorage> raw;
    const std::error_code ec = inner_.open(name, create, raw);
    if (ec) {
        return ec;
    }
    out = std::make_shared<MeteredLogStorage>(std::move(raw), fallback_, account_);
    return {};
}

std::error_code MeteredFileSystem::remove(const std::string& name) { return inner_.remove(name); }
std::error_code MeteredFileSystem::rename(const std::string& from, const std::string& to) {
    return inner_.rename(from, to);
}
std::error_code MeteredFileSystem::list(std::vector<std::string>& names) { return inner_.list(names); }
bool MeteredFileSystem::exists(const std::string& name) { return inner_.exists(name); }

MeteredPageStore::MeteredPageStore(storage::PageStore& inner, Collector* fallback, std::string account)
    : inner_(inner), fallback_(fallback), account_(std::move(account)) {}

std::error_code MeteredPageStore::allocate_page(storage::PageId& out) { return inner_.allocate_page(out); }
std::error_code MeteredPageStore::deallocate_page(storage::PageId page) { return inner_.deallocate_page(page); }

std::error_code MeteredPageStore::read_page(storage::PageId page, storage::PageSpan out) {
    const std::error_code ec = inner_.read_page(page, out);
    if (!ec) {
        charge(Metric::io_read_ops, 1, fallback_, account_);
        charge(Metric::io_read_bytes, storage::kPageSize, fallback_, account_);
    }
    return ec;
}

std::error_code MeteredPageStore::write_page(storage::PageId page, storage::ConstPageSpan data) {
    const std::error_code ec = inner_.write_page(page, data);
    if (!ec) {
        charge(Metric::io_write_ops, 1, fallback_, account_);
        charge(Metric::io_write_bytes, storage::kPageSize, fallback_, account_);
    }
    return ec;
}

std::error_code MeteredPageStore::sync() {
    const std::error_code ec = inner_.sync();
    charge(Metric::io_syncs, 1, fallback_, account_);
    return ec;
}

MeteredBlockReader::MeteredBlockReader(runtime::BlockReader& inner, Collector* fallback, std::string account)
    : inner_(inner), fallback_(fallback), account_(std::move(account)) {}

std::error_code MeteredBlockReader::read(std::span<const runtime::ReadRequest> requests) noexcept {
    const std::error_code ec = inner_.read(requests);
    if (!ec) {
        std::uint64_t bytes = 0;
        for (const runtime::ReadRequest& r : requests) {
            bytes += r.length;
        }
        charge(Metric::io_read_ops, requests.size(), fallback_, account_);
        charge(Metric::io_read_bytes, bytes, fallback_, account_);
    }
    return ec;
}

}  // namespace blackbox::finops
