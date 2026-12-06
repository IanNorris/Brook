#pragma once

#include "debug_pairing_wire.h"
#include "payload.h"

namespace brook::debug_pairing {

// Root-owned local installer state. The checksum detects corruption only;
// access is controlled by the checked data mount and file ownership.
inline constexpr char StoreStateMagic[] = "BRKPRST1";
inline constexpr unsigned StoreOperators = 2;
inline constexpr unsigned StoreStateBytes = 208;
inline constexpr size_t StoreEnabled = 8, StoreCount = 9, StoreOriginLength = 10;
inline constexpr size_t StoreSeed = 12, StoreKeys = 44, StoreOrigin = 108, StoreChecksum = 204;

struct StoreState {
    bool enabled = false;
    uint8_t count = 0;
    uint8_t originBytes = 0;
    uint8_t deviceSeed[32]{};
    uint8_t operatorKey[StoreOperators][32]{};
    uint8_t origin[wire::OriginBytes]{};
};

inline bool ValidStoreState(const StoreState& record)
{
    if (!record.enabled && (record.count || record.originBytes ||
                            wire::Nonzero(record.deviceSeed, sizeof(record.deviceSeed)))) return false;
    if (record.enabled && !wire::Nonzero(record.deviceSeed, sizeof(record.deviceSeed))) return false;
    if (record.count > StoreOperators || (!record.count && record.originBytes) ||
        !wire::ValidOrigin(record.origin, record.originBytes) ||
        wire::Nonzero(record.origin + record.originBytes, sizeof(record.origin) - record.originBytes)) return false;
    for (unsigned i = 0; i < StoreOperators; ++i) {
        if (wire::Nonzero(record.operatorKey[i], 32) != (i < record.count)) return false;
        for (unsigned j = 0; i < record.count && j < i; ++j)
            if (BrookUpdateEqual(record.operatorKey[j], record.operatorKey[i], 32)) return false;
    }
    return true;
}

inline bool EncodeStoreState(uint8_t (&bytes)[StoreStateBytes], const StoreState& record)
{
    if (!ValidStoreState(record)) return false;
    __builtin_memset(bytes, 0, sizeof(bytes));
    __builtin_memcpy(bytes, StoreStateMagic, 8);
    bytes[StoreEnabled] = uint8_t(record.enabled);
    bytes[StoreCount] = record.count;
    bytes[StoreOriginLength] = record.originBytes;
    __builtin_memcpy(bytes + StoreSeed, record.deviceSeed, sizeof(record.deviceSeed));
    __builtin_memcpy(bytes + StoreKeys, record.operatorKey, sizeof(record.operatorKey));
    __builtin_memcpy(bytes + StoreOrigin, record.origin, sizeof(record.origin));
    BrookUpdatePut32(bytes + StoreChecksum, BrookUpdateCrc(bytes, StoreChecksum));
    return true;
}

inline bool DecodeStoreState(const uint8_t (&bytes)[StoreStateBytes], StoreState& record)
{
    record = {};
    if (!wire::EqualAscii(bytes, StoreStateMagic, 8) ||
        bytes[StoreEnabled] > 1 || bytes[11] ||
        BrookUpdateGet32(bytes + StoreChecksum) != BrookUpdateCrc(bytes, StoreChecksum)) return false;
    record.enabled = bytes[StoreEnabled] == 1;
    record.count = bytes[StoreCount];
    record.originBytes = bytes[StoreOriginLength];
    __builtin_memcpy(record.deviceSeed, bytes + StoreSeed, sizeof(record.deviceSeed));
    __builtin_memcpy(record.operatorKey, bytes + StoreKeys, sizeof(record.operatorKey));
    __builtin_memcpy(record.origin, bytes + StoreOrigin, sizeof(record.origin));
    if (ValidStoreState(record)) return true;
    record = {};
    return false;
}

} // namespace brook::debug_pairing
