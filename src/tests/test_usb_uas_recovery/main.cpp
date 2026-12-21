// UAS incomplete-flight recovery (src/drivers/xhci/usb_uas_recovery.h).
//
// Part 1 checks the policy, gate and split helpers directly. Part 2 drives
// the shared recovery ladder from a model of the kernel transport: a device
// with a write-back cache, a BRKVOL-style write window, and UAS flights that
// fail mid-flight (unsent, completed with status lost, partially executed,
// device-internal reset, power-on reset, unprovable quiesce). Two reader
// threads, a writer and a flusher share the MSC lock as the kernel callers
// do. The oracle checks, after a simulated power cut:
//  * every acknowledged write had a confirmed execution on the device,
//  * no write executed on the wrong side of a SYNCHRONIZE CACHE,
//  * every block holds an acknowledged version consistent with the last
//    confirmed flush, and nothing outside the window changed,
//  * readers only ever saw acknowledged data.
// A deliberately broken gate (cache assumed write-through) must be caught by
// the same oracle, so the oracle is shown to detect lost acknowledged writes.
// Pass "stress" for a longer run (ctest label stress).
#include "../../drivers/xhci/usb_uas.h"
#include "../../drivers/xhci/usb_uas_recovery.h"

#include <array>
#include <atomic>
#include <cassert>
#include <cstdio>
#include <cstring>
#include <map>
#include <mutex>
#include <random>
#include <thread>
#include <vector>

using namespace brook;

namespace {

void Policy() {
    assert(!strcmp(UsbUasFaultName(UsbUasFault::Timeout),"timeout"));
    assert(UsbUasFaultInjected(UsbUasFault::InjectedLost) && !UsbUasFaultInjected(UsbUasFault::Timeout));
    UsbUasFaultReport report{};
    report.Set(UsbUasFault::StatusIu,2,13,96);
    report.Set(UsbUasFault::Timeout,0);
    assert(report.fault==UsbUasFault::StatusIu && report.tag==3 && report.cc==13 && report.residue==96);

    UsbWriteDurability durability{};
    durability.Completed(0x28);
    assert(!durability.unflushed);
    durability.Completed(0x2a);durability.Completed(0x42);durability.Completed(0x8a);
    assert(durability.unflushed==3);
    durability.Completed(0x35);
    assert(!durability.unflushed);

    UsbUasRecoveryPolicy policy{};
    assert(policy.Choose(true,false)==UsbUasRecoveryAction::BotFallback);
    assert(policy.Choose(false,false)==UsbUasRecoveryAction::UasReset);
    policy.uasResets=UsbUasRecoveryPolicy::MaxUasResets;
    assert(policy.Choose(false,false)==UsbUasRecoveryAction::Fence);
    assert(policy.Choose(false,true)==UsbUasRecoveryAction::UasReset);

    UsbUnitCheck unit{};
    assert(UsbRecoveryGate(unit,durability,true)==UsbUasRecoveryFence::Unit);
    unit.ready=true;
    assert(UsbRecoveryGate(unit,durability,true)==UsbUasRecoveryFence::None);
    unit.Attention(0x29,0x00);
    assert(unit.resetReported && !unit.geometryChanged);
    assert(UsbRecoveryGate(unit,durability,true)==UsbUasRecoveryFence::None); // nothing unflushed
    durability.Completed(0x2a);
    assert(UsbRecoveryGate(unit,durability,true)==UsbUasRecoveryFence::Durability);
    assert(UsbRecoveryGate(unit,durability,false)==UsbUasRecoveryFence::None);
    UsbUnitCheck medium{};medium.ready=true;medium.Attention(0x2a,0x09);
    assert(UsbRecoveryGate(medium,UsbWriteDurability{},false)==UsbUasRecoveryFence::Unit);
}

void Split() {
    const uint8_t write[10]={0x2a,0,0,0,0x10,0x00,0,0x08,0x00,0}; // LBA 4096, 2048 blocks
    std::vector<std::array<uint32_t,3>> pieces;
    auto record=[&](const uint8_t* cdb,uint32_t offset,uint32_t bytes) {
        const uint32_t lba=uint32_t(cdb[2])<<24|uint32_t(cdb[3])<<16|uint32_t(cdb[4])<<8|cdb[5];
        assert(cdb[0]==0x2a && (uint32_t(cdb[7])<<8|cdb[8])*512u==bytes);
        pieces.push_back({lba,offset,bytes});
        return true;
    };
    assert(UsbScsiSplitRw10(write,10,1u<<20,512,256u<<10,record));
    assert(pieces.size()==4);
    for(unsigned i=0;i<4;++i)assert(pieces[i][0]==4096+i*512 && pieces[i][1]==i*(256u<<10) && pieces[i][2]==256u<<10);
    pieces.clear();
    assert(UsbScsiSplitRw10(write,10,1u<<20,512,0,record) && pieces.size()==1 && pieces[0][2]==1u<<20);
    pieces.clear();
    // A limit that is not a multiple of the request: six full pieces and a tail.
    assert(UsbScsiSplitRw10(write,10,1u<<20,512,300u*512+100,record));
    uint32_t sum=0;for(auto& p:pieces)sum+=p[2];
    assert(pieces.size()==7 && sum==(1u<<20) && pieces[6][0]==4096+1800 && pieces[6][2]==(2048-6*300)*512u);
    for(size_t i=1;i<pieces.size();++i)assert(pieces[i][1]==pieces[i-1][1]+pieces[i-1][2]);
    const uint8_t sync[10]={0x35};
    pieces.clear();
    unsigned whole=0;
    assert(UsbScsiSplitRw10(sync,10,0,512,4096,[&](const uint8_t* c,uint32_t o,uint32_t b){assert(c==sync && !o && !b);++whole;return true;}));
    assert(whole==1);
    unsigned calls=0;
    assert(!UsbScsiSplitRw10(write,10,1u<<20,512,64u<<10,[&](const uint8_t*,uint32_t,uint32_t){return ++calls<3;}));
    assert(calls==3);
}

struct LadderIo {
    bool quiesceOk=true,bot=true,startOk=true,restartOk=true,replayOk=true;
    UsbUnitCheck unit{};
    unsigned quiesces=0,starts=0,restarts=0,checks=0,replays=0,fences=0;
    struct Result { bool transport=false; };
    bool quiesce(){++quiesces;return quiesceOk;}
    bool botAvailable(){return bot;}
    bool startBot(){++starts;return startOk;}
    bool restartUas(){++restarts;return restartOk;}
    UsbUnitCheck checkUnit(){++checks;return unit;}
    Result replay(){++replays;return {replayOk};}
    void fenced(){++fences;}
};

void Ladder() {
    UsbWriteDurability clean{},dirty{};
    dirty.Completed(0x2a);
    {
        LadderIo io{};io.quiesceOk=false;UsbUasRecoveryPolicy p{};
        auto out=UsbUasRecoverFlight<LadderIo::Result>(io,p,clean,true,false);
        assert(!out.recovered && out.fence==UsbUasRecoveryFence::Quiesce && io.fences==1 && !io.starts && !io.replays);
    }
    {
        LadderIo io{};io.unit.ready=true;UsbUasRecoveryPolicy p{};
        auto out=UsbUasRecoverFlight<LadderIo::Result>(io,p,dirty,true,false);
        assert(out.recovered && out.action==UsbUasRecoveryAction::BotFallback && io.starts==1 && !io.restarts);
        assert(io.replays==1 && !io.fences && p.botFallbacks==1 && p.recovered==1);
    }
    {
        // BOT refused: continue on a reset UAS interface within its budget.
        LadderIo io{};io.unit.ready=true;io.startOk=false;UsbUasRecoveryPolicy p{};
        auto out=UsbUasRecoverFlight<LadderIo::Result>(io,p,clean,true,false);
        assert(out.recovered && out.action==UsbUasRecoveryAction::UasReset && io.starts==1 && io.restarts==1);
        assert(p.uasResets==1 && !p.botFallbacks);
        LadderIo none{};none.unit.ready=true;none.startOk=false;none.restartOk=false;
        out=UsbUasRecoverFlight<LadderIo::Result>(none,p,clean,true,false);
        assert(out.fence==UsbUasRecoveryFence::Transport && !none.checks && !none.replays && none.fences==1);
        p.uasResets=UsbUasRecoveryPolicy::MaxUasResets;
        LadderIo spent{};spent.unit.ready=true;spent.startOk=false;
        out=UsbUasRecoverFlight<LadderIo::Result>(spent,p,clean,true,false);
        assert(out.fence==UsbUasRecoveryFence::Transport && !spent.restarts);
    }
    {
        LadderIo io{};io.bot=false;io.unit.ready=true;UsbUasRecoveryPolicy p{};
        for(unsigned i=0;i<UsbUasRecoveryPolicy::MaxUasResets;++i)
            assert(UsbUasRecoverFlight<LadderIo::Result>(io,p,clean,true,false).recovered);
        assert(UsbUasRecoverFlight<LadderIo::Result>(io,p,clean,true,true).recovered); // injected: free
        auto out=UsbUasRecoverFlight<LadderIo::Result>(io,p,clean,true,false);
        assert(out.fence==UsbUasRecoveryFence::Budget && io.restarts==UsbUasRecoveryPolicy::MaxUasResets+1);
        assert(p.injected==1);
    }
    {
        LadderIo io{};io.unit.ready=true;io.unit.Attention(0x29,1);UsbUasRecoveryPolicy p{};
        auto out=UsbUasRecoverFlight<LadderIo::Result>(io,p,dirty,true,false);
        assert(out.fence==UsbUasRecoveryFence::Durability && !io.replays);
        LadderIo through{};through.unit=io.unit;
        assert(UsbUasRecoverFlight<LadderIo::Result>(through,p,dirty,false,false).recovered);
        LadderIo flushed{};flushed.unit=io.unit;
        assert(UsbUasRecoverFlight<LadderIo::Result>(flushed,p,clean,true,false).recovered);
    }
    {
        LadderIo io{};io.unit.ready=false;UsbUasRecoveryPolicy p{};
        assert(UsbUasRecoverFlight<LadderIo::Result>(io,p,clean,true,false).fence==UsbUasRecoveryFence::Unit);
        LadderIo replay{};replay.unit.ready=true;replay.replayOk=false;
        assert(UsbUasRecoverFlight<LadderIo::Result>(replay,p,clean,true,false).fence==UsbUasRecoveryFence::Replay);
        assert(replay.fences==1);
    }
}

// ---------------------------------------------------------------------------
// Device and transport model
// ---------------------------------------------------------------------------
constexpr uint32_t BlockBytes=512,Blocks=1u<<15; // 16 MiB disk
constexpr uint32_t WindowFirst=4096,WindowEnd=Blocks-4096;
constexpr uint8_t Read10=0x28,Write10=0x2a,Sync10=0x35;

void Fill(uint8_t* out,uint64_t version,uint32_t lba) {
    uint64_t x=version*0x9e3779b97f4a7c15ull+lba*0xbf58476d1ce4e5b9ull+1;
    for(uint32_t i=0;i<BlockBytes;i+=8) {
        x^=x>>31;x*=0x94d049bb133111ebull;x^=x>>29;
        memcpy(out+i,&x,8);
    }
}

struct Device {
    std::vector<uint8_t> media;
    std::map<uint32_t,std::array<uint8_t,BlockBytes>> cache; // volatile write-back cache
    UsbUnitCheck pendingAttention{};
    struct Exec { uint64_t seq,op;uint8_t opcode;uint32_t lba,blocks;bool confirmed; };
    std::vector<Exec> log;
    uint64_t seq=0;
    Device():media(uint64_t(Blocks)*BlockBytes) {
        for(uint32_t b=0;b<Blocks;++b)Fill(&media[uint64_t(b)*BlockBytes],0,b);
    }
    void Execute(uint64_t op,uint8_t opcode,uint32_t lba,uint32_t blocks,uint8_t* data,bool confirmed) {
        log.push_back({++seq,op,opcode,lba,blocks,confirmed});
        if(opcode==Write10) {
            for(uint32_t i=0;i<blocks;++i)memcpy(cache[lba+i].data(),data+uint64_t(i)*BlockBytes,BlockBytes);
        } else if(opcode==Read10) {
            for(uint32_t i=0;i<blocks;++i) {
                auto hit=cache.find(lba+i);
                memcpy(data+uint64_t(i)*BlockBytes,hit!=cache.end()?hit->second.data():&media[uint64_t(lba+i)*BlockBytes],BlockBytes);
            }
        } else if(opcode==Sync10) {
            for(auto& [b,bytes]:cache)memcpy(&media[uint64_t(b)*BlockBytes],bytes.data(),BlockBytes);
            cache.clear();
        }
    }
    void PowerCut(){cache.clear();}
};

struct Command { uint64_t op;uint8_t opcode;uint32_t lba,blocks;uint8_t* data; };
enum class Fault { None,Unsent,Lost,Partial,DeviceReset,PowerOn,QuiesceFail };

struct Options {
    bool botAlternate=true,injected=false,brokenGate=false;
    double faultRate=0.02;
    unsigned ops=600;
    uint32_t seed=1;
};

struct Stats {
    unsigned faults[7]{},recovered=0,botFallbacks=0,uasResets=0,fenced[7]{},replays=0;
    void Add(const Stats& o) {
        for(int i=0;i<7;++i){faults[i]+=o.faults[i];fenced[i]+=o.fenced[i];}
        recovered+=o.recovered;botFallbacks+=o.botFallbacks;uasResets+=o.uasResets;replays+=o.replays;
    }
};

struct Driver {
    Device device;
    Options options;
    std::mutex lock; // g_mscIoLock + g_mscCommandLock
    std::mt19937 rng;
    bool uas=true,quarantined=false;
    UsbUasRecoveryPolicy policy{};
    UsbWriteDurability durability{};
    Stats stats{};
    uint64_t nextOp=1;
    explicit Driver(Options o):options(o),rng(o.seed){}

    struct Result { bool transport=false; };

    Fault Draw() {
        std::uniform_real_distribution<double> u(0,1);
        if(u(rng)>=options.faultRate)return Fault::None;
        const double k=u(rng);
        if(options.injected)return k<.5?Fault::Unsent:Fault::Lost;
        if(k<.25)return Fault::Unsent;
        if(k<.50)return Fault::Lost;
        if(k<.72)return Fault::Partial;
        if(k<.88)return Fault::DeviceReset;
        if(k<.96)return Fault::PowerOn;
        return Fault::QuiesceFail;
    }
    void Acknowledge(const std::vector<Command>& flight) {
        for(const auto& c:flight)durability.Completed(c.opcode);
    }
    // One UAS flight: the device may execute some or all tags; the host
    // confirms them only when no fault hides the outcome.
    Result RunUas(const std::vector<Command>& flight,Fault fault) {
        std::uniform_int_distribution<size_t> pick(0,flight.size());
        size_t executed=flight.size();
        if(fault==Fault::Unsent)executed=0;
        else if(fault==Fault::Partial || fault==Fault::DeviceReset || fault==Fault::PowerOn)executed=pick(rng);
        for(size_t i=0;i<executed;++i)
            device.Execute(flight[i].op,flight[i].opcode,flight[i].lba,flight[i].blocks,flight[i].data,fault==Fault::None);
        if(fault==Fault::DeviceReset)device.pendingAttention.Attention(0x29,0x00);
        if(fault==Fault::PowerOn){device.PowerCut();device.pendingAttention.Attention(0x29,0x01);}
        if(fault!=Fault::None)return {};
        Acknowledge(flight);
        return {true};
    }
    Result RunBot(const std::vector<Command>& flight) {
        for(const auto& c:flight)device.Execute(c.op,c.opcode,c.lba,c.blocks,c.data,true);
        Acknowledge(flight);
        return {true};
    }
    struct Io {
        Driver& d;const std::vector<Command>& flight;Fault fault;
        bool quiesce(){return fault!=Fault::QuiesceFail;}
        bool botAvailable(){return d.options.botAlternate;}
        bool startBot(){d.uas=false;return true;}
        bool restartUas(){return true;}
        UsbUnitCheck checkUnit() {
            UsbUnitCheck unit=d.device.pendingAttention;
            d.device.pendingAttention={};
            unit.ready=true;
            return unit;
        }
        Result replay(){++d.stats.replays;return d.uas?d.RunUas(flight,Fault::None):d.RunBot(flight);}
        void fenced(){d.quarantined=true;}
    };
    // The write window admits only [WindowFirst, WindowEnd) (usb_write_windows.h);
    // the kernel refuses other writes before any transport runs.
    static bool Admitted(const std::vector<Command>& flight) {
        for(const auto& c:flight)
            if(c.opcode==Write10 && (c.lba<WindowFirst || c.blocks>WindowEnd-c.lba || c.lba>=WindowEnd))return false;
        return true;
    }
    // Caller holds lock.
    bool Execute(const std::vector<Command>& flight) {
        if(!Admitted(flight))return false;
        if(quarantined)return false;
        if(!uas)return RunBot(flight).transport;
        const Fault fault=Draw();
        auto result=RunUas(flight,fault);
        if(result.transport)return true;
        ++stats.faults[int(fault)];
        Io io{*this,flight,fault};
        const bool volatileCache=!options.brokenGate;
        const auto out=UsbUasRecoverFlight<Result>(io,policy,durability,volatileCache,options.injected);
        if(!out.recovered){++stats.fenced[int(out.fence)];return false;}
        ++stats.recovered;
        if(out.action==UsbUasRecoveryAction::BotFallback)++stats.botFallbacks;
        else ++stats.uasResets;
        return out.result.transport;
    }
};

// Shared caller-side record of what has been acknowledged.
struct Shadow {
    std::vector<uint64_t> acked,durable;            // version per block
    std::vector<std::vector<uint64_t>> sinceFlush;  // versions acked after the last good flush
    std::vector<uint64_t> ackedOps;                 // acknowledged write op ids
    std::map<uint64_t,uint64_t> flushOps;           // good flush op -> none
    std::vector<std::pair<uint32_t,uint32_t>> uncertain; // failed write extents
    std::vector<uint64_t> uncertainVersions;
    Shadow():acked(Blocks,0),durable(Blocks,0),sinceFlush(Blocks) {}
};

struct Outcome { bool fenced=false,lostAcknowledged=false,readerMismatch=false;Stats stats{}; };

Outcome Session(Options options,unsigned readers) {
    Driver driver(options);
    Shadow shadow;
    std::atomic<bool> stop{false};
    std::atomic<unsigned> readFailures{0};
    std::atomic<bool> fencedSeen{false};
    std::atomic<bool> readerMismatch{false};

    auto issueWrite=[&](std::mt19937& rng) {
        std::uniform_int_distribution<uint32_t> len(1,2048),at(WindowFirst,WindowEnd-1);
        uint32_t blocks=len(rng);const uint32_t lba=at(rng);
        if(lba+blocks>WindowEnd)blocks=WindowEnd-lba;
        std::vector<uint8_t> data(uint64_t(blocks)*BlockBytes);
        std::lock_guard<std::mutex> guard(driver.lock);
        const uint64_t op=driver.nextOp++;
        for(uint32_t i=0;i<blocks;++i)Fill(&data[uint64_t(i)*BlockBytes],op,lba+i);
        std::vector<Command> flight;
        if(blocks>=128 && blocks*BlockBytes>=256u*1024) { // the kernel's four-tag split
            uint32_t queued=0;
            for(unsigned i=0;i<UsbUasDepth;++i) {
                const uint32_t n=(blocks-queued)/(UsbUasDepth-i);
                flight.push_back({op,Write10,lba+queued,n,data.data()+uint64_t(queued)*BlockBytes});
                queued+=n;
            }
        } else flight.push_back({op,Write10,lba,blocks,data.data()});
        if(driver.Execute(flight)) {
            for(uint32_t i=0;i<blocks;++i){shadow.acked[lba+i]=op;shadow.sinceFlush[lba+i].push_back(op);}
            shadow.ackedOps.push_back(op);
        } else {
            shadow.uncertain.push_back({lba,blocks});shadow.uncertainVersions.push_back(op);
            fencedSeen=true;
        }
    };
    auto issueRead=[&](std::mt19937& rng) {
        std::uniform_int_distribution<uint32_t> len(1,512),at(0,Blocks-1);
        uint32_t blocks=len(rng);const uint32_t lba=at(rng);
        if(lba+blocks>Blocks)blocks=Blocks-lba;
        std::vector<uint8_t> data(uint64_t(blocks)*BlockBytes);
        std::lock_guard<std::mutex> guard(driver.lock);
        const uint64_t op=driver.nextOp++;
        if(!driver.Execute({{op,Read10,lba,blocks,data.data()}})){++readFailures;fencedSeen=true;return;}
        uint8_t expect[BlockBytes];
        for(uint32_t i=0;i<blocks;++i) {
            Fill(expect,shadow.acked[lba+i],lba+i);
            if(memcmp(expect,&data[uint64_t(i)*BlockBytes],BlockBytes))readerMismatch=true;
        }
    };
    auto issueFlush=[&]() {
        std::lock_guard<std::mutex> guard(driver.lock);
        const uint64_t op=driver.nextOp++;
        if(!driver.Execute({{op,Sync10,0,0,nullptr}})){fencedSeen=true;return;}
        shadow.durable=shadow.acked;
        for(auto& v:shadow.sinceFlush)v.clear();
        shadow.flushOps[op]=0;
    };
    // Writes outside the window are refused before any transport runs.
    auto refusedOutside=[&](std::mt19937& rng) {
        std::uniform_int_distribution<uint32_t> at(0,WindowFirst-8);
        std::vector<uint8_t> data(8*BlockBytes,0xa5);
        std::lock_guard<std::mutex> guard(driver.lock);
        const size_t before=driver.device.log.size();
        const uint32_t lba=rng()&1?at(rng):WindowEnd-4; // below, or straddling the end
        assert(!driver.Execute({{driver.nextOp++,Write10,lba,8,data.data()}}));
        assert(driver.device.log.size()==before);
    };

    std::vector<std::thread> threads;
    std::atomic<unsigned> writesDone{0};
    threads.emplace_back([&] {
        std::mt19937 rng(options.seed*7+1);
        for(unsigned i=0;i<options.ops && !fencedSeen;++i) {
            if(i%37==0)refusedOutside(rng);
            issueWrite(rng);++writesDone;
        }
        stop=true;
    });
    threads.emplace_back([&] {
        while(!stop && !fencedSeen){issueFlush();std::this_thread::yield();std::this_thread::sleep_for(std::chrono::microseconds(300));}
    });
    for(unsigned r=0;r<readers;++r)threads.emplace_back([&,r] {
        std::mt19937 rng(options.seed*13+r);
        while(!stop && !fencedSeen)issueRead(rng);
    });
    for(auto& t:threads)t.join();

    Outcome outcome{};
    outcome.fenced=driver.quarantined;
    outcome.readerMismatch=readerMismatch;
    outcome.stats=driver.stats;
    if(!driver.quarantined)issueFlush();
    const bool fenced=driver.quarantined;

    // Ordering and confirmation, from the device's own execution log.
    std::map<uint64_t,uint64_t> lastExec,firstExec;
    std::map<uint64_t,bool> confirmed;
    uint64_t lastFlushSeq=0;std::map<uint64_t,uint64_t> flushSeq;
    for(const auto& e:driver.device.log) {
        if(!firstExec.count(e.op))firstExec[e.op]=e.seq;
        lastExec[e.op]=e.seq;
        if(e.confirmed)confirmed[e.op]=true;
        if(e.opcode==Sync10 && e.confirmed){flushSeq[e.op]=e.seq;lastFlushSeq=e.seq;}
    }
    for(const uint64_t op:shadow.ackedOps)assert(confirmed[op] && "acknowledged write without a confirmed execution");
    for(const auto& [flushOp,seq]:flushSeq) for(const auto& e:driver.device.log) {
        if(e.opcode!=Write10)continue;
        if(e.op<flushOp)assert(e.seq<seq && "write before a barrier executed after it");
        if(e.op>flushOp)assert(e.seq>seq && "write after a barrier executed before it");
    }
    (void)lastFlushSeq;

    // Power cut, then every block must be explainable.
    driver.device.PowerCut();
    std::vector<uint8_t> initial(BlockBytes),got(BlockBytes),want(BlockBytes);
    for(uint32_t b=0;b<Blocks;++b) {
        memcpy(got.data(),&driver.device.media[uint64_t(b)*BlockBytes],BlockBytes);
        if(b<WindowFirst || b>=WindowEnd) {
            Fill(want.data(),0,b);
            assert(got==want && "byte outside the write window changed");
            continue;
        }
        std::vector<uint64_t> allowed;
        if(!fenced) allowed.push_back(shadow.acked[b]); // a final GOOD flush covered everything
        else {
            allowed.push_back(shadow.durable[b]);
            for(uint64_t v:shadow.sinceFlush[b])allowed.push_back(v);
            for(size_t i=0;i<shadow.uncertain.size();++i) {
                const auto [lba,n]=shadow.uncertain[i];
                if(b>=lba && b<lba+n)allowed.push_back(shadow.uncertainVersions[i]);
            }
        }
        bool ok=false;
        for(uint64_t v:allowed){Fill(want.data(),v,b);if(got==want){ok=true;break;}}
        if(!ok)outcome.lostAcknowledged=true;
    }
    return outcome;
}

void Fixture(bool stress) {
    Stats total{};
    unsigned sessions=0,fencedSessions=0;
    const unsigned rounds=stress?60:12;
    for(unsigned round=0;round<rounds;++round) {
        for(int kind=0;kind<3;++kind) {
            Options o{};
            o.seed=1000+round*3+kind;
            o.botAlternate=kind==0;
            o.injected=kind==2;
            o.botAlternate=o.botAlternate && !o.injected;
            o.faultRate=kind==0?0.01:0.03;
            o.ops=stress?1500:300;
            const auto out=Session(o,2);
            assert(!out.lostAcknowledged && "acknowledged data lost after recovery");
            assert(!out.readerMismatch && "a reader saw data that was never acknowledged");
            total.Add(out.stats);++sessions;fencedSessions+=out.fenced;
        }
    }
    std::printf("sessions=%u fenced=%u recovered=%u bot=%u uas_resets=%u replays=%u\n",
        sessions,fencedSessions,total.recovered,total.botFallbacks,total.uasResets,total.replays);
    std::printf("faults unsent=%u lost=%u partial=%u reset=%u power=%u quiesce=%u\n",total.faults[1],
        total.faults[2],total.faults[3],total.faults[4],total.faults[5],total.faults[6]);
    std::printf("fences quiesce=%u budget=%u durability=%u\n",total.fenced[int(UsbUasRecoveryFence::Quiesce)],
        total.fenced[int(UsbUasRecoveryFence::Budget)],total.fenced[int(UsbUasRecoveryFence::Durability)]);
    // Every path was exercised.
    for(int f=1;f<7;++f)assert(total.faults[f]);
    assert(total.botFallbacks && total.uasResets && total.recovered>total.botFallbacks);
    assert(total.fenced[int(UsbUasRecoveryFence::Quiesce)] && total.fenced[int(UsbUasRecoveryFence::Durability)]);

    // Oracle sensitivity: assume write-through and resume after a power-on
    // reset with unflushed writes. The same checks must find the loss.
    bool caught=false;
    for(uint32_t seed=1;seed<400 && !caught;++seed) {
        Options o{};o.seed=50000+seed;o.botAlternate=false;o.brokenGate=true;o.faultRate=0.05;o.ops=200;
        const auto out=Session(o,1);
        caught=out.lostAcknowledged || out.readerMismatch;
    }
    assert(caught && "oracle failed to detect writes lost by a power-on reset");
    std::printf("broken gate detected\n");
}

}

int main(int argc,char** argv) {
    const bool stress=argc>1 && !strcmp(argv[1],"stress");
    Policy();
    Split();
    Ladder();
    Fixture(stress);
    std::printf("PASS test_usb_uas_recovery%s\n",stress?" stress":"");
    return 0;
}
