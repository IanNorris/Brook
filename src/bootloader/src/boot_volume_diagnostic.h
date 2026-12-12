#pragma once
// Compact ASCII diagnostics for the loader's TPM steps (T2f, 12 Dec): the
// TPM-only unlock attempt and the reseal/enrolment after a human unlock. The
// same text goes on screen and into LOADER.TXT (tpm=...). Pure formatting,
// host-tested in src/tests/test_boot_volume_diagnostic.
#include <stdint.h>

#include "../../kernel/src/tpm2/tpm2_brkvol.h"

namespace brook::bootloader {

// Entropy sources XOR-mixed into a random request (bit set).
enum : uint8_t { EntropyEfi = 1, EntropyRdRand = 2, EntropyTpm = 4 };
// Why MeasuredTransport returned "no reliable response".
enum class TransportFault : uint8_t { None, Allowlist, NoProtocol, Submit, Size };

struct TpmDiagnostic {
    bool unlockRan = false;      // a current TPM-only slot existed and was tried
    tpm2::Result unlock{};       // OpenSrk or last unseal result
    int unlockError = 0;         // brkvol_unlock result
    unsigned unlockAttempts = 0; // unseal callback invocations

    bool resealRan = false;
    tpm2::ResealStep step = tpm2::ResealStep::NoLocalSlot;
    int volumeError = 0;
    tpm2::Result tpm{};
    bool p384Listed = false;
    tpm2::Result p384{};         // P-384 CreatePrimary result (Ok: not tried or worked)

    uint8_t entropySources = 0;  // sources mixed into the last successful request
    bool entropyFailed = false;  // some request had too few sources
    bool efiRngLocated = false;  // EFI_RNG_PROTOCOL found
    uint64_t efiRngStatus = 0;   // last GetRNG status (when located)
    bool tpmRngTried = false;
    tpm2::Result tpmRng{};       // last TPM2_GetRandom result
    uint32_t retries = 0;        // TPM RETRY/YIELDED/TESTING resends
    TransportFault fault = TransportFault::None;
    uint32_t faultCommand = 0;
    uint64_t efiStatus = 0;      // SubmitCommand status for TransportFault::Submit
};

inline const char* ResealStepName(tpm2::ResealStep step) {
    using S = tpm2::ResealStep;
    switch (step) {
    case S::Complete: return "Complete";
    case S::NoLocalSlot: return "NoLocalSlot";
    case S::Preconditions: return "Preconditions";
    case S::Tpm: return "Tpm";
    case S::BuildSlot: return "BuildSlot";
    case S::OtherCopyWrite: return "OtherCopyWrite";
    case S::OtherCopyFlush: return "OtherCopyFlush";
    case S::SelectedCopyWrite: return "SelectedCopyWrite";
    case S::SelectedCopyFlush: return "SelectedCopyFlush";
    }
    return "?";
}

// True for the steps that fail before any header byte is written.
inline bool ResealFailedBeforeWrite(tpm2::ResealStep step) {
    using S = tpm2::ResealStep;
    return step == S::Preconditions || step == S::Tpm || step == S::BuildSlot;
}

namespace diagnostic_detail {
struct Out {
    char* p;
    uint32_t cap, n = 0;
    void c(char ch) { if (n + 1 < cap) p[n++] = ch; }
    void s(const char* t) { while (t && *t) c(*t++); }
    void x(uint64_t v) {
        s("0x");
        char b[17];
        int i = 0;
        do { b[i++] = "0123456789abcdef"[v & 15]; v >>= 4; } while (v);
        while (i) c(b[--i]);
    }
    void d(int v) {
        if (v < 0) { c('-'); v = -v; }
        char b[12];
        int i = 0;
        do { b[i++] = char('0' + v % 10); v /= 10; } while (v);
        while (i) c(b[--i]);
    }
    void command(uint32_t code) {
        if (const char* name = tpm2::CommandName(code)) s(name);
        else x(code);
    }
    void result(const tpm2::Result& r) {
        s(tpm2::StatusName(r.status));
        c('/'); command(r.command);
        if (r.status == tpm2::Status::Tpm) { s(" rc="); x(r.rc); }
    }
};
} // namespace diagnostic_detail

// NUL-terminated ASCII; returns the length (truncated to cap - 1). Kept short
// for the 256-byte LOADER.TXT record, e.g.
//   reseal=Complete p384=unlisted rng=rdrand+tpm efirng=absent retry=0
inline uint32_t FormatTpmDiagnostic(const TpmDiagnostic& d, char* out, uint32_t cap) {
    if (!out || !cap) return 0;
    diagnostic_detail::Out o{out, cap};
    if (d.unlockRan) {
        o.s("unseal="); o.result(d.unlock);
        o.s(" err="); o.d(d.unlockError);
        o.s(" n="); o.d(int(d.unlockAttempts));
        o.c(' ');
    }
    if (d.resealRan) {
        o.s("reseal="); o.s(ResealStepName(d.step));
        if (d.volumeError) { o.s(" err="); o.d(d.volumeError); }
        if (d.step == tpm2::ResealStep::Tpm) { o.c(' '); o.result(d.tpm); }
        o.s(" p384=");
        if (!d.p384Listed) o.s("unlisted");
        else if (d.p384.Ok()) o.s("ok");
        else if (d.p384.status == tpm2::Status::Tpm) o.x(d.p384.rc);
        else o.s(tpm2::StatusName(d.p384.status));
        o.c(' ');
    }
    o.s("rng=");
    if (d.entropySources) {
        const char* names[3] = {"efi", "rdrand", "tpm"};
        bool first = true;
        for (unsigned i = 0; i < 3; ++i)
            if (d.entropySources & (1u << i)) { if (!first) o.c('+'); o.s(names[i]); first = false; }
        if (d.entropyFailed) o.s(",failed");
    } else {
        o.s(d.entropyFailed ? "failed" : "unused");
    }
    o.s(" efirng=");
    if (d.efiRngLocated) o.x(d.efiRngStatus);
    else o.s("absent");
    // A working TPM2_GetRandom shows as "+tpm" in rng=; only a failure is spelled out.
    if (d.tpmRngTried && !d.tpmRng.Ok()) {
        o.s(" tpmrng="); o.s(tpm2::StatusName(d.tpmRng.status));
        if (d.tpmRng.status == tpm2::Status::Tpm) { o.s(" rc="); o.x(d.tpmRng.rc); }
    }
    o.s(" retry="); o.d(int(d.retries));
    if (d.fault != TransportFault::None) {
        o.s(" xport=");
        o.s(d.fault == TransportFault::Allowlist ? "allowlist" : d.fault == TransportFault::NoProtocol ? "no-tcg2"
            : d.fault == TransportFault::Submit ? "submit" : "size");
        o.c('/'); o.command(d.faultCommand);
        if (d.fault == TransportFault::Submit) { o.s(" efi="); o.x(d.efiStatus); }
    }
    out[o.n] = 0;
    return o.n;
}

} // namespace brook::bootloader
