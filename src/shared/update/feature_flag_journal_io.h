#pragma once
#include "feature_flag_trial.h"

namespace brook::features {

enum class JournalRead { Present, Missing, Error };
enum class JournalWrite { Committed, Stale, Invalid, ReadFailed, WriteFailed, FlushFailed, VerifyFailed };

using JournalBytes = uint8_t[kJournalBytes];

// The storage owner serializes all transitions and binds these two slots to
// the feature journal files on a single ESP. A short or oversized file is
// Present with an invalid Record, while media errors must be reported as Error.
struct JournalIo {
    void* context;
    JournalRead (*read)(void*, unsigned, JournalBytes&, BrookUpdateSize&);
    bool (*write)(void*, unsigned, const JournalBytes&);
    bool (*flush)(void*);
};

// Publish into the older slot and keep the current valid copy intact. A
// failed or ambiguous commit never authorizes the caller to apply a trial.
inline JournalWrite PersistJournal(const JournalIo& io, const Journal& expected,
                                   const TrialState& next) {
    JournalBytes proposed{};
    if (expected.revision == ~uint64_t{0} ||
        !EncodeJournal({expected.revision + 1, next}, proposed))
        return JournalWrite::Invalid;

    JournalBytes bytes[2]{};
    Record files[2]{};
    JournalRead status[2]{};
    for (unsigned i = 0; i < 2; ++i) {
        BrookUpdateSize size = 0;
        status[i] = io.read(io.context, i, bytes[i], size);
        if (status[i] == JournalRead::Error) return JournalWrite::ReadFailed;
        if (status[i] == JournalRead::Present && size <= kJournalBytes)
            files[i] = {bytes[i], size};
    }

    const auto current = NewestJournal(files[0], files[1]);
    if (current.revision != expected.revision) return JournalWrite::Stale;
    if (!current.revision &&
        (status[0] != JournalRead::Missing || status[1] != JournalRead::Missing))
        return JournalWrite::Invalid;

    unsigned target = 0;
    if (current.revision) {
        const unsigned active = DecodeJournal(files[0]).revision == current.revision ? 0 : 1;
        JournalBytes expectedBytes{};
        if (!EncodeJournal(expected, expectedBytes) ||
            !BrookUpdateEqual(files[active].data, expectedBytes, kJournalBytes))
            return JournalWrite::Stale;
        target = 1 - active;
    }
    if (!io.write(io.context, target, proposed)) return JournalWrite::WriteFailed;
    if (!io.flush(io.context)) return JournalWrite::FlushFailed;
    BrookUpdateSize verifiedSize = 0;
    JournalBytes verified{};
    if (io.read(io.context, target, verified, verifiedSize) != JournalRead::Present ||
        verifiedSize != kJournalBytes || !BrookUpdateEqual(verified, proposed, kJournalBytes))
        return JournalWrite::VerifyFailed;
    return JournalWrite::Committed;
}

} // namespace brook::features
