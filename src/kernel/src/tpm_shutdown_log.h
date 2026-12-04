#pragma once

#include "panic_journal.h"
#include "tpm.h"

namespace brook {

constexpr unsigned TpmShutdownLogBytes = 100;
struct TpmShutdownLog {
    uint64_t sequence = 0;
    uint64_t timestamp = 0;
    char bootId[33]{};
    TpmTransport transport = TpmTransport::None;
    TpmShutdownResult attempt{};
};

inline bool TpmShutdownLogBootId(const char* id) {
    bool nonzero = false;
    for (unsigned i = 0; i < 32; ++i) {
        const char c = id[i];
        if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) return false;
        nonzero |= c != '0';
    }
    return nonzero && id[32] == 0;
}

inline void TpmShutdownLogEncode(uint8_t (&out)[TpmShutdownLogBytes], const TpmShutdownLog& record) {
    for (auto& byte : out) byte = 0;
    constexpr char magic[] = "BRKTPMS1";
    for (unsigned i = 0; i < 8; ++i) out[i] = magic[i];
    PanicJournalPut32(out + 8, 1);
    const auto& attempt = record.attempt;
    const auto& snapshot = attempt.finalCrb;
    PanicJournalPut32(out + 12, (snapshot.valid ? 1u : 0u) | (attempt.previousLockoutCounter.valid ? 2u : 0u));
    PanicJournalPut64(out + 16, record.sequence);
    PanicJournalPut64(out + 24, record.timestamp);
    for (unsigned i = 0; i < 32; ++i) out[32 + i] = record.bootId[i];
    out[64] = uint8_t(attempt.result);
    out[65] = uint8_t(record.transport);
    PanicJournalPut32(out + 68, attempt.tpmRc);
    if (attempt.previousLockoutCounter.valid) PanicJournalPut32(out + 72, attempt.previousLockoutCounter.value);
    if (snapshot.valid) {
        PanicJournalPut32(out + 76, snapshot.localState);
        PanicJournalPut32(out + 80, snapshot.localStatus);
        PanicJournalPut32(out + 84, snapshot.status);
        PanicJournalPut32(out + 88, snapshot.start);
        PanicJournalPut32(out + 92, snapshot.request);
    }
    PanicJournalPut32(out + 96, PanicJournalCrc(out, 96));
}

inline TpmShutdownLog TpmShutdownLogDecode(const uint8_t* bytes, unsigned count) {
    if (!bytes || count != TpmShutdownLogBytes) return {};
    constexpr char magic[] = "BRKTPMS1";
    for (unsigned i = 0; i < 8; ++i) if (bytes[i] != magic[i]) return {};
    if (PanicJournalGet32(bytes + 8) != 1 ||
        PanicJournalGet32(bytes + 96) != PanicJournalCrc(bytes, 96) ||
        bytes[64] >= uint8_t(TpmResult::Quiesced) ||
        bytes[65] > uint8_t(TpmTransport::AcpiStart) || bytes[66] || bytes[67]) return {};
    const uint32_t flags = PanicJournalGet32(bytes + 12);
    if ((flags & ~3u) || ((flags & 1) && bytes[65] != uint8_t(TpmTransport::Crb))) return {};
    TpmShutdownLog record{};
    record.sequence = PanicJournalGet64(bytes + 16);
    record.timestamp = PanicJournalGet64(bytes + 24);
    for (unsigned i = 0; i < 32; ++i) record.bootId[i] = char(bytes[32 + i]);
    if (!record.sequence || !TpmShutdownLogBootId(record.bootId)) return {};
    record.transport = TpmTransport(bytes[65]);
    auto& attempt = record.attempt;
    attempt.result = TpmResult(bytes[64]);
    attempt.tpmRc = PanicJournalGet32(bytes + 68);
    if ((attempt.result == TpmResult::DeviceError) != (attempt.tpmRc != 0)) return {};
    if (flags & 2) attempt.previousLockoutCounter = {PanicJournalGet32(bytes + 72), true};
    if (flags & 1) {
        attempt.finalCrb = {true, PanicJournalGet32(bytes + 76), PanicJournalGet32(bytes + 80),
                           PanicJournalGet32(bytes + 84), PanicJournalGet32(bytes + 88),
                           PanicJournalGet32(bytes + 92)};
    }
    return record;
}

// Equal nonzero generations cannot be produced by the alternating writer.
inline int TpmShutdownLogNewest(const TpmShutdownLog (&slots)[2]) {
    const auto a = slots[0].sequence, b = slots[1].sequence;
    return a == b ? -1 : a > b ? 0 : 1;
}

enum class TpmShutdownAssociation { Reject, Unknown, PreviousBoot };
inline TpmShutdownAssociation TpmShutdownLogAssociate(const TpmShutdownLog& record,
                                                      const char (&current)[33], const char (&anchor)[33]) {
    if (!record.sequence || !TpmShutdownLogBootId(record.bootId)) return TpmShutdownAssociation::Reject;
    const auto same = [&](const char* id) {
        for (unsigned i = 0; i < 32; ++i) if (id[i] != record.bootId[i]) return false;
        return true;
    };
    if (same(current)) return TpmShutdownAssociation::Reject;
    if (!TpmShutdownLogBootId(anchor)) return TpmShutdownAssociation::Unknown;
    return same(anchor) ? TpmShutdownAssociation::PreviousBoot : TpmShutdownAssociation::Reject;
}

template<class Io>
inline int TpmShutdownLogCommit(Io& io, TpmShutdownLog record, const TpmShutdownLog (&slots)[2]) {
    const int newest = TpmShutdownLogNewest(slots);
    if (newest < 0 && (slots[0].sequence || slots[1].sequence)) return -22;
    const auto previous = newest < 0 ? 0 : slots[newest].sequence;
    if (previous == ~uint64_t{0}) return -22;
    record.sequence = previous + 1;
    uint8_t bytes[TpmShutdownLogBytes], check[TpmShutdownLogBytes];
    TpmShutdownLogEncode(bytes, record);
    if (!TpmShutdownLogDecode(bytes, sizeof(bytes)).sequence) return -22;
    const unsigned slot = newest < 0 ? 0 : 1u - unsigned(newest);
    if (!io.Write(slot, bytes) || !io.Flush() || !io.Read(slot, check)) return -5;
    for (unsigned i = 0; i < sizeof(bytes); ++i) if (check[i] != bytes[i]) return -5;
    return 0;
}
} // namespace brook
