#pragma once

// Identity for bb-policy: principals and the signed credentials that carry them.
//
// A Principal is only ever trusted after a CredentialAuthority has verified it: callers of an
// RPC present a credential token, never a bare claim of who they are, which tenant they act
// for or which roles they hold.
//
// Token format (ASCII, safe in any header or field):
//
//     bbp1.<key id>.<hex payload>.<hex HMAC-SHA256 tag>
//
// The tag covers "bbp1.<key id>.<hex payload>", keyed with the authority's secret for that
// key id. The payload is a versioned little-endian encoding of the principal, including its
// validity window. Verification compares tags in constant time and checks the window against
// the caller's clock, so a token cannot be altered, re-signed under another key id, replayed
// after it expires, or used before it is valid.
//
// Keys rotate: an authority holds any number of verification keys and signs with one of them;
// retiring a key id makes every token signed with it invalid.

#include "blackbox/policy/attributes.hpp"

#include <cstddef>
#include <cstdint>
#include <map>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <variant>
#include <vector>

namespace blackbox::policy {

struct Principal {
    std::string subject;              ///< Stable identity: "user:alice", "svc:billing".
    std::string tenant;               ///< The tenant this identity acts for.
    std::vector<std::string> roles;   ///< Role names, resolved against the policy's role graph.
    Sensitivity clearance{Sensitivity::public_};
    bool mfa{false};                  ///< Authenticated with a second factor.
    Attributes attributes;            ///< Custom subject attributes (department, region, ...).
    std::int64_t not_before_ms{0};    ///< Unix milliseconds.
    std::int64_t expires_ms{0};       ///< Unix milliseconds; the token is invalid from this instant.

    friend bool operator==(const Principal&, const Principal&) = default;
};

enum class CredentialErrc {
    malformed = 1,     ///< Not a well-formed token, or its payload does not decode.
    unknown_key,       ///< Signed with a key id this authority does not hold.
    bad_signature,     ///< The tag does not match: the token was altered or forged.
    expired,
    not_yet_valid,
    invalid_principal, ///< Empty subject or tenant, or an empty validity window.
};

[[nodiscard]] const std::error_category& credential_category() noexcept;
[[nodiscard]] std::error_code make_error_code(CredentialErrc code) noexcept;

template <typename T>
using CredentialResult = std::variant<T, std::error_code>;

class CredentialAuthority {
public:
    /// The authority signs with `signing_key_id`, which must be added with add_key().
    explicit CredentialAuthority(std::string signing_key_id);

    /// Adds (or replaces) a key. Key ids are 1..64 characters of [A-Za-z0-9_-]; secrets must
    /// be at least 32 bytes. Returns false (and changes nothing) otherwise.
    bool add_key(std::string key_id, std::vector<std::byte> secret);
    /// Removes a key: tokens signed with it stop verifying.
    void retire_key(std::string_view key_id);
    [[nodiscard]] bool has_key(std::string_view key_id) const noexcept;
    [[nodiscard]] const std::string& signing_key_id() const noexcept { return signing_key_id_; }

    /// Signs a principal. Fails with unknown_key if the signing key is missing and with
    /// invalid_principal for an empty subject / tenant or not_before >= expires.
    [[nodiscard]] CredentialResult<std::string> issue(const Principal& principal) const;

    /// Verifies a token at `now_ms` (Unix milliseconds) and returns the principal it carries.
    [[nodiscard]] CredentialResult<Principal> verify(std::string_view token, std::int64_t now_ms) const;

private:
    std::string signing_key_id_;
    std::map<std::string, std::vector<std::byte>, std::less<>> keys_;
};

/// Binary encoding of a principal (the token payload). Exposed for tests and tooling.
[[nodiscard]] std::vector<std::byte> encode_principal(const Principal& principal);
[[nodiscard]] std::optional<Principal> decode_principal(std::span<const std::byte> bytes);

}  // namespace blackbox::policy

template <>
struct std::is_error_code_enum<blackbox::policy::CredentialErrc> : std::true_type {};
