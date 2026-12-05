#pragma once

#include <stdint.h>

namespace brook::install_boot {

inline constexpr unsigned MaxAccessUuids = 8;

struct PartUuid {
    uint8_t bytes[16]{}; // GPT's on-disk byte order
};
constexpr bool operator==(const PartUuid& a, const PartUuid& b) {
    for (unsigned i = 0; i < sizeof(a.bytes); ++i)
        if (a.bytes[i] != b.bytes[i]) return false;
    return true;
}

enum class VolumeMode : uint8_t { None, ReadOnly, Write };
enum class VolumeTransport : uint8_t { Unknown, Internal, Removable };
struct AccessUuids {
    uint8_t count = 0;
    PartUuid uuids[MaxAccessUuids]{};
};
struct AccessPolicy {
    AccessUuids none{};
    AccessUuids readOnly{};
    AccessUuids write{};
    uint8_t hasWrite = 0;
    VolumeMode removable = VolumeMode::Write;
};
struct VolumeAccess {
    VolumeMode mode = VolumeMode::None;
    bool systemConflict = false;
};
constexpr bool Contains(const AccessUuids& list, const PartUuid& uuid) {
    for (unsigned i = 0; i < list.count; ++i)
        if (list.uuids[i] == uuid) return true;
    return false;
}

// Evaluate only a uniquely resolved partition extent. The caller resolves
// system roles and also enforces the policy on whole-device aliases.
constexpr VolumeAccess DecideVolumeAccess(const AccessPolicy& policy, const PartUuid& uuid,
                                          VolumeTransport transport, bool system) {
    if (uuid == PartUuid{}) return {};
    const bool denied = Contains(policy.none, uuid);
    const bool restricted = Contains(policy.readOnly, uuid);
    if (system && (denied || restricted)) return {VolumeMode::None, true};
    if (denied) return {};
    if (transport != VolumeTransport::Internal && transport != VolumeTransport::Removable)
        return {VolumeMode::ReadOnly};
    if (system) return {VolumeMode::Write};
    if (transport == VolumeTransport::Removable) {
        if (policy.removable == VolumeMode::None) return {};
        return {restricted || policy.removable != VolumeMode::Write ?
                VolumeMode::ReadOnly : VolumeMode::Write};
    }
    return {restricted || (policy.hasWrite && !Contains(policy.write, uuid)) ?
            VolumeMode::ReadOnly : VolumeMode::Write};
}

} // namespace brook::install_boot
