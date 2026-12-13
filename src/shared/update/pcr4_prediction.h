#pragma once
// PCR 4 prediction for a staged EFI loader (reseal option C, 13 Dec).
//
// Firmware measures each boot application into PCR 4 as an
// EV_EFI_BOOT_SERVICES_APPLICATION event whose SHA-256 digest is the
// Authenticode (PE/COFF) image hash of the file it loaded (EDK2
// MeasureBootPeCoff.c, Tcg2MeasurePeImage). The loader hands the kernel the
// SHA-256 digests of every PCR 4 event of this boot plus the PCR values it read
// before the cap. The kernel then:
//   1. replays the digests and requires the replay to equal the PCR 4 read
//      (the log is complete and in order);
//   2. requires exactly one boot-application event, whose digest equals the
//      Authenticode hash this code computes over the current default loader
//      file (our hash agrees with the firmware's for this loader);
//   3. replays again with that digest replaced by the candidate's hash.
// Any mismatch refuses the prediction (fail closed: the next boot asks for
// the recovery key once, as before).
//
// Freestanding, header-only: loader, kernel and host tests.
#include <stdint.h>
#include "payload.h"

namespace brook::pcr4 {

inline constexpr uint32_t EvBootServicesApplication = 0x80000003u;
inline constexpr uint32_t EvNoAction = 0x00000003u;
inline constexpr unsigned MaxEvents = 16;

struct Event {
    uint32_t type;
    uint32_t reserved;
    uint8_t sha256[32];
};

inline uint16_t Le16(const uint8_t* p) { return uint16_t(p[0] | p[1] << 8); }
inline uint32_t Le32(const uint8_t* p) { return uint32_t(p[0]) | uint32_t(p[1]) << 8 | uint32_t(p[2]) << 16 | uint32_t(p[3]) << 24; }

inline bool Same32(const uint8_t* a, const uint8_t* b)
{
    uint8_t d = 0;
    for (unsigned i = 0; i < 32; ++i) d |= uint8_t(a[i] ^ b[i]);
    return !d;
}

// ---- Authenticode SHA-256 of a PE/COFF file (unsigned or signed) ----

enum class PeError : int { None = 0, Short, NotMz, NotPe, Magic, Headers, Sections };

inline PeError Authenticode(const uint8_t* image, uint64_t size, uint8_t out[32])
{
    if (!image || size < 0x40) return PeError::Short;
    if (image[0] != 'M' || image[1] != 'Z') return PeError::NotMz;
    const uint32_t pe = Le32(image + 0x3c);
    if (pe > size || size - pe < 24 + 2) return PeError::NotPe;
    if (image[pe] != 'P' || image[pe + 1] != 'E' || image[pe + 2] || image[pe + 3]) return PeError::NotPe;
    const uint16_t sections = Le16(image + pe + 6);
    const uint16_t optionalBytes = Le16(image + pe + 20);
    const uint64_t opt = uint64_t(pe) + 24;
    if (opt + optionalBytes > size || optionalBytes < 2) return PeError::Headers;
    const uint16_t magic = Le16(image + opt);
    uint64_t rvaCountAt, directories;
    if (magic == 0x10b) { rvaCountAt = opt + 92; directories = opt + 96; }
    else if (magic == 0x20b) { rvaCountAt = opt + 108; directories = opt + 112; }
    else return PeError::Magic;
    if (rvaCountAt + 4 > opt + optionalBytes || opt + 64 + 4 > opt + optionalBytes) return PeError::Headers;
    const uint64_t checksum = opt + 64;
    const uint32_t rvaCount = Le32(image + rvaCountAt);
    const uint64_t headers = Le32(image + opt + 60);   // SizeOfHeaders
    const uint64_t sectionTable = opt + optionalBytes;
    if (headers > size || headers < sectionTable + uint64_t(sections) * 40 || sectionTable + uint64_t(sections) * 40 > size)
        return PeError::Headers;
    const bool hasCert = rvaCount > 4;
    const uint64_t certDir = directories + 4 * 8;
    if (hasCert && (certDir + 8 > opt + optionalBytes)) return PeError::Headers;
    const uint32_t certSize = hasCert ? Le32(image + certDir + 4) : 0;

    BrookSha256 h;
    BrookShaInit(&h);
    BrookShaAdd(&h, image, BrookUpdateSize(checksum));
    if (hasCert) {
        BrookShaAdd(&h, image + checksum + 4, BrookUpdateSize(certDir - (checksum + 4)));
        BrookShaAdd(&h, image + certDir + 8, BrookUpdateSize(headers - (certDir + 8)));
    } else {
        BrookShaAdd(&h, image + checksum + 4, BrookUpdateSize(headers - (checksum + 4)));
    }
    uint64_t hashed = headers;
    // Sections in ascending PointerToRawData (a selection pass; at most 96).
    if (sections > 96) return PeError::Sections;
    uint64_t lastPointer = 0;
    unsigned lastIndex = ~0u;
    for (unsigned n = 0; n < sections; ++n) {
        unsigned best = ~0u;
        uint64_t bestPointer = 0;
        for (unsigned i = 0; i < sections; ++i) {
            const uint8_t* s = image + sectionTable + uint64_t(i) * 40;
            const uint64_t pointer = Le32(s + 20);
            const bool after = lastIndex == ~0u || pointer > lastPointer || (pointer == lastPointer && i > lastIndex);
            if (!after) continue;
            if (best == ~0u || pointer < bestPointer) { best = i; bestPointer = pointer; }
        }
        if (best == ~0u) return PeError::Sections;
        lastIndex = best;
        lastPointer = bestPointer;
        const uint8_t* s = image + sectionTable + uint64_t(best) * 40;
        const uint64_t raw = Le32(s + 16);
        if (!raw) continue;
        if (bestPointer > size || raw > size - bestPointer) return PeError::Sections;
        BrookShaAdd(&h, image + bestPointer, BrookUpdateSize(raw));
        hashed += raw;
    }
    // Trailing data (debug info, appended data), excluding a certificate table.
    if (size > hashed) {
        const uint64_t tail = size - hashed;
        if (!hasCert || !certSize) BrookShaAdd(&h, image + hashed, BrookUpdateSize(tail));
        else if (tail > certSize) BrookShaAdd(&h, image + hashed, BrookUpdateSize(tail - certSize));
    }
    BrookShaFinish(&h, out);
    return PeError::None;
}

// ---- TCG2 crypto-agile event log: SHA-256 digests of PCR 4 events ----

enum class LogError : int { None = 0, Short, SpecId, NoSha256, Truncated, TooMany };

// log: EFI_TCG2_EVENT_LOG_FORMAT_TCG_2 bytes from the first (Spec ID) event;
// bytes bounds every read; parsing stops after the entry that starts at
// offset lastEntry (GetEventLog's EventLogLastEntry), or at the end of bytes
// when lastEntry is ~0. Collects PCR `pcr` events in log order (EV_NO_ACTION
// entries are not extended and are skipped).
inline LogError ReadPcrEvents(const uint8_t* log, uint64_t bytes, uint32_t pcr, Event* out, unsigned capacity,
                              unsigned& count, uint64_t lastEntry = ~uint64_t{0})
{
    count = 0;
    if (!log || bytes < 32) return LogError::Short;
    // TCG_PCR_EVENT (SHA-1 format) header: pcr u32, type u32, digest[20], size u32, event.
    const uint32_t firstSize = Le32(log + 28);
    if (Le32(log + 4) != EvNoAction || firstSize > bytes - 32 || firstSize < 24 + 4) return LogError::SpecId;
    const uint8_t* spec = log + 32;
    static constexpr char signature[] = "Spec ID Event03";
    for (unsigned i = 0; i < 16; ++i)
        if (spec[i] != uint8_t(signature[i])) return LogError::SpecId;
    const uint32_t algorithms = Le32(spec + 24);
    if (algorithms == 0 || algorithms > 8 || 28 + uint64_t(algorithms) * 4 > firstSize) return LogError::SpecId;
    uint16_t ids[8], sizes[8];
    bool sha256 = false;
    for (uint32_t a = 0; a < algorithms; ++a) {
        ids[a] = Le16(spec + 28 + 4 * a);
        sizes[a] = Le16(spec + 30 + 4 * a);
        if (ids[a] == 0x000b && sizes[a] == 32) sha256 = true;
        if (!sizes[a] || sizes[a] > 64) return LogError::SpecId;
    }
    if (!sha256) return LogError::NoSha256;
    uint64_t at = 32 + uint64_t(firstSize);
    while (at < bytes && at <= lastEntry) {
        if (bytes - at < 12) return LogError::Truncated;
        const uint32_t index = Le32(log + at), type = Le32(log + at + 4), digests = Le32(log + at + 8);
        if (index == 0xffffffffu && type == 0xffffffffu) break;   // unused space after the last entry
        uint64_t p = at + 12;
        const uint8_t* found = nullptr;
        if (digests == 0 || digests > algorithms) return LogError::Truncated;
        for (uint32_t d = 0; d < digests; ++d) {
            if (bytes - p < 2) return LogError::Truncated;
            const uint16_t id = Le16(log + p);
            uint16_t size = 0;
            for (uint32_t a = 0; a < algorithms; ++a) if (ids[a] == id) size = sizes[a];
            if (!size || bytes - p - 2 < size) return LogError::Truncated;
            if (id == 0x000b) found = log + p + 2;
            p += 2 + size;
        }
        if (bytes - p < 4) return LogError::Truncated;
        const uint32_t eventSize = Le32(log + p);
        if (eventSize > bytes - p - 4) return LogError::Truncated;
        p += 4 + eventSize;
        if (index == pcr && type != EvNoAction) {
            if (!found) return LogError::NoSha256;
            if (count == capacity) return LogError::TooMany;
            out[count].type = type;
            out[count].reserved = 0;
            for (unsigned i = 0; i < 32; ++i) out[count].sha256[i] = found[i];
            ++count;
        }
        at = p;
    }
    return LogError::None;
}

// ---- Replay and prediction ----

inline void Extend(uint8_t pcr[32], const uint8_t digest[32])
{
    BrookSha256 h;
    BrookShaInit(&h);
    BrookShaAdd(&h, pcr, 32);
    BrookShaAdd(&h, digest, 32);
    BrookShaFinish(&h, pcr);
}

// Replay with the boot application at `replace` (or none: ~0u) measured as
// `digest` instead.
inline void Replay(const Event* events, unsigned count, unsigned replace, const uint8_t* digest, uint8_t out[32])
{
    for (unsigned i = 0; i < 32; ++i) out[i] = 0;
    for (unsigned i = 0; i < count; ++i) Extend(out, i == replace ? digest : events[i].sha256);
}

enum class Prediction : int {
    Ok = 0, NoEvents, ReplayMismatch, NoApplication, SeveralApplications, CurrentMismatch, Unchanged
};

inline const char* PredictionName(Prediction p)
{
    switch (p) {
    case Prediction::Ok: return "ok";
    case Prediction::NoEvents: return "no-events";
    case Prediction::ReplayMismatch: return "log-replay-mismatch";
    case Prediction::NoApplication: return "no-boot-application";
    case Prediction::SeveralApplications: return "several-boot-applications";
    case Prediction::CurrentMismatch: return "current-loader-hash-mismatch";
    case Prediction::Unchanged: return "candidate-is-current";
    }
    return "unknown";
}

// current: Authenticode of the loader that booted (the default file);
// candidate: Authenticode of the staged loader. predicted receives PCR 4 for
// a boot of the candidate along the same firmware path.
inline Prediction Predict(const Event* events, unsigned count, const uint8_t pcr4[32], const uint8_t current[32],
                          const uint8_t candidate[32], uint8_t predicted[32])
{
    if (!count) return Prediction::NoEvents;
    uint8_t replayed[32];
    Replay(events, count, ~0u, nullptr, replayed);
    if (!Same32(replayed, pcr4)) return Prediction::ReplayMismatch;
    unsigned application = ~0u, applications = 0;
    for (unsigned i = 0; i < count; ++i)
        if (events[i].type == EvBootServicesApplication) { application = i; ++applications; }
    if (!applications) return Prediction::NoApplication;
    if (applications > 1) return Prediction::SeveralApplications;
    if (!Same32(events[application].sha256, current)) return Prediction::CurrentMismatch;
    if (Same32(current, candidate)) return Prediction::Unchanged;
    Replay(events, count, application, candidate, predicted);
    return Prediction::Ok;
}

} // namespace brook::pcr4
