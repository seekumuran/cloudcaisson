#pragma once

// IdentityMap: the anti-corruption layer's cross-reference between canonical CDM ids and the
// keys each source system uses for the same record.
//
//   resolve(type, system, key)  the canonical id for a source record; an unknown record gets
//                               a new id, derived deterministically:
//                               "<prefix>_" + first 24 hex digits of
//                               SHA-256("bb-adapters/identity/v1" | type | system | key)
//                               (prefixes: cus, so, wkr, inv). Two gateways that see the same
//                               source record mint the same id without coordinating.
//   link(type, id, system, key) declares that `key` in `system` is the record `id` (an MDM
//                               match: SAP business partner 1000123 is Salesforce Account
//                               001...). A key maps to one id; an id has one key per system.
//                               Anything else is identity_conflict, never a silent overwrite.
//   external_key(type, id, sys) the key outbound adapters must use to address the record in
//                               `sys`; nullopt means the record is not there yet.
//
// Keys are stored exactly as adapters normalize them (SAP numeric keys without leading
// zeros, Salesforce ids in their 18-character form), so every representation of one record
// resolves to one id.
//
// encode()/decode() snapshot the map: "BBXI" | u32 size | u32 CRC-32C | u32 count | entries
// (u8 type, str id, u8 system, str key).

#include "blackbox/adapters/cdm.hpp"

#include <cstddef>
#include <cstdint>
#include <map>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <tuple>
#include <vector>

namespace blackbox::adapters {

class IdentityMap {
public:
    /// The canonical id of a source record, minting (and remembering) one if it is new.
    std::string resolve(EntityType type, SourceSystem system, std::string_view key);
    /// The canonical id if the source record is known.
    [[nodiscard]] std::optional<std::string> find(EntityType type, SourceSystem system, std::string_view key) const;
    /// Attaches `key` in `system` to the existing or new canonical record `id`.
    std::error_code link(EntityType type, std::string_view id, SourceSystem system, std::string_view key);
    [[nodiscard]] std::optional<std::string> external_key(EntityType type, std::string_view id,
                                                          SourceSystem system) const;
    [[nodiscard]] std::size_t size() const noexcept { return by_key_.size(); }

    /// The id resolve() would mint for an unknown record.
    [[nodiscard]] static std::string mint(EntityType type, SourceSystem system, std::string_view key);

    [[nodiscard]] std::vector<std::byte> encode() const;
    /// Replaces the contents; corrupt_event (and no change) if `bytes` are not a valid snapshot.
    std::error_code decode(std::span<const std::byte> bytes);

    bool operator==(const IdentityMap&) const = default;

private:
    using KeyRef = std::tuple<EntityType, SourceSystem, std::string>;
    using IdRef = std::tuple<EntityType, std::string, SourceSystem>;
    std::map<KeyRef, std::string, std::less<>> by_key_;  ///< (type, system, key) -> id
    std::map<IdRef, std::string, std::less<>> by_id_;    ///< (type, id, system) -> key
};

}  // namespace blackbox::adapters
