#pragma once

#include "tpm.h"

namespace brook::tpm {

enum class Property : uint32_t {
    Manufacturer = 0x105, Firmware1 = 0x10b, Firmware2 = 0x10c,
    Permanent = 0x200, StartupClear = 0x201, LockoutCounter = 0x20e,
    MaxAuthFail = 0x20f, LockoutInterval = 0x210, LockoutRecovery = 0x211,
};

constexpr uint32_t HeaderBytes = 10, GetBytes = 22, ShutdownBytes = 12, PropertyBytes = 27;
constexpr uint32_t NoSessions = 0x8001, GetCapability = 0x17a, Shutdown = 0x145;
constexpr uint32_t CapProperties = 6;

inline uint32_t GetBe(const uint8_t* bytes, uint32_t count) {
    uint32_t value = 0;
    for (uint32_t i = 0; i < count; ++i) value = (value << 8) | bytes[i];
    return value;
}

inline uint64_t GetLe(const uint8_t* bytes, uint32_t count) {
    uint64_t value = 0;
    for (uint32_t i = 0; i < count; ++i) value |= uint64_t(bytes[i]) << (8 * i);
    return value;
}

inline void PutBe(uint8_t* bytes, uint32_t count, uint32_t value) {
    while (count) { bytes[--count] = uint8_t(value); value >>= 8; }
}

inline bool AllowedProperty(uint32_t value) {
    switch (Property(value)) {
        case Property::Manufacturer: case Property::Firmware1: case Property::Firmware2:
        case Property::Permanent: case Property::StartupClear: case Property::LockoutCounter:
        case Property::MaxAuthFail: case Property::LockoutInterval: case Property::LockoutRecovery:
            return true;
    }
    return false;
}

inline bool AllowedCommand(const uint8_t* bytes, uint32_t size) {
    if ((size != GetBytes && size != ShutdownBytes) || GetBe(bytes, 2) != NoSessions ||
        GetBe(bytes + 2, 4) != size) return false;
    const uint32_t code = GetBe(bytes + 6, 4);
    if (size == ShutdownBytes) return code == Shutdown && GetBe(bytes + 10, 2) == 0;
    return code == GetCapability && GetBe(bytes + 10, 4) == CapProperties &&
           AllowedProperty(GetBe(bytes + 14, 4)) && GetBe(bytes + 18, 4) == 1;
}

inline void Header(uint8_t* bytes, uint32_t size, uint32_t code) {
    PutBe(bytes, 2, NoSessions);
    PutBe(bytes + 2, 4, size);
    PutBe(bytes + 6, 4, code);
}

inline void MakeGet(uint8_t (&bytes)[GetBytes], Property property) {
    Header(bytes, GetBytes, GetCapability);
    PutBe(bytes + 10, 4, CapProperties);
    PutBe(bytes + 14, 4, uint32_t(property));
    PutBe(bytes + 18, 4, 1);
}

inline void MakeShutdown(uint8_t (&bytes)[ShutdownBytes]) {
    Header(bytes, ShutdownBytes, Shutdown);
    PutBe(bytes + 10, 2, 0);
}

inline bool ResponseSize(const uint8_t* bytes, uint32_t& size) {
    size = GetBe(bytes + 2, 4);
    return GetBe(bytes, 2) == NoSessions && size >= HeaderBytes && size <= PropertyBytes;
}

inline TpmResult ParseResponse(const uint8_t* bytes, uint32_t size, const uint8_t* command,
                               uint32_t& tpmRc, uint32_t& value) {
    uint32_t advertised = 0;
    if (size < HeaderBytes || !ResponseSize(bytes, advertised) || size != advertised)
        return TpmResult::InvalidResponse;
    tpmRc = GetBe(bytes + 6, 4);
    if (tpmRc) return size == HeaderBytes ? TpmResult::DeviceError : TpmResult::InvalidResponse;
    if (GetBe(command + 6, 4) == Shutdown)
        return size == HeaderBytes ? TpmResult::Success : TpmResult::InvalidResponse;
    if (size != PropertyBytes || bytes[10] > 1 || GetBe(bytes + 11, 4) != CapProperties ||
        GetBe(bytes + 15, 4) != 1 || GetBe(bytes + 19, 4) != GetBe(command + 14, 4))
        return TpmResult::InvalidResponse;
    value = GetBe(bytes + 23, 4);
    return TpmResult::Success;
}

constexpr uint64_t LocalityZeroBase = 0xfed40000;
constexpr uint32_t CrbControlOffset = 0x40;

struct Table {
    uint32_t method;
    uint64_t control;
};

// PC Client fixed aperture only. A descriptor for a different resource is
// still reportable, but does not prove that resource belongs to locality 0.
inline bool FixedLocalityZero(const Table& table) {
    if (table.method == 6) return !table.control || table.control == LocalityZeroBase;
    return table.method == 7 && table.control == LocalityZeroBase + CrbControlOffset;
}

inline bool ParseTpm2Prefix(const uint8_t* bytes, uint32_t length, Table& table) {
    // ACPI TPM2 revisions 3 through 6: ACPI header, platform class, control area, start method.
    if (length != 52 || bytes[8] < 3 || bytes[8] > 6) return false;
    table = {uint32_t(GetLe(bytes + 48, 4)), GetLe(bytes + 40, 8)};
    return true;
}

} // namespace brook::tpm
