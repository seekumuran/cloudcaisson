#pragma once

// bb-adapters / NSE platform: end-of-day bhavcopy data in the CloudCaisson stack.
//
// One state directory holds everything (git-ignored; created by `blackbox nse reset`):
//
//   secrets.json     demo keys: credential HMAC key, ledger and approver Ed25519 seeds
//   users.json       the demo principals and their signed credential tokens
//   sql.wal          the SQL engine's redo log (tables nse_eq, nse_daily_change, nse_loads)
//   cdc.jsonl        change events for every row the loader inserted or deleted
//   audit/           the RFC 9162 Merkle audit ledger and the HITL approval log
//
// Loading (load_file) is idempotent: a day whose canonical content digest matches what is
// already loaded changes nothing (no rows, CDC events or ledger entries); a day whose content
// changed is replaced in one transaction. Each effective load appends the ledger entry
// "bhavcopy loaded <date>".
//
// Questions (ask) run through bb-nl2sql under a DataSecurityPolicy:
//   analyst   every row and column
//   intern    series EQ only (row-level security) and traded_value / trades masked (NULL,
//             rendered "[masked]") - both called out in the answer
//   approver  signs HITL approvals (Ed25519) - e.g. an intern's request to see one answer
//             unmasked (request_unmask / approve / ask with an approval id)
// The plain-English front end maps the demo's question shapes ("which sectors fell most last
// week", "top 5 gainers on <date>", ...) onto structured intents; anything else goes through
// the general bb-nl2sql grammar. Every question, answered or refused, is audited in the ledger
// as "query.run" with the decision and the credential's signer.

#include "blackbox/adapters/nse.hpp"
#include "blackbox/policy/credentials.hpp"
#include "blackbox/storage/sql/types.hpp"

#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace blackbox::adapters::nse {

/// Unix milliseconds.
using Clock = std::function<std::int64_t()>;

struct DemoUser {
    std::string name;       ///< "analyst", "intern", "approver"
    std::string subject;    ///< "user:analyst"
    std::vector<std::string> roles;
    std::string token;      ///< bbp1 credential
};

struct ResetOptions {
    std::filesystem::path state_dir;
    std::string secret;            ///< Hex, >= 64 digits; every key is derived from it.
    std::int64_t as_of_ms{0};      ///< Clock for the reset (ledger timestamps, token validity).
    std::int64_t token_ttl_ms{365LL * 24 * 3600 * 1000};
};

/// Wipes `state_dir`, derives the demo keys from the secret and writes secrets.json and
/// users.json. The same secret and as_of always produce byte-identical files.
[[nodiscard]] std::optional<std::string> reset_state(const ResetOptions& options, std::vector<DemoUser>& users);

struct LoadReport {
    enum class Outcome : std::uint8_t { loaded, replaced, unchanged, rejected };
    std::string source;
    Outcome outcome{Outcome::rejected};
    std::optional<Layout> layout;
    std::optional<Date> trade_date;
    std::size_t rows{0};
    std::size_t rejected_rows{0};
    std::size_t cdc_events{0};
    std::string digest;  ///< Hex SHA-256 of the canonical rows.
    Issues issues;
};
[[nodiscard]] std::string_view to_string(LoadReport::Outcome outcome) noexcept;

struct Cell {
    std::string text;
    bool masked{false};
};

struct Answer {
    bool ok{false};
    std::string question;
    std::string subject;
    std::string intent;                  ///< Canonical intent, when the question parsed.
    std::string sql;
    std::vector<std::string> parameters; ///< SQL literals, in placeholder order.
    std::vector<std::string> columns;
    std::vector<std::vector<Cell>> rows;
    std::vector<std::string> notices;    ///< Masking, row-level security, source attribution.
    std::string error;                   ///< Refusal or failure, when !ok.
    std::uint64_t ledger_index{0};
};

struct UnmaskRequest {
    std::string id;
    std::string summary;
    std::int64_t expires_at_ms{0};
};

class Platform {
public:
    /// Opens an existing state directory (see reset_state). `clock` defaults to wall time.
    [[nodiscard]] static std::unique_ptr<Platform> open(const std::filesystem::path& state_dir, Clock clock,
                                                        std::string& error);
    ~Platform();
    Platform(const Platform&) = delete;
    Platform& operator=(const Platform&) = delete;

    [[nodiscard]] const std::vector<DemoUser>& users() const noexcept;

    /// Verifies a credential token; nullopt (and `error`) if it does not verify.
    [[nodiscard]] std::optional<policy::Principal> authenticate(std::string_view token, std::string& error) const;

    /// Loads one bhavcopy file (sectors from `sectors`).
    [[nodiscard]] LoadReport load_file(const std::filesystem::path& file, const SectorMap& sectors);

    /// Answers a question as `who`. With `approval`, consumes an approved unmask request made
    /// by the same principal for the same question, and answers it without masking.
    [[nodiscard]] Answer ask(const policy::Principal& who, std::string_view question,
                             std::string_view approval = {});

    /// An unmask request for `question` by `who`, for an approver to sign.
    [[nodiscard]] std::optional<UnmaskRequest> request_unmask(const policy::Principal& who, std::string_view question,
                                                              std::string& error);
    /// Signs and records the approver's decision on a pending request.
    [[nodiscard]] std::optional<std::string> approve(const policy::Principal& approver, std::string_view request_id,
                                                     bool approve);

    /// Ledger entries [from, size) rendered one per line, and whether the ledger verifies.
    [[nodiscard]] std::vector<std::string> audit_lines(std::uint64_t from, bool& verified) const;

    /// Row counts per table and the loaded trade dates.
    [[nodiscard]] std::vector<std::string> status_lines() const;

    struct Impl;

private:
    explicit Platform(std::unique_ptr<Impl> impl);
    std::unique_ptr<Impl> impl_;
};

}  // namespace blackbox::adapters::nse
