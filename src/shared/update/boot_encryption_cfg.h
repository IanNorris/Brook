#pragma once
// ENCBOOT proof carried in a set's BROOK.CFG (reseal option B, 13 Dec).
//
// The RTX stick updater installs, archives (PREV/, PREV2/) and verifies seven
// set files, BROOK.CFG among them, so a proof line in BROOK.CFG travels with
// its kernel/INITRD pair without a new manifest format, and the loader binary
// no longer has to embed a per-set proof (which made every set a new PCR 4).
//
//   ENCBOOT=<312 lowercase hex digits>     one signed ENCBOOT.BIN v2 (156 bytes)
//
// The line only carries bytes: the loader verifies them exactly like an
// ENCBOOT.BIN file (compiled authority key, floor, this exact pair). A wrong,
// stale or tampered line simply fails verification and the volume stays
// locked. The loader's own config parser ignores the key.
#include <stdint.h>

namespace brook::boot_encryption {

inline constexpr unsigned CfgProofBytes = 156;
inline constexpr char CfgProofKey[] = "ENCBOOT";

// Returns true and fills out[156] when exactly one well-formed ENCBOOT line
// exists. Lines may end in LF or CRLF; leading spaces are allowed.
inline bool FindCfgProof(const uint8_t* cfg, uint64_t bytes, uint8_t (&out)[CfgProofBytes])
{
    if (!cfg) return false;
    unsigned found = 0;
    uint64_t pos = 0;
    while (pos < bytes) {
        uint64_t start = pos;
        while (pos < bytes && cfg[pos] != '\n' && cfg[pos] != '\r') ++pos;
        const uint64_t end = pos;
        while (pos < bytes && (cfg[pos] == '\n' || cfg[pos] == '\r')) ++pos;
        while (start < end && cfg[start] == ' ') ++start;
        constexpr unsigned keyBytes = sizeof(CfgProofKey) - 1;
        if (end - start < keyBytes + 1) continue;
        bool key = cfg[start + keyBytes] == '=';
        for (unsigned i = 0; key && i < keyBytes; ++i) key = cfg[start + i] == uint8_t(CfgProofKey[i]);
        if (!key) continue;
        uint64_t value = start + keyBytes + 1, last = end;
        while (last > value && (cfg[last - 1] == ' ' || cfg[last - 1] == '\t')) --last;
        if (last - value != 2 * CfgProofBytes) return false;
        if (found++) return false;   // two proofs: ambiguous
        for (unsigned i = 0; i < CfgProofBytes; ++i) {
            uint8_t byte = 0;
            for (unsigned k = 0; k < 2; ++k) {
                const uint8_t c = cfg[value + 2 * i + k];
                uint8_t v;
                if (c >= '0' && c <= '9') v = uint8_t(c - '0');
                else if (c >= 'a' && c <= 'f') v = uint8_t(c - 'a' + 10);
                else return false;
                byte = uint8_t(byte << 4 | v);
            }
            out[i] = byte;
        }
    }
    return found == 1;
}

} // namespace brook::boot_encryption
