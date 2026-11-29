#include "session_lock_policy.h"
#include "monocypher.h"

namespace brook {

bool LockVerifyPassword(const LockRecord& record, const uint8_t* password, uint32_t length, void* work)
{
    if (!LockRecordValid(record) || !password || !length || length > LockPasswordMax || !work) return false;
    uint8_t digest[32];
    const crypto_argon2_config config{CRYPTO_ARGON2_ID, LockWorkKiB, 3, 1};
    const crypto_argon2_inputs input{password, record.salt, length, sizeof(record.salt)};
    crypto_argon2(digest, sizeof(digest), work, config, input, crypto_argon2_no_extras);
    const bool match = crypto_verify32(digest, record.digest) == 0;
    crypto_wipe(digest, sizeof(digest));
    return match;
}

} // namespace brook
