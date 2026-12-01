#pragma once
#include "feature_flag_trial.h"

namespace brook::features {

// Audit entries never participate in boot admission. Records retain the exact
// bytes verified by the trial's generation references. A missing record keeps
// the outcome visible even when its former slot was damaged or unavailable.
struct HistoryEntry {
    Journal outcome;
    GenerationRef before;
    bool beforeKnown = false;
    Record beforeRecord;
    Record proposedRecord;
};

inline bool Terminal(const Journal& journal) {
    return journal.revision && (journal.trial.phase == TrialPhase::Kept ||
                                journal.trial.phase == TrialPhase::Reverted);
}

inline HistoryEntry HistoryOutcome(const Journal& outcome, const Journal& previous) {
    HistoryEntry entry{};
    entry.outcome = outcome;
    if (!Terminal(outcome)) return entry;
    if (outcome.trial.phase == TrialPhase::Reverted) {
        entry.before = outcome.trial.good;
        entry.beforeKnown = true;
    } else if (previous.revision == outcome.revision - 1 &&
               (outcome.trial.attempt == kRuntimeCommit
                ? previous.trial.phase != TrialPhase::Pending &&
                  previous.trial.phase != TrialPhase::Booting &&
                  previous.trial.good.generation < outcome.trial.good.generation
                : previous.trial.phase == TrialPhase::Booting &&
                  previous.trial.attempt == outcome.trial.attempt &&
                  Same(previous.trial.proposal, outcome.trial.proposal))) {
        entry.before = previous.trial.good;
        entry.beforeKnown = true;
    }
    return entry;
}

constexpr BrookUpdateSize kHistoryHeader = 8 + kJournalBytes + 40 + 12;
constexpr BrookUpdateSize kHistoryBytes = kHistoryHeader + 2 * kRecordMax + 4;
using HistoryBytes = uint8_t[kHistoryBytes];

inline bool HistoryRecordMatches(Record record, GenerationRef ref) {
    if (!record.size) return true;
    if (!record.data || record.size > kRecordMax || !ref.generation) return false;
    uint8_t digest[32];
    BrookUpdateHash(record.data, record.size, digest);
    return BrookUpdateEqual(digest, ref.digest, sizeof(digest));
}

inline bool ValidHistory(const HistoryEntry& entry) {
    return Terminal(entry.outcome) && ValidTrial(entry.outcome.trial) &&
        ValidRef(entry.before) &&
        (entry.beforeKnown || !entry.before.generation) &&
        (entry.outcome.trial.phase != TrialPhase::Reverted ||
         (entry.beforeKnown && Same(entry.before, entry.outcome.trial.good))) &&
        entry.before.generation < entry.outcome.trial.proposal.generation &&
        HistoryRecordMatches(entry.beforeRecord, entry.before) &&
        HistoryRecordMatches(entry.proposedRecord, entry.outcome.trial.proposal);
}

inline bool EncodeHistory(const HistoryEntry& entry, HistoryBytes& bytes) {
    if (!ValidHistory(entry)) return false;
    uint8_t journal[kJournalBytes]{};
    if (!EncodeJournal(entry.outcome, journal)) return false;
    const auto* magic = reinterpret_cast<const uint8_t*>("BRKFLHR1");
    for (BrookUpdateSize i = 0; i < sizeof(bytes); ++i) bytes[i] = 0;
    for (BrookUpdateSize i = 0; i < 8; ++i) bytes[i] = magic[i];
    for (BrookUpdateSize i = 0; i < kJournalBytes; ++i) bytes[8 + i] = journal[i];
    WriteRef(bytes + 8 + kJournalBytes, entry.before);
    BrookUpdatePut32(bytes + kHistoryHeader - 12, entry.beforeKnown ? 1 : 0);
    BrookUpdatePut32(bytes + kHistoryHeader - 8, uint32_t(entry.beforeRecord.size));
    BrookUpdatePut32(bytes + kHistoryHeader - 4, uint32_t(entry.proposedRecord.size));
    for (BrookUpdateSize i = 0; i < entry.beforeRecord.size; ++i)
        bytes[kHistoryHeader + i] = entry.beforeRecord.data[i];
    for (BrookUpdateSize i = 0; i < entry.proposedRecord.size; ++i)
        bytes[kHistoryHeader + kRecordMax + i] = entry.proposedRecord.data[i];
    BrookUpdatePut32(bytes + kHistoryBytes - 4, BrookUpdateCrc(bytes, kHistoryBytes - 4));
    return true;
}

inline HistoryEntry DecodeHistory(Record record) {
    if (!record.data || record.size != kHistoryBytes ||
        !BrookUpdateEqual(record.data, reinterpret_cast<const uint8_t*>("BRKFLHR1"), 8) ||
        BrookUpdateGet32(record.data + kHistoryBytes - 4) != BrookUpdateCrc(record.data, kHistoryBytes - 4))
        return {};
    const auto* bytes = record.data;
    const auto known = BrookUpdateGet32(bytes + kHistoryHeader - 12);
    if (known > 1) return {};
    const HistoryEntry entry{
        DecodeJournal({bytes + 8, kJournalBytes}),
        ReadRef(bytes + 8 + kJournalBytes), known == 1,
        {bytes + kHistoryHeader, BrookUpdateGet32(bytes + kHistoryHeader - 8)},
        {bytes + kHistoryHeader + kRecordMax, BrookUpdateGet32(bytes + kHistoryHeader - 4)}
    };
    return ValidHistory(entry) ? entry : HistoryEntry{};
}

} // namespace brook::features
