#pragma once
#include "../boot_protocol/boot_feature_files.h"
#include "feature_flag_trial.h"

namespace brook::features {
static_assert(BootFeatureRecordMax == kRecordMax);
static_assert(BootFeatureJournalBytes == kJournalBytes);
static_assert(BootFeatureCopies == 2);

template<unsigned Capacity>
Record View(const BootFeatureFile<Capacity>& file) {
    return file.size <= Capacity ? Record{file.bytes, file.size} : Record{};
}

static_assert(kFlagCount <= 64);
using AdmissionMask = uint64_t;

struct FeatureChanges {
    AdmissionMask boot = 0;
    AdmissionMask runtime = 0;
};

inline FeatureChanges CompareFeatures(const Config& before, const Config& after) {
    FeatureChanges changed;
    for (BrookUpdateSize i = 0; i < kFlagCount; ++i) {
        const auto old = before.saved[i], proposed = after.saved[i];
        if (bool(old.data) == bool(proposed.data) && Matches(old, proposed)) continue;
        auto& mask = kFlags[i].phase == Phase::Runtime ? changed.runtime : changed.boot;
        mask |= AdmissionMask{1} << i;
    }
    return changed;
}

inline AdmissionMask RequestedAdmissions(const Config& config) {
    AdmissionMask mask = 0;
    for (BrookUpdateSize i = 0; i < kFlagCount; ++i)
        if (config.saved[i].data) mask |= AdmissionMask{1} << i;
    return mask;
}

inline bool TrialReadyToKeep(AdmissionMask requested, AdmissionMask applied, BootHealth health) {
    return (applied & requested) == requested && health.uptimeMs >= kKeepAfterMs &&
        health.desktopReady && !health.failed;
}

struct BootInspection {
    Journal journal;
    Config good;
    Config proposal;
    bool safe = false;
    Config Selected(bool attemptCommitted) const {
        // Keep needs consumer admissions for every requested key. A kernel
        // with only a partial view can use an already-kept record, not a trial.
        return attemptCommitted && journal.trial.phase == TrialPhase::Booting &&
            proposal.generation && !proposal.unrecognized ? proposal : good;
    }
};

inline BootInspection InspectBootFiles(const BootFeatureFiles& files, const uint8_t esp[16],
                                        Verify verify, void* ctx) {
    BootInspection result{};
    if (files.safe || (files.flags & ~BootFeatureAttemptCommitted)) {
        result.safe = true;
        return result;
    }
    result.journal = NewestJournal(View(files.journal[0]), View(files.journal[1]));
    if (!result.journal.revision) return result;

    const auto& state = result.journal.trial;
    const auto match = [&](const Config& config) {
        const auto id = Identify(config);
        if (Same(id, state.good)) result.good = config;
        if (Same(id, state.proposal)) result.proposal = config;
    };
    for (unsigned i = 0; i < BootFeatureCopies; ++i) {
        Config parsed{};
        if (ParseLocalRecord(View(files.local[i]), esp, parsed, UnknownKeys::KeepKnown) == Error::None) match(parsed);
        if (ParseRecord(View(files.remote[i]), esp, verify, ctx, parsed, UnknownKeys::KeepKnown) == Error::None) match(parsed);
    }
    return result;
}
} // namespace brook::features
