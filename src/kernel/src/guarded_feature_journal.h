#pragma once
#include "../../shared/update/feature_flag_journal_io.h"

namespace brook::features {

enum class GuardedKeep { Unpublished, Conflict, Kept, Unknown };

struct PreparedFeatureKeep {
    Journal previous;
    Journal next;
};

inline bool ReadGuardedJournal(const JournalIo& io,Journal& result) {
    JournalBytes bytes[2]{};
    Record records[2]{};
    bool present=false;
    for(unsigned slot=0;slot<2;++slot){
        BrookUpdateSize length=0;
        const auto read=io.read(io.context,slot,bytes[slot],length);
        if(read==JournalRead::Error)return false;
        if(read==JournalRead::Missing)continue;
        present=true;
        if(length<=sizeof(bytes[slot]))records[slot]={bytes[slot],length};
    }
    result=NewestJournal(records[0],records[1]);
    return result.revision || !present;
}

inline bool SameGuardedJournal(const Journal& left,const Journal& right) {
    if(!left.revision || !right.revision)return left.revision==right.revision;
    JournalBytes a{},b{};
    return EncodeJournal(left,a) && EncodeJournal(right,b) && BrookUpdateEqual(a,b,sizeof(a));
}

template<typename HasRecord,typename Authorize>
GuardedKeep PublishPreparedFeature(const JournalIo& io,const PreparedFeatureKeep& prepared,
                                   HasRecord hasRecord,Authorize authorize) {
    Journal current{};
    if(!ReadGuardedJournal(io,current))return GuardedKeep::Unpublished;
    if(!SameGuardedJournal(current,prepared.previous))return GuardedKeep::Conflict;
    auto next=current.trial;
    if(!KeepRuntime(next,prepared.next.trial.good) ||
       !SameGuardedJournal({current.revision+1,next},prepared.next) ||
       !hasRecord(prepared.next.trial.good) ||
       (current.trial.good.generation && !hasRecord(current.trial.good)) ||
       !authorize())return GuardedKeep::Unpublished;

    switch(PersistJournal(io,current,next)){
    case JournalWrite::Committed:return GuardedKeep::Kept;
    case JournalWrite::Stale:return GuardedKeep::Conflict;
    case JournalWrite::ReadFailed:
    case JournalWrite::Invalid:return GuardedKeep::Unpublished;
    case JournalWrite::WriteFailed:
    case JournalWrite::FlushFailed:
    case JournalWrite::VerifyFailed:return GuardedKeep::Unknown;
    }
    return GuardedKeep::Unknown;
}

template<typename HasRecord>
GuardedKeep ReconcilePreparedFeature(const JournalIo& io,const PreparedFeatureKeep& prepared,
                                     HasRecord hasRecord) {
    Journal current{};
    if(!io.flush(io.context) || !ReadGuardedJournal(io,current))return GuardedKeep::Unknown;
    if(SameGuardedJournal(current,prepared.next) && hasRecord(current.trial.good))
        return GuardedKeep::Kept;
    if(SameGuardedJournal(current,prepared.previous) &&
       (!current.trial.good.generation || hasRecord(current.trial.good)))
        return GuardedKeep::Unpublished;
    return GuardedKeep::Unknown;
}

} // namespace brook::features
