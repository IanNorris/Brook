#pragma once
#include <stdint.h>

// Recovery of a USB Attached SCSI flight that did not reach a confirmed
// outcome (no status, a failed completion, an unparseable IU or a lost
// event). Before this existed, any such flight quarantined the transport for
// the rest of the boot (3 Dec RTX incident: "UAS incomplete flight depth=1").
//
// Invariants, all relying on the caller holding the MSC command lock so that
// exactly one flight is ever outstanding on the device:
//  * Nothing is acknowledged that the device did not confirm on the
//    transport now in use: the flight's commands are replayed and only the
//    replay's own status is returned.
//  * No reordering: the failed flight is replayed before any later command
//    is issued, so every write/flush/UNMAP keeps its place relative to every
//    SYNCHRONIZE CACHE barrier. Replayed writes carry the same buffers and
//    LBAs, so a write the device had already completed is rewritten with
//    identical bytes.
//  * The xHC must provably own no TD or DMA page of the old transport before
//    anything is reused (a successful Configure Endpoint drop). Otherwise the
//    transport stays quarantined with its memory retained, as before.
//  * A device that reports a reset or power-on after recovery may have lost
//    its volatile write cache. If writes were acknowledged since the last
//    successful SYNCHRONIZE CACHE, their durability is unknown and the
//    write window is closed instead of resuming.
namespace brook {

enum class UsbUasFault : uint8_t {
    None, Submit, CommandIu, Timeout, StatusCompletion, StatusIu, DataCompletion,
    DataWithGoodStatus, EventQueue, Retire, Gone, InjectedUnsent, InjectedLost,
};
inline const char* UsbUasFaultName(UsbUasFault fault) {
    switch(fault) {
    case UsbUasFault::None: return "none";
    case UsbUasFault::Submit: return "submit";
    case UsbUasFault::CommandIu: return "command-iu";
    case UsbUasFault::Timeout: return "timeout";
    case UsbUasFault::StatusCompletion: return "status-completion";
    case UsbUasFault::StatusIu: return "status-iu";
    case UsbUasFault::DataCompletion: return "data-completion";
    case UsbUasFault::DataWithGoodStatus: return "data-with-good-status";
    case UsbUasFault::EventQueue: return "event-queue";
    case UsbUasFault::Retire: return "retire";
    case UsbUasFault::Gone: return "gone";
    case UsbUasFault::InjectedUnsent: return "injected-unsent";
    case UsbUasFault::InjectedLost: return "injected-lost";
    }
    return "?";
}
inline bool UsbUasFaultInjected(UsbUasFault fault) {
    return fault==UsbUasFault::InjectedUnsent || fault==UsbUasFault::InjectedLost;
}

// The first predicate that failed in a flight, for the kernel log.
struct UsbUasFaultReport {
    UsbUasFault fault=UsbUasFault::None;
    uint8_t tag=0,cc=0,opcode=0,awaitingStatus=0,awaitingData=0,iu=0;
    uint32_t residue=0,elapsedMs=0,lba=0,bytes=0;
    void Set(UsbUasFault why,unsigned at=0,uint32_t completion=0,uint32_t left=0) {
        if(fault!=UsbUasFault::None)return; // keep the first cause
        fault=why;tag=uint8_t(at+1);cc=uint8_t(completion);residue=left;
    }
};

// SCSI opcodes whose effect is volatile until a later cache flush.
inline bool UsbScsiMutates(uint8_t opcode) {
    return opcode==0x2a || opcode==0xaa || opcode==0x8a || // WRITE(10/12/16)
           opcode==0x41 || opcode==0x93 || opcode==0x42;   // WRITE SAME(10/16), UNMAP
}
inline bool UsbScsiFlushes(uint8_t opcode) { return opcode==0x35 || opcode==0x91; }

// Mutations acknowledged since the last GOOD SYNCHRONIZE CACHE. Commands are
// serialized, so a GOOD flush covers every mutation acknowledged before it.
struct UsbWriteDurability {
    uint64_t unflushed=0;
    void Completed(uint8_t opcode) {
        if(UsbScsiFlushes(opcode))unflushed=0;
        else if(UsbScsiMutates(opcode))++unflushed;
    }
};

enum class UsbUasRecoveryAction : uint8_t { BotFallback, UasReset, Fence };
struct UsbUasRecoveryPolicy {
    // UAS-only devices (no BOT alternate) may reset their UAS interface this
    // often per boot; injected fixture faults do not count.
    static constexpr unsigned MaxUasResets=3;
    unsigned uasResets=0,botFallbacks=0,recovered=0,fenced=0,injected=0;
    // A BOT alternate is preferred over another UAS attempt: BOT tags are
    // unique per command and checked in every CSW, so a late status from an
    // abandoned UAS task can never be mistaken for the replay's.
    UsbUasRecoveryAction Choose(bool botAvailable,bool injectedFault) const {
        if(botAvailable)return UsbUasRecoveryAction::BotFallback;
        if(injectedFault || uasResets<MaxUasResets)return UsbUasRecoveryAction::UasReset;
        return UsbUasRecoveryAction::Fence;
    }
};

// Result of TEST UNIT READY (absorbing unit attentions) and READ CAPACITY
// after the transport was re-established.
struct UsbUnitCheck {
    bool ready=false,resetReported=false,geometryChanged=false;
    uint8_t asc=0,ascq=0;
    // Sense key UNIT ATTENTION. ASC 29h: power on, reset, bus device reset,
    // I_T nexus loss. ASC 28h (medium may have changed) and 2Ah/09h
    // (capacity changed) mean the medium can no longer be trusted.
    void Attention(uint8_t code,uint8_t qualifier) {
        asc=code;ascq=qualifier;
        if(code==0x29)resetReported=true;
        if(code==0x28 || (code==0x2a && qualifier==0x09))geometryChanged=true;
    }
};
enum class UsbUasRecoveryFence : uint8_t { None, Quiesce, Budget, Transport, Unit, Durability, Replay };
inline const char* UsbUasRecoveryFenceName(UsbUasRecoveryFence fence) {
    switch(fence) {
    case UsbUasRecoveryFence::None: return "none";
    case UsbUasRecoveryFence::Quiesce: return "quiesce";
    case UsbUasRecoveryFence::Budget: return "budget";
    case UsbUasRecoveryFence::Transport: return "transport";
    case UsbUasRecoveryFence::Unit: return "unit";
    case UsbUasRecoveryFence::Durability: return "durability";
    case UsbUasRecoveryFence::Replay: return "replay";
    }
    return "?";
}
inline UsbUasRecoveryFence UsbRecoveryGate(const UsbUnitCheck& check,const UsbWriteDurability& durability,
    bool volatileCache)
{
    if(!check.ready || check.geometryChanged)return UsbUasRecoveryFence::Unit;
    if(check.resetReported && durability.unflushed && volatileCache)return UsbUasRecoveryFence::Durability;
    return UsbUasRecoveryFence::None;
}

// After a BOT fallback the device's BOT transfer limit may be below the UAS
// request size. Issue a READ(10)/WRITE(10) as consecutive pieces in LBA
// order; anything else, or a request within the limit, goes out whole.
// issue(cdb10,offsetBytes,pieceBytes) returns false to stop.
template<class Issue> bool UsbScsiSplitRw10(const uint8_t* cdb,uint8_t cdbSize,uint32_t bytes,
    uint32_t blockSize,uint32_t limitBytes,Issue issue)
{
    const bool rw10=cdbSize==10 && (cdb[0]==0x28 || cdb[0]==0x2a);
    const uint32_t lba=uint32_t(cdb[2])<<24 | uint32_t(cdb[3])<<16 | uint32_t(cdb[4])<<8 | cdb[5];
    const uint32_t blocks=uint32_t(cdb[7])<<8 | cdb[8];
    if(!rw10 || !limitBytes || bytes<=limitBytes || !blockSize || limitBytes<blockSize ||
       uint64_t(blocks)*blockSize!=bytes)return issue(cdb,0u,bytes);
    const uint32_t per=limitBytes/blockSize;
    for(uint32_t done=0;done<blocks;) {
        const uint32_t count=blocks-done<per?blocks-done:per;
        const uint32_t at=lba+done;
        uint8_t piece[10];
        for(unsigned i=0;i<10;++i)piece[i]=cdb[i];
        piece[2]=uint8_t(at>>24);piece[3]=uint8_t(at>>16);piece[4]=uint8_t(at>>8);piece[5]=uint8_t(at);
        piece[7]=uint8_t(count>>8);piece[8]=uint8_t(count);
        if(!issue(static_cast<const uint8_t*>(piece),done*blockSize,count*blockSize))return false;
        done+=count;
    }
    return true;
}

template<class Result> struct UsbUasRecoveryOutcome {
    bool recovered=false;
    UsbUasRecoveryAction action=UsbUasRecoveryAction::Fence;
    UsbUasRecoveryFence fence=UsbUasRecoveryFence::None;
    UsbUnitCheck unit{};
    Result result{};
};

// Io (all with the MSC command lock held, nothing else in flight):
//   bool quiesce()        the xHC provably no longer owns any TD or DMA page
//                         of the failed transport; late events are dropped
//   bool botAvailable()
//   bool startBot()       select the BOT alternate on fresh bulk rings; on
//                         failure restartUas() is tried within its budget
//   bool restartUas()     reselect the UAS alternate on fresh stream rings
//   UsbUnitCheck checkUnit()
//   Result replay()       the failed flight's commands, in order, on the
//                         transport now selected; Result has .transport
//   void fenced()         the transport stays quarantined, memory retained
template<class Result,class Io> UsbUasRecoveryOutcome<Result> UsbUasRecoverFlight(Io& io,
    UsbUasRecoveryPolicy& policy,const UsbWriteDurability& durability,bool volatileCache,bool injected)
{
    UsbUasRecoveryOutcome<Result> out{};
    auto fence=[&](UsbUasRecoveryFence why) {
        out.fence=why;++policy.fenced;io.fenced();return out;
    };
    if(injected)++policy.injected;
    if(!io.quiesce())return fence(UsbUasRecoveryFence::Quiesce);
    out.action=policy.Choose(io.botAvailable(),injected);
    if(out.action==UsbUasRecoveryAction::Fence)return fence(UsbUasRecoveryFence::Budget);
    if(out.action==UsbUasRecoveryAction::BotFallback) {
        if(io.startBot())++policy.botFallbacks;
        else if(policy.uasResets<UsbUasRecoveryPolicy::MaxUasResets && io.restartUas()) {
            // The BOT alternate refused: the UAS interface on fresh rings
            // is the remaining way to continue.
            out.action=UsbUasRecoveryAction::UasReset;
            ++policy.uasResets;
        } else return fence(UsbUasRecoveryFence::Transport);
    } else {
        if(!io.restartUas())return fence(UsbUasRecoveryFence::Transport);
        if(!injected)++policy.uasResets;
    }
    out.unit=io.checkUnit();
    const auto gate=UsbRecoveryGate(out.unit,durability,volatileCache);
    if(gate!=UsbUasRecoveryFence::None)return fence(gate);
    out.result=io.replay();
    if(!out.result.transport)return fence(UsbUasRecoveryFence::Replay);
    out.recovered=true;
    ++policy.recovered;
    return out;
}

}
