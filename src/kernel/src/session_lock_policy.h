#pragma once
#include <stdint.h>

namespace brook {

enum class LockCredential : uint8_t { Absent, Password, Invalid };
enum class LockResult : uint8_t { Idle, Checking, Incorrect, Unavailable, Verified };
inline constexpr uint32_t LockPasswordMax = 96;

struct LockRetry {
    uint64_t until = 0;
    uint8_t failures = 0;

    bool Ready(uint64_t now) const { return now >= until; }
    void Failed(uint64_t now)
    {
        if (failures < 6) ++failures;
        until = now + (uint64_t{500} << failures);
    }
};

inline constexpr uint8_t LockRecordMagic[] = {'B','R','K','L','C','K',1,0};
struct LockRecord {
    uint8_t magic[8];
    uint8_t salt[16];
    uint8_t digest[32];
};
static_assert(sizeof(LockRecord) == 56);
inline constexpr uint32_t LockWorkKiB = 64 * 1024;

inline bool LockRecordValid(const LockRecord& record)
{
    uint8_t salt = 0, digest = 0;
    for (unsigned i = 0; i < sizeof(record.magic); ++i)
        if (record.magic[i] != LockRecordMagic[i]) return false;
    for (auto byte : record.salt) salt |= byte;
    for (auto byte : record.digest) digest |= byte;
    return salt && digest;
}

bool LockVerifyPassword(const LockRecord& record, const uint8_t* password, uint32_t length, void* work);

} // namespace brook
