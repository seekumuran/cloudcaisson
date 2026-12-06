#include "blackbox/adapters/identity.hpp"

#include "codec.hpp"

#include "blackbox/saga/idempotency.hpp"
#include "blackbox/wire/crc32c.hpp"

#include <array>

namespace blackbox::adapters {

namespace {

constexpr std::size_t kHeader = 12;

std::string_view prefix(EntityType type) noexcept {
    switch (type) {
        case EntityType::customer: return "cus";
        case EntityType::sales_order: return "so";
        case EntityType::worker: return "wkr";
        case EntityType::supplier_invoice: return "inv";
    }
    return "ent";
}

}  // namespace

std::string IdentityMap::mint(EntityType type, SourceSystem system, std::string_view key) {
    std::vector<std::byte> message;
    detail::ByteWriter w(message);
    w.str("bb-adapters/identity/v1");
    w.u8(static_cast<std::uint8_t>(type));
    w.u8(static_cast<std::uint8_t>(system));
    w.str(key);
    return std::string(prefix(type)) + "_" + saga::to_hex(saga::sha256(message)).substr(0, 24);
}

std::optional<std::string> IdentityMap::find(EntityType type, SourceSystem system, std::string_view key) const {
    const auto it = by_key_.find(KeyRef{type, system, std::string(key)});
    if (it == by_key_.end()) {
        return std::nullopt;
    }
    return it->second;
}

std::string IdentityMap::resolve(EntityType type, SourceSystem system, std::string_view key) {
    if (std::optional<std::string> id = find(type, system, key)) {
        return *id;
    }
    std::string id = mint(type, system, key);
    // The minted id is new unless something was linked to it by hand; then mint is still a
    // valid choice only if that id has no key in this system yet.
    if (external_key(type, id, system)) {
        id += "_" + std::to_string(by_key_.size());
    }
    by_key_.emplace(KeyRef{type, system, std::string(key)}, id);
    by_id_.emplace(IdRef{type, id, system}, std::string(key));
    return id;
}

std::error_code IdentityMap::link(EntityType type, std::string_view id, SourceSystem system, std::string_view key) {
    if (id.empty() || key.empty()) {
        return AdapterErrc::invalid_argument;
    }
    const std::optional<std::string> current = find(type, system, key);
    if (current) {
        return *current == id ? std::error_code{} : make_error_code(AdapterErrc::identity_conflict);
    }
    if (const std::optional<std::string> other = external_key(type, id, system)) {
        return AdapterErrc::identity_conflict;  // the record already has a different key there
    }
    by_key_.emplace(KeyRef{type, system, std::string(key)}, std::string(id));
    by_id_.emplace(IdRef{type, std::string(id), system}, std::string(key));
    return {};
}

std::optional<std::string> IdentityMap::external_key(EntityType type, std::string_view id, SourceSystem system) const {
    const auto it = by_id_.find(IdRef{type, std::string(id), system});
    if (it == by_id_.end()) {
        return std::nullopt;
    }
    return it->second;
}

std::vector<std::byte> IdentityMap::encode() const {
    std::vector<std::byte> out(kHeader);
    detail::ByteWriter w(out);
    w.u32(static_cast<std::uint32_t>(by_key_.size()));
    for (const auto& [ref, id] : by_key_) {
        w.u8(static_cast<std::uint8_t>(std::get<0>(ref)));
        w.str(id);
        w.u8(static_cast<std::uint8_t>(std::get<1>(ref)));
        w.str(std::get<2>(ref));
    }
    const auto size = static_cast<std::uint32_t>(out.size());
    const std::uint32_t crc = wire::crc32c(std::span<const std::byte>(out).subspan(kHeader));
    const std::array<char, 4> magic{'B', 'B', 'X', 'I'};
    for (std::size_t i = 0; i < 4; ++i) {
        out[i] = static_cast<std::byte>(magic[i]);
        out[4 + i] = static_cast<std::byte>((size >> (8 * i)) & 0xFFu);
        out[8 + i] = static_cast<std::byte>((crc >> (8 * i)) & 0xFFu);
    }
    return out;
}

std::error_code IdentityMap::decode(std::span<const std::byte> bytes) {
    const std::error_code corrupt = AdapterErrc::corrupt_event;
    if (bytes.size() < kHeader || bytes[0] != std::byte{'B'} || bytes[1] != std::byte{'B'} ||
        bytes[2] != std::byte{'X'} || bytes[3] != std::byte{'I'}) {
        return corrupt;
    }
    detail::ByteReader header(bytes.subspan(4, 8));
    const std::uint32_t size = header.u32();
    const std::uint32_t crc = header.u32();
    if (size != bytes.size() || wire::crc32c(bytes.subspan(kHeader)) != crc) {
        return corrupt;
    }
    detail::ByteReader r(bytes.subspan(kHeader));
    const std::uint32_t count = r.u32();
    if (!r.ok() || count > r.remaining()) {
        return corrupt;
    }
    IdentityMap next;
    for (std::uint32_t i = 0; i < count; ++i) {
        const std::uint8_t type = r.u8();
        const std::string id = r.str();
        const std::uint8_t system = r.u8();
        const std::string key = r.str();
        if (!r.ok() || type == 0 || type > kMaxEntityType || system > kMaxSourceSystem ||
            next.link(static_cast<EntityType>(type), id, static_cast<SourceSystem>(system), key)) {
            return corrupt;
        }
    }
    if (!r.at_end()) {
        return corrupt;
    }
    *this = std::move(next);
    return {};
}

}  // namespace blackbox::adapters
