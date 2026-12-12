#pragma once
// RTX default-loader promotion (12 Dec design): the signed request names only
// the staged candidate's SHA-256. Whatever EFI/BOOT/BOOTX64.EFI currently is
// gets backed up as EFI/BOOT/B<ITS SHA-256>.EFI first, then the default's data
// is exchanged with a verified temporary copy of the candidate.
//
// Esp is the filesystem adapter (FatFs in the kernel, a fake in host tests):
//   int  Hash(const char* name, uint8_t out[32])  0, -2 missing, <0 unreadable or not MZ
//   int  Copy(const char* from, const char* to, const uint8_t expected[32])
//        create `to` (absent) from `from`, hashing while copying; -116 on a mismatch
//   int  Exchange(const char* a, const char* b)    swap file data (one directory-sector write)
//   int  Unlink(const char* name)
//   bool Flush()
#include <stdint.h>

namespace brook::rtx_loader_promotion {

inline constexpr char DefaultName[] = "BOOTX64.EFI";
inline constexpr char TemporaryName[] = "PROMOTE.TMP";
inline constexpr unsigned NameBytes = 70;
inline constexpr int Missing = -2, Busy = -16, Invalid = -22, Io = -5, Mismatch = -116;

inline void Name(char (&name)[NameBytes], const uint8_t hash[32])
{
    static constexpr char hex[] = "0123456789ABCDEF";
    name[0] = 'B';
    for (unsigned i = 0; i < 32; ++i) {
        name[1 + 2 * i] = hex[hash[i] >> 4];
        name[2 + 2 * i] = hex[hash[i] & 15];
    }
    name[65] = '.'; name[66] = 'E'; name[67] = 'F'; name[68] = 'I'; name[69] = 0;
}

inline bool Same(const uint8_t* a, const uint8_t* b)
{
    unsigned difference = 0;
    for (unsigned i = 0; i < 32; ++i) difference |= a[i] ^ b[i];
    return !difference;
}

struct Result {
    int error = Io;
    bool previousKnown = false;   // previous[] holds the old default's SHA-256
    bool backupCreated = false;   // false: an identical backup already existed
    uint8_t previous[32]{};
};

template<typename Esp>
Result Promote(Esp& esp, const uint8_t candidate[32])
{
    Result r{};
    uint8_t found[32];
    // 1. The current default, whatever it is, must be a readable EFI image.
    if (const int read = esp.Hash(DefaultName, r.previous)) { r.error = read; return r; }
    r.previousKnown = true;
    if (Same(r.previous, candidate)) { r.error = Invalid; return r; }   // already the default
    // 2. The staged candidate must be exactly the signed bytes.
    char staged[NameBytes], backup[NameBytes];
    Name(staged, candidate);
    if (const int read = esp.Hash(staged, found)) { r.error = read; return r; }
    if (!Same(found, candidate)) { r.error = Mismatch; return r; }
    // 3. Back up the current default (or accept an identical existing copy).
    Name(backup, r.previous);
    const int existing = esp.Hash(backup, found);
    if (existing == Missing) {
        if (const int copied = esp.Copy(DefaultName, backup, r.previous)) {
            (void)esp.Unlink(backup);
            r.error = copied;
            return r;
        }
        r.backupCreated = true;
        if (!esp.Flush() || esp.Hash(backup, found) || !Same(found, r.previous)) { r.error = Io; return r; }
    } else if (existing) {
        r.error = existing;
        return r;
    } else if (!Same(found, r.previous)) {
        r.error = Mismatch;   // different bytes under the content-addressed name
        return r;
    }
    // 4. A verified temporary copy of the candidate, then exchange the data.
    const int temporary = esp.Hash(TemporaryName, found);
    if (temporary != Missing) { r.error = temporary == 0 || temporary == Invalid ? Busy : temporary; return r; }
    if (const int copied = esp.Copy(staged, TemporaryName, candidate)) {
        (void)esp.Unlink(TemporaryName);
        r.error = copied;
        return r;
    }
    if (!esp.Flush() || esp.Hash(TemporaryName, found) || !Same(found, candidate)) {
        (void)esp.Unlink(TemporaryName);
        r.error = Io;
        return r;
    }
    // A failed publication may already have changed the default: leave every
    // copy (backup, candidate, temporary) for read-only inspection.
    if (esp.Exchange(DefaultName, TemporaryName)) { r.error = Io; return r; }
    if (esp.Hash(DefaultName, found) || !Same(found, candidate) ||
        esp.Hash(backup, found) || !Same(found, r.previous)) { r.error = Io; return r; }
    if (esp.Unlink(TemporaryName) || !esp.Flush()) { r.error = Io; return r; }
    r.error = 0;
    return r;
}

} // namespace brook::rtx_loader_promotion
