#include "brook_random.h"

#include <cerrno>
#include <cstdlib>
#include <openssl/mem.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/syscall.h>
#include <unistd.h>

// Link the dedicated worker with --wrap=RAND_bytes. BoringSSL's SPAKE2
// samples its private scalar through RAND_bytes without using its return.
extern "C" int __wrap_RAND_bytes(uint8_t* output, size_t length)
{
#if defined(BROOK_PAIRING_WORKER)
    constexpr unsigned flags = BROOK_GRND_STRONG_ONLY;
#else
    constexpr unsigned flags = 0;  // Linux host fixture, whose getrandom is strong.
#endif
    size_t at = 0;
    while (at < length) {
        const long size = syscall(SYS_getrandom, output + at, length - at, flags);
        if (size < 0 && errno == EINTR) continue;
        if (size <= 0) {
            OPENSSL_cleanse(output, length);
            _Exit(75);
        }
        at += size_t(size);
    }
    return 1;
}
