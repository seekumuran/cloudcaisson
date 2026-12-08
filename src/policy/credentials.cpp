#include "blackbox/policy/credentials.hpp"

#include "blackbox/saga/idempotency.hpp"
#include "codec.hpp"

#include <algorithm>
#include <utility>

namespace blackbox::policy {

// ---------------------------------------------------------------------------------------------
// Shared codec helpers
// ---------------------------------------------------------------------------------------------

namespace detail {

namespace {
enum class AttrTag : std::uint8_t { null = 0, boolean = 1, integer = 2, amount = 3, string = 4, list = 5 };
}  // namespace

void write_attr(ByteWriter& w, const AttrValue& value) {
    struct Visitor {
        ByteWriter& w;
        void operator()(std::monostate) const { w.u8(static_cast<std::uint8_t>(AttrTag::null)); }
        void operator()(bool v) const {
            w.u8(static_cast<std::uint8_t>(AttrTag::boolean));
            w.u8(v ? 1 : 0);
        }
        void operator()(std::int64_t v) const {
            w.u8(static_cast<std::uint8_t>(AttrTag::integer));
            w.i64(v);
        }
        void operator()(const Amount& v) const {
            w.u8(static_cast<std::uint8_t>(AttrTag::amount));
            w.i64(v.unscaled);
            w.u32(v.scale);
        }
        void operator()(const std::string& v) const {
            w.u8(static_cast<std::uint8_t>(AttrTag::string));
            w.str(v);
        }
        void operator()(const StringList& v) const {
            w.u8(static_cast<std::uint8_t>(AttrTag::list));
            w.u32(static_cast<std::uint32_t>(v.size()));
            for (const std::string& item : v) {
                w.str(item);
            }
        }
    };
    std::visit(Visitor{w}, value);
}

std::optional<AttrValue> read_attr(ByteReader& r) {
    const std::uint8_t tag = r.u8();
    if (!r.ok()) {
        return std::nullopt;
    }
    switch (static_cast<AttrTag>(tag)) {
        case AttrTag::null: return AttrValue{};
        case AttrTag::boolean: {
            const std::uint8_t b = r.u8();
            if (!r.ok() || b > 1) {
                return std::nullopt;
            }
            return AttrValue{b == 1};
        }
        case AttrTag::integer: {
            const std::int64_t v = r.i64();
            return r.ok() ? std::optional<AttrValue>(AttrValue{v}) : std::nullopt;
        }
        case AttrTag::amount: {
            Amount a;
            a.unscaled = r.i64();
            a.scale = r.u32();
            if (!r.ok() || a.scale > 18) {
                return std::nullopt;
            }
            return AttrValue{a};
        }
        case AttrTag::string: {
            std::string s = r.str();
            return r.ok() ? std::optional<AttrValue>(AttrValue{std::move(s)}) : std::nullopt;
        }
        case AttrTag::list: {
            const std::uint32_t n = r.count(4);
            StringList items;
            for (std::uint32_t i = 0; i < n && r.ok(); ++i) {
                items.push_back(r.str());
            }
            return r.ok() ? std::optional<AttrValue>(AttrValue{std::move(items)}) : std::nullopt;
        }
    }
    return std::nullopt;
}

void write_attributes(ByteWriter& w, const Attributes& attributes) {
    w.u32(static_cast<std::uint32_t>(attributes.values().size()));
    for (const auto& [name, value] : attributes.values()) {
        w.str(name);
        write_attr(w, value);
    }
}

std::optional<Attributes> read_attributes(ByteReader& r) {
    const std::uint32_t n = r.count(5);
    Attributes out;
    std::string previous;
    for (std::uint32_t i = 0; i < n; ++i) {
        std::string name = r.str();
        std::optional<AttrValue> value = read_attr(r);
        // Names are written in strictly ascending order: anything else is not a canonical encoding.
        if (!r.ok() || !value || name.empty() || (i > 0 && name <= previous)) {
            return std::nullopt;
        }
        previous = name;
        out.set(std::move(name), std::move(*value));
    }
    return r.ok() ? std::optional<Attributes>(std::move(out)) : std::nullopt;
}

std::string hex(std::span<const std::byte> bytes) { return saga::to_hex(bytes); }

std::optional<std::vector<std::byte>> unhex(std::string_view text) {
    if (text.size() % 2 != 0) {
        return std::nullopt;
    }
    const auto nibble = [](char c) -> int {
        if (c >= '0' && c <= '9') {
            return c - '0';
        }
        if (c >= 'a' && c <= 'f') {
            return c - 'a' + 10;
        }
        return -1;  // Lower case only: one canonical spelling per token.
    };
    std::vector<std::byte> out;
    out.reserve(text.size() / 2);
    for (std::size_t i = 0; i < text.size(); i += 2) {
        const int hi = nibble(text[i]);
        const int lo = nibble(text[i + 1]);
        if (hi < 0 || lo < 0) {
            return std::nullopt;
        }
        out.push_back(static_cast<std::byte>((hi << 4) | lo));
    }
    return out;
}

}  // namespace detail

// ---------------------------------------------------------------------------------------------
// Errors
// ---------------------------------------------------------------------------------------------

namespace {

class CredentialCategory final : public std::error_category {
public:
    const char* name() const noexcept override { return "bb-policy.credential"; }
    std::string message(int code) const override {
        switch (static_cast<CredentialErrc>(code)) {
            case CredentialErrc::malformed: return "malformed credential";
            case CredentialErrc::unknown_key: return "credential signed with an unknown key";
            case CredentialErrc::bad_signature: return "credential signature does not verify";
            case CredentialErrc::expired: return "credential has expired";
            case CredentialErrc::not_yet_valid: return "credential is not yet valid";
            case CredentialErrc::invalid_principal: return "invalid principal";
        }
        return "unknown credential error";
    }
};

constexpr std::uint8_t kPrincipalVersion = 1;
constexpr std::string_view kTokenPrefix = "bbp1.";
constexpr std::size_t kMaxTokenBytes = 64 * 1024;
constexpr std::size_t kMinSecretBytes = 32;

bool valid_key_id(std::string_view id) noexcept {
    if (id.empty() || id.size() > 64) {
        return false;
    }
    return std::all_of(id.begin(), id.end(), [](char c) {
        return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_' || c == '-';
    });
}

bool valid_principal(const Principal& p) noexcept {
    return !p.subject.empty() && !p.tenant.empty() && p.not_before_ms < p.expires_ms &&
           static_cast<std::uint8_t>(p.clearance) <= static_cast<std::uint8_t>(Sensitivity::restricted);
}

std::span<const std::byte> as_bytes(std::string_view s) noexcept {
    return {reinterpret_cast<const std::byte*>(s.data()), s.size()};
}

}  // namespace

const std::error_category& credential_category() noexcept {
    static const CredentialCategory category;
    return category;
}

std::error_code make_error_code(CredentialErrc code) noexcept { return {static_cast<int>(code), credential_category()}; }

// ---------------------------------------------------------------------------------------------
// Principal encoding
// ---------------------------------------------------------------------------------------------

std::vector<std::byte> encode_principal(const Principal& principal) {
    std::vector<std::byte> out;
    detail::ByteWriter w(out);
    w.u8(kPrincipalVersion);
    w.str(principal.subject);
    w.str(principal.tenant);
    w.u32(static_cast<std::uint32_t>(principal.roles.size()));
    for (const std::string& role : principal.roles) {
        w.str(role);
    }
    w.u8(static_cast<std::uint8_t>(principal.clearance));
    w.u8(principal.mfa ? 1 : 0);
    detail::write_attributes(w, principal.attributes);
    w.i64(principal.not_before_ms);
    w.i64(principal.expires_ms);
    return out;
}

std::optional<Principal> decode_principal(std::span<const std::byte> bytes) {
    detail::ByteReader r(bytes);
    if (r.u8() != kPrincipalVersion || !r.ok()) {
        return std::nullopt;
    }
    Principal p;
    p.subject = r.str();
    p.tenant = r.str();
    const std::uint32_t roles = r.count(4);
    for (std::uint32_t i = 0; i < roles && r.ok(); ++i) {
        p.roles.push_back(r.str());
    }
    const std::uint8_t clearance = r.u8();
    const std::uint8_t mfa = r.u8();
    if (!r.ok() || clearance > static_cast<std::uint8_t>(Sensitivity::restricted) || mfa > 1) {
        return std::nullopt;
    }
    p.clearance = static_cast<Sensitivity>(clearance);
    p.mfa = mfa == 1;
    std::optional<Attributes> attributes = detail::read_attributes(r);
    if (!attributes) {
        return std::nullopt;
    }
    p.attributes = std::move(*attributes);
    p.not_before_ms = r.i64();
    p.expires_ms = r.i64();
    if (!r.done()) {
        return std::nullopt;  // Truncated, or trailing bytes.
    }
    return p;
}

// ---------------------------------------------------------------------------------------------
// Authority
// ---------------------------------------------------------------------------------------------

CredentialAuthority::CredentialAuthority(std::string signing_key_id) : signing_key_id_(std::move(signing_key_id)) {}

bool CredentialAuthority::add_key(std::string key_id, std::vector<std::byte> secret) {
    if (!valid_key_id(key_id) || secret.size() < kMinSecretBytes) {
        return false;
    }
    keys_[std::move(key_id)] = std::move(secret);
    return true;
}

void CredentialAuthority::retire_key(std::string_view key_id) {
    const auto it = keys_.find(key_id);
    if (it != keys_.end()) {
        keys_.erase(it);
    }
}

bool CredentialAuthority::has_key(std::string_view key_id) const noexcept { return keys_.find(key_id) != keys_.end(); }

CredentialResult<std::string> CredentialAuthority::issue(const Principal& principal) const {
    const auto key = keys_.find(signing_key_id_);
    if (key == keys_.end()) {
        return make_error_code(CredentialErrc::unknown_key);
    }
    if (!valid_principal(principal)) {
        return make_error_code(CredentialErrc::invalid_principal);
    }
    std::string signed_part = std::string(kTokenPrefix) + signing_key_id_ + "." + detail::hex(encode_principal(principal));
    const saga::Digest tag = saga::hmac_sha256(key->second, as_bytes(signed_part));
    return signed_part + "." + detail::hex(tag);
}

CredentialResult<Principal> CredentialAuthority::verify(std::string_view token, std::int64_t now_ms) const {
    if (token.size() > kMaxTokenBytes || token.substr(0, kTokenPrefix.size()) != kTokenPrefix) {
        return make_error_code(CredentialErrc::malformed);
    }
    const std::size_t key_end = token.find('.', kTokenPrefix.size());
    if (key_end == std::string_view::npos) {
        return make_error_code(CredentialErrc::malformed);
    }
    const std::size_t payload_end = token.find('.', key_end + 1);
    if (payload_end == std::string_view::npos || token.find('.', payload_end + 1) != std::string_view::npos) {
        return make_error_code(CredentialErrc::malformed);
    }
    const std::string_view key_id = token.substr(kTokenPrefix.size(), key_end - kTokenPrefix.size());
    const std::string_view payload_hex = token.substr(key_end + 1, payload_end - key_end - 1);
    const std::string_view tag_hex = token.substr(payload_end + 1);
    if (!valid_key_id(key_id)) {
        return make_error_code(CredentialErrc::malformed);
    }
    const std::optional<std::vector<std::byte>> tag = detail::unhex(tag_hex);
    if (!tag || tag->size() != 32) {
        return make_error_code(CredentialErrc::malformed);
    }
    const auto key = keys_.find(key_id);
    if (key == keys_.end()) {
        return make_error_code(CredentialErrc::unknown_key);
    }
    // Authenticate before decoding anything an attacker controls.
    const saga::Digest expected = saga::hmac_sha256(key->second, as_bytes(token.substr(0, payload_end)));
    if (!saga::constant_time_equal(expected, *tag)) {
        return make_error_code(CredentialErrc::bad_signature);
    }
    const std::optional<std::vector<std::byte>> payload = detail::unhex(payload_hex);
    if (!payload) {
        return make_error_code(CredentialErrc::malformed);
    }
    std::optional<Principal> principal = decode_principal(*payload);
    if (!principal) {
        return make_error_code(CredentialErrc::malformed);
    }
    if (!valid_principal(*principal)) {
        return make_error_code(CredentialErrc::invalid_principal);
    }
    if (now_ms < principal->not_before_ms) {
        return make_error_code(CredentialErrc::not_yet_valid);
    }
    if (now_ms >= principal->expires_ms) {
        return make_error_code(CredentialErrc::expired);
    }
    return std::move(*principal);
}

}  // namespace blackbox::policy
