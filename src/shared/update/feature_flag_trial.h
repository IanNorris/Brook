#pragma once
#include "feature_flags.h"

namespace brook::features {

// The approved override record is immutable. A trial refers to its digest as
// well as its generation so an alternate record of the same generation cannot
// acquire the prior record's approval.
struct GenerationRef {
    uint64_t generation = 0;
    uint8_t digest[32]{};
};
inline GenerationRef Identify(const Config& config) {
    GenerationRef ref{};
    if (config.generation && config.raw) {
        ref.generation = config.generation;
        BrookUpdateHash(config.raw, config.bytes, ref.digest);
    }
    return ref;
}
inline bool Same(GenerationRef a, GenerationRef b) {
    return a.generation == b.generation && BrookUpdateEqual(a.digest, b.digest, sizeof(a.digest));
}

// An immediate runtime commit uses the existing Kept record on disk. The
// sentinel distinguishes it from a healthy provisional boot in history.
inline constexpr uint64_t kRuntimeCommit = ~uint64_t{0};

enum class TrialPhase : uint32_t { Empty, Pending, Booting, Kept, Reverted };
struct TrialState {
    GenerationRef good{};
    GenerationRef proposal{};
    uint64_t attempt = 0; // fresh boot identity supplied by the caller
    TrialPhase phase = TrialPhase::Empty;
};
inline bool Stage(TrialState& state, GenerationRef proposal) {
    if (state.phase == TrialPhase::Pending || state.phase == TrialPhase::Booting ||
        proposal.generation <= state.good.generation || proposal.generation <= state.proposal.generation)
        return false;
    state.proposal = proposal;
    state.attempt = 0;
    state.phase = TrialPhase::Pending;
    return true;
}

inline bool KeepRuntime(TrialState& state, GenerationRef proposal) {
    if (!Stage(state, proposal)) return false;
    state.good = proposal;
    state.attempt = kRuntimeCommit;
    state.phase = TrialPhase::Kept;
    return true;
}

enum class BootMode { Normal, Safe, BuildFallback };
struct BootPlan {
    GenerationRef fallback{};
    TrialState next{};
    bool commit = false;
    bool provisional = false;
};

inline BootPlan PlanBoot(const TrialState& state, GenerationRef admittedProposal,
                         uint64_t bootIdentity, BootMode mode) {
    BootPlan plan{};
    plan.next = state;
    if (mode == BootMode::Safe) return plan;
    if (mode == BootMode::Normal) plan.fallback = state.good;
    if (state.phase == TrialPhase::Booting) {
        plan.next.phase = TrialPhase::Reverted;
        plan.commit = true;
    } else if (state.phase == TrialPhase::Pending && mode == BootMode::Normal) {
        plan.commit = true;
        if (bootIdentity && bootIdentity != kRuntimeCommit && Same(state.proposal, admittedProposal)) {
            plan.next.attempt = bootIdentity;
            plan.next.phase = TrialPhase::Booting;
            plan.provisional = true;
        } else {
            plan.next.phase = TrialPhase::Reverted;
        }
    }
    return plan;
}

// Only a durable, read-back-verified Booting transition admits the proposal.
// If the write failed, the caller uses the known-good generation immediately.
inline GenerationRef Effective(const BootPlan& plan, bool journalCommitted) {
    return plan.provisional && journalCommitted ? plan.next.proposal : plan.fallback;
}

struct BootHealth {
    uint64_t uptimeMs = 0;
    bool desktopReady = false;
    bool failed = false;
};
constexpr uint64_t kKeepAfterMs = 120000;

inline bool Keep(TrialState& state, GenerationRef applied, uint64_t bootIdentity, BootHealth health) {
    if (state.phase != TrialPhase::Booting || !bootIdentity || state.attempt != bootIdentity ||
        !Same(state.proposal, applied) || health.uptimeMs < kKeepAfterMs ||
        !health.desktopReady || health.failed)
        return false;
    state.good = applied;
    state.phase = TrialPhase::Kept;
    return true;
}

// Each update writes the older of two journal copies, then flushes and
// reads back. The checksum detects torn metadata; override authenticity is
// still checked against the separately signed record for every generation.
constexpr BrookUpdateSize kJournalBytes = 112;
struct Journal {
    uint64_t revision = 0;
    TrialState trial{};
};
inline bool ValidRef(GenerationRef ref) {
    const uint8_t zero[sizeof(ref.digest)]{};
    const bool emptyDigest = BrookUpdateEqual(ref.digest, zero, sizeof(zero));
    return ref.generation ? !emptyDigest : emptyDigest;
}
inline bool ValidTrial(const TrialState& t) {
    if (!ValidRef(t.good) || !ValidRef(t.proposal)) return false;
    switch (t.phase) {
    case TrialPhase::Empty:
        return !t.good.generation && !t.proposal.generation && !t.attempt;
    case TrialPhase::Pending:
        return t.proposal.generation > t.good.generation && !t.attempt;
    case TrialPhase::Booting:
        return t.proposal.generation > t.good.generation && t.attempt && t.attempt != kRuntimeCommit;
    case TrialPhase::Kept:
        return t.good.generation && t.attempt && Same(t.good, t.proposal);
    case TrialPhase::Reverted:
        return t.proposal.generation > t.good.generation;
    }
    return false;
}
inline void WriteRef(uint8_t* out, GenerationRef ref) {
    BrookUpdatePut64(out, ref.generation);
    for (BrookUpdateSize i = 0; i < sizeof(ref.digest); ++i) out[8 + i] = ref.digest[i];
}
inline GenerationRef ReadRef(const uint8_t* in) {
    GenerationRef ref{};
    ref.generation = BrookUpdateGet64(in);
    for (BrookUpdateSize i = 0; i < sizeof(ref.digest); ++i) ref.digest[i] = in[8 + i];
    return ref;
}
inline bool EncodeJournal(const Journal& journal, uint8_t (&bytes)[kJournalBytes]) {
    if (!journal.revision || !ValidTrial(journal.trial)) return false;
    for (BrookUpdateSize i = 0; i < 8; ++i) bytes[i] = "BRKFLJR1"[i];
    BrookUpdatePut64(bytes + 8, journal.revision);
    WriteRef(bytes + 16, journal.trial.good);
    WriteRef(bytes + 56, journal.trial.proposal);
    BrookUpdatePut64(bytes + 96, journal.trial.attempt);
    BrookUpdatePut32(bytes + 104, uint32_t(journal.trial.phase));
    BrookUpdatePut32(bytes + 108, BrookUpdateCrc(bytes, 108));
    return true;
}
inline Journal DecodeJournal(Record record) {
    if (!record.data || record.size != kJournalBytes ||
        !BrookUpdateEqual(record.data, reinterpret_cast<const uint8_t*>("BRKFLJR1"), 8) ||
        BrookUpdateGet32(record.data + 108) != BrookUpdateCrc(record.data, 108))
        return {};
    const auto* data = record.data;
    Journal parsed{BrookUpdateGet64(data + 8),
                   {ReadRef(data + 16), ReadRef(data + 56), BrookUpdateGet64(data + 96),
                    TrialPhase(BrookUpdateGet32(data + 104))}};
    return parsed.revision && ValidTrial(parsed.trial) ? parsed : Journal{};
}
inline Journal NewestJournal(Record first, Record second) {
    const auto a = DecodeJournal(first), b = DecodeJournal(second);
    if (a.revision && a.revision == b.revision && !BrookUpdateEqual(first.data, second.data, kJournalBytes))
        return {}; // Ambiguous metadata never approves a trial.
    return a.revision >= b.revision ? a : b;
}

} // namespace brook::features
