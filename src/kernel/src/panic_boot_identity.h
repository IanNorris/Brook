#pragma once

#include "boot_protocol/boot_protocol.h"

namespace brook {

// One immutable identity per boot. Panic may interrupt the publisher, so a
// reader can use only the completed state and never waits for it.
class PanicBootIdentity {
public:
    static constexpr uint32_t Tag = 0xA300000C;
    static constexpr uint32_t ValueBytes = 52;
    static constexpr uint32_t RecordBytes = 8 + ValueBytes;

    void Publish(const BootVerifiedKernel& kernel, const uint8_t (&bootId)[16], bool bridgeReady)
    {
        if (!bridgeReady || !BootVerifiedKernelValid(kernel)) return;
        uint8_t nonzero = 0;
        for (const auto byte : bootId) nonzero |= byte;
        if (!nonzero) return;
        uint32_t expected = 0;
        if (!__atomic_compare_exchange_n(&state_, &expected, 1, false,
                                         __ATOMIC_RELAXED, __ATOMIC_RELAXED)) return;
        for (unsigned i = 0; i < sizeof(bootId_); ++i) bootId_[i] = bootId[i];
        for (unsigned i = 0; i < sizeof(kernelSha256_); ++i) kernelSha256_[i] = kernel.sha256[i];
        __atomic_store_n(&state_, 2, __ATOMIC_RELEASE);
    }

    uint32_t Append(uint8_t* out, uint32_t capacity) const
    {
        if (!out || capacity < RecordBytes || __atomic_load_n(&state_, __ATOMIC_ACQUIRE) != 2)
            return 0;
        constexpr uint8_t header[]{static_cast<uint8_t>(Tag), static_cast<uint8_t>(Tag >> 8),
            static_cast<uint8_t>(Tag >> 16), static_cast<uint8_t>(Tag >> 24),
            ValueBytes, 0, 0, 0, 1, 0, 0, 0}; // Length, version and reserved are little-endian.
        static_assert(sizeof(header) + sizeof(bootId_) + sizeof(kernelSha256_) == RecordBytes);
        for (unsigned i = 0; i < sizeof(header); ++i) *out++ = header[i];
        for (const auto byte : bootId_) *out++ = byte;
        for (const auto byte : kernelSha256_) *out++ = byte;
        return RecordBytes;
    }

private:
    uint32_t state_ = 0;
    uint8_t bootId_[16]{};
    uint8_t kernelSha256_[32]{};
};

} // namespace brook
