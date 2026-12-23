// Compile the real socket table, close path and RX code. Only hardware,
// allocation and scheduling boundaries are replaced by host stubs.
#include <atomic>
#include <cassert>
#include <cstdlib>
#include <cstdio>
#include <thread>
#include <chrono>
#include <initializer_list>
#include <vector>
#include "../../kernel/src/net.cpp"
#include "../../kernel/src/arp_probe_tracker.h"
namespace brook { int SocketLifetimeTestTransmit(uint32_t,uint32_t,uint8_t,const void*,uint32_t); }
namespace brook {
// Fixture segments are built without checksums; HandleTcp verifies them, so
// fill one in as a real peer would before delivering the segment.
static void HandleTcpChecked(const Ipv4Header* ip, const void* payload, uint32_t len,
                             uint64_t scope = 0, bool local = false)
{
    std::vector<uint8_t> copy(static_cast<const uint8_t*>(payload), static_cast<const uint8_t*>(payload) + len);
    if (len >= sizeof(TcpHeader)) {
        auto* tcp = reinterpret_cast<TcpHeader*>(copy.data());
        tcp->checksum = 0;
        tcp->checksum = TcpChecksum(ip->srcIp, ip->dstIp, copy.data(), len);
    }
    HandleTcp(ip, copy.data(), len, scope, local);
}
}

namespace {
std::atomic<unsigned> allocations{0}, frees{0}, wakes{0};
std::atomic<int> failAllocation{-1};
// UDP transmit stub: busy (-11) this many more times, then udpTransmitResult.
std::atomic<unsigned> udpSent{0}, udpBusyRemaining{0};
std::atomic<int> udpTransmitResult{0};
std::atomic<bool> pauseTransmit{false}, transmitting{false}, releaseTransmit{false};
std::atomic<bool> pauseOnlyPureAck{false};
std::atomic<bool> acknowledgeFin{false};
std::atomic<unsigned> sentFins{0};
std::atomic<uint32_t> lastFinSequence{0};
std::atomic<unsigned> acknowledgeDataCount{0};
std::atomic<unsigned> skipDataAcks{0};
std::atomic<unsigned> failDataSubmissions{0};
std::atomic<bool> resetOnDataSend{false};
std::atomic<unsigned> failDataAttempt{0};
std::atomic<uint32_t> rejectDataSeq{0};
std::atomic<unsigned> rejectDataRemaining{0};
std::atomic<uint64_t> firstDataRetryTick{0};
std::atomic<int> observeFlightControlSocket{-1};
std::atomic<uint32_t> observedRetryCwnd{0},observedRetryThreshold{0};
std::atomic<bool> ackUnsentOnFailure{false},shrinkWindowOnFailure{false};
std::atomic<uint32_t> failureAckOverride{0};
std::atomic<uint16_t> dataAckWindow{65535};
std::atomic<bool> signalOnDataSend{false};
std::atomic<uint64_t> lastDataSubmitTick{0};
std::atomic<unsigned> flightPartialMode{0},flightPartialCount{0};
std::atomic<bool> fourLossMode{false};
std::atomic<unsigned> fourLossCount{0};
std::atomic<uint32_t> flightRetrySeq{0},flightRetryLen{0};
std::atomic<int> windowUpdateSocket{-1};
std::atomic<uint64_t> windowUpdateTick{0};
std::atomic<int> failUserCopyAfter{-1};
std::atomic<int> shrinkWindowOnCopy{-1};
std::atomic<uint32_t> copyWindowValue{0};
std::atomic<uint8_t*> mutateUserOnSend{nullptr};
std::atomic<unsigned> stagedPayloadCount{0};
std::atomic<uint8_t> stagedPayloads[2]{};
std::atomic<unsigned> capturedDataCount{0};
std::atomic<uint32_t> capturedDataSeq[64]{};
std::atomic<int> deadlineAckSocket{-1};
std::atomic<uint64_t> deadlineAckTick{0};
std::atomic<uint32_t> deadlineAckValue{0};
std::atomic<uint32_t> deadlineSecondAckValue{0};
std::atomic<bool> holdGatePoll{false}, gatePollWaiting{false}, releaseGatePoll{false};
std::atomic<bool> earlySchedulerBlock{false};
std::atomic<brook::Process*> wakeOnlyProcess{nullptr};
std::atomic<unsigned> rejectPureAcks{0},acceptedPureAcks{0};
std::atomic<uint32_t> lastAck{0},lastWindow{0};
std::atomic<int> updateAckSlot{-1};
std::atomic<bool> pauseAllocation{false}, allocating{false}, releaseAllocation{false};
std::atomic<uint64_t> ticks{1};
thread_local brook::Process* currentProcess = nullptr;
std::atomic<unsigned> tcpSegmentsSent{0};
struct TestWorker {brook::Process* process=nullptr;brook::KernelThreadFn fn=nullptr;void* arg=nullptr;bool scheduled=false;};
TestWorker testWorkers[16]{};bool failWorkerCreate=false;
std::atomic<bool> pauseWorkerCreate{false},workerCreating{false},releaseWorkerCreate{false};
std::atomic<bool> pauseWorkerDetach{false},workerDetached{false},releaseWorkerDetach{false};
unsigned icmpSent=0;uint32_t icmpSource=0,icmpDestination=0;uint8_t icmpType=0xff;
uint8_t capturedFrame[brook::ETH_FRAME_MAX]{};
uint32_t capturedFrameLength=0;
int frameTransmitResult=0;
unsigned frameTransmitCalls=0;
bool injectReplyDuringTransmit=false,changeConfigDuringTransmit=false,injectTcpAck=false;
bool verifyQueuePayload=false;
bool partialFirstQueueAck=false;
unsigned tryTransmitCalls=0,tryTransmitBusy=0;
int captureFrame(brook::NetIf* nif,const void* frame,uint32_t length) {
    assert(length<=sizeof(capturedFrame));
    memcpy(capturedFrame,frame,length);capturedFrameLength=length;++frameTransmitCalls;
    if(changeConfigDuringTransmit){
        changeConfigDuringTransmit=false;const auto flags=brook::IrqSpinLockAcquire(&brook::g_interfaceViewLock);
        brook::NetInterfaceChangedLocked();brook::IrqSpinLockRelease(&brook::g_interfaceViewLock,flags);
    }
    if(injectReplyDuringTransmit && nif && length==42){
        injectReplyDuringTransmit=false;uint8_t reply[42]{};
        const auto* request=reinterpret_cast<const brook::ArpPacket*>(capturedFrame+sizeof(brook::EthHeader));
        auto* eth=reinterpret_cast<brook::EthHeader*>(reply);auto* arp=reinterpret_cast<brook::ArpPacket*>(reply+sizeof(brook::EthHeader));
        const brook::MacAddr peer={{8,9,10,11,12,13}};
        eth->dst=nif->mac;eth->src=peer;eth->etherType=brook::htons(brook::ETH_TYPE_ARP);
        arp->htype=brook::htons(1);arp->ptype=brook::htons(brook::ETH_TYPE_IPV4);arp->hlen=6;arp->plen=4;
        arp->oper=brook::htons(brook::ARP_OP_REPLY);arp->sha=peer;arp->spa=request->tpa;arp->tha=nif->mac;arp->tpa=request->spa;
        brook::HandleArp(nif,reply,sizeof(reply));
    }
    if(injectTcpAck && length>=sizeof(brook::EthHeader)+sizeof(brook::Ipv4Header)+sizeof(brook::TcpHeader)){
        const auto* eth=reinterpret_cast<const brook::EthHeader*>(frame);
        if(brook::ntohs(eth->etherType)==brook::ETH_TYPE_IPV4){
            const auto* ip=reinterpret_cast<const brook::Ipv4Header*>(static_cast<const uint8_t*>(frame)+sizeof(brook::EthHeader));
            return brook::SocketLifetimeTestTransmit(ip->srcIp,ip->dstIp,ip->protocol,
                static_cast<const uint8_t*>(frame)+sizeof(brook::EthHeader)+sizeof(brook::Ipv4Header),
                length-sizeof(brook::EthHeader)-sizeof(brook::Ipv4Header));
        }
    }
    return frameTransmitResult;
}
int tryCaptureFrame(brook::NetIf* nif,const void* frame,uint32_t length){
    ++tryTransmitCalls;if(tryTransmitBusy){--tryTransmitBusy;return -11;}
    return captureFrame(nif,frame,length);
}
}
namespace brook {
void* kmalloc(size_t n) {
    int count = failAllocation.load();
    if (count == 0) return nullptr;
    if (count > 0) --failAllocation;
    void* p = std::malloc(n);
    if (p) ++allocations;
    if (pauseAllocation.exchange(false)) {
        allocating = true;
        while (!releaseAllocation.load()) std::this_thread::yield();
    }
    return p;
}
void kfree(void* p) { if (p) { ++frees; std::free(p); } }
uint64_t CopyFromUserBytes(void* dst,uint64_t src,uint64_t len) {
    int remaining=failUserCopyAfter.load();
    if(remaining==0)return 0;
    if(remaining>0)--failUserCopyAfter;
    memcpy(dst,reinterpret_cast<const void*>(src),len);
    const int idx=shrinkWindowOnCopy.exchange(-1);
    if(idx>=0){auto& s=g_sockets[idx];SpinLockAcquire(&s.lock);s.tcpSndWnd=copyWindowValue.load();SpinLockRelease(&s.lock);}
    return len;
}
uint64_t ApicTickCount() { return ticks.load(); }
bool KLogEnabled(LogCat, LogLevel) { return false; }
Process* ProcessCurrent() { return currentProcess; }
Process* SchedulerCurrentProcess() { return currentProcess; }
Process* KernelThreadCreate(const char*,KernelThreadFn fn,void* arg,uint8_t) {
    if(failWorkerCreate)return nullptr;
    for(auto& w:testWorkers)if(!w.process){w.process=new Process{};w.process->refCount=1;w.process->isKernelThread=true;w.fn=fn;w.arg=arg;
        if(pauseWorkerCreate){workerCreating=true;while(!releaseWorkerCreate)std::this_thread::yield();}
        return w.process;}
    return nullptr;
}
void SchedulerAddProcess(Process* process) {
    for(auto& w:testWorkers)if(w.process==process){w.scheduled=true;return;}
    assert(false);
}
void TcpAsyncTestDetached(int) {
    if(pauseWorkerDetach){workerDetached=true;while(!releaseWorkerDetach)std::this_thread::yield();}
}
void SchedulerKernelRegionEnter(Process* p) { ProcessRef(p);++p->kernelRegionDepth; }
void SchedulerKernelRegionLeave(Process* p) { assert(p->kernelRegionDepth);--p->kernelRegionDepth;ProcessUnref(p); }
uint64_t ProcessPendingSignals(Process* p) { return __atomic_load_n(&p->sigPending,__ATOMIC_ACQUIRE); }
uint64_t PosixTimerPending(Process*) { return 0; }
void SchedulerBlock(Process* p) {
    if(earlySchedulerBlock.exchange(false))return;
    if(p && p==wakeOnlyProcess.load()){
        // Block until an explicit wake, without advancing time.
        // A lock grant has its own latch and, as in SchedulerBlock, is consumed first.
        while(!__atomic_exchange_n(&p->syncGrantWakeup,0,__ATOMIC_ACQ_REL) &&
              !__atomic_exchange_n(&p->pendingWakeup,0,__ATOMIC_ACQ_REL))std::this_thread::yield();
        return;
    }
    ticks = p ? p->wakeupTick : ticks.load() + 50;
    if (windowUpdateSocket.load()>=0 && ticks.load()>=windowUpdateTick.load()) {
        ticks=windowUpdateTick.load();int idx=windowUpdateSocket.exchange(-1);
        if(idx>=0){auto& socket=g_sockets[idx];Ipv4Header ip{};ip.srcIp=socket.remoteIp;ip.dstIp=socket.localIp;
            TcpHeader ack{};ack.srcPort=socket.remotePort;ack.dstPort=socket.localPort;
            ack.seqNum=htonl(socket.tcpRcvNxt);ack.ackNum=htonl(socket.tcpSndUna);
            ack.flags=TCP_ACK;ack.dataOff=5<<4;ack.window=htons(65535);HandleTcpChecked(&ip,&ack,sizeof(ack));}
    }
    if (ticks.load() >= deadlineAckTick.load()) {
        int idx=deadlineAckSocket.exchange(-1);
        if(idx>=0) {
            auto& socket=g_sockets[idx];Ipv4Header ip{};ip.srcIp=socket.remoteIp;ip.dstIp=socket.localIp;
            TcpHeader ack{};ack.srcPort=socket.remotePort;ack.dstPort=socket.localPort;
            ack.seqNum=htonl(socket.tcpRcvNxt);const uint32_t value=deadlineAckValue.exchange(0);
            ack.ackNum=htonl(value?value:socket.tcpSndNxt);
            ack.flags=TCP_ACK;ack.dataOff=5<<4;ack.window=htons(65535);HandleTcpChecked(&ip,&ack,sizeof(ack));
            const uint32_t second=deadlineSecondAckValue.exchange(0);
            if(second){ticks=ticks.load()+3;ack.ackNum=htonl(second);HandleTcpChecked(&ip,&ack,sizeof(ack));}
        }
    }
    std::this_thread::yield();
}
void SchedulerBlockInterruptible(Process* p) {
    if (holdGatePoll.load()) {
        gatePollWaiting=true;
        while (!releaseGatePoll.load()) std::this_thread::yield();
    }
    SchedulerBlock(p);
}
void SchedulerBlockKillable(Process* p) { SchedulerBlock(p); }
void SchedulerUnblock(Process*) { ++wakes; }
void SchedulerUnblockGrant(Process*) { ++wakes; }
extern "C" void SchedulerYield() { std::this_thread::yield(); }
void SerialPuts(const char*) {}
void SerialPrintf(const char*, ...) {}
}
extern "C" void KPrintf(const char*, ...) {}
namespace brook {
int SocketLifetimeTestTransmit(uint32_t src, uint32_t dst, uint8_t proto,
                               const void* data, uint32_t len) {
    if (proto == IP_PROTO_ICMP) {
        ++icmpSent; icmpSource = src; icmpDestination = dst;
        icmpType = static_cast<const IcmpHeader*>(data)->type;
        return 0;
    }
    if (proto == IP_PROTO_UDP) {
        ++udpSent;
        if (udpBusyRemaining.load()) { --udpBusyRemaining; return -11; }
        return udpTransmitResult.load();
    }
    assert(proto == IP_PROTO_TCP);
    const auto* tcp = static_cast<const TcpHeader*>(data);
    ++tcpSegmentsSent;
    if (tcp->flags & TCP_FIN) { ++sentFins; lastFinSequence=ntohl(tcp->seqNum); }
    if ((tcp->flags & TCP_PSH) && len>sizeof(TcpHeader)) {
        if(verifyQueuePayload){
            const auto* payload=static_cast<const uint8_t*>(data)+sizeof(TcpHeader);
            const uint32_t offset=ntohl(tcp->seqNum)-10;
            for(uint32_t n=0;n<len-sizeof(TcpHeader);++n)assert(payload[n]==static_cast<uint8_t>((offset+n)%251));
        }
        lastDataSubmitTick=ticks.load();
        const unsigned index=capturedDataCount.fetch_add(1);
        if(index<64)capturedDataSeq[index]=ntohl(tcp->seqNum);
        if(resetOnDataSend.exchange(false)){
            Ipv4Header ip{};ip.srcIp=dst;ip.dstIp=src;
            TcpHeader rst{};rst.srcPort=tcp->dstPort;rst.dstPort=tcp->srcPort;
            rst.seqNum=tcp->ackNum;rst.flags=TCP_RST;rst.dataOff=5<<4;
            HandleTcpChecked(&ip,&rst,sizeof(rst));return 0;
        }
        if(index && ntohl(tcp->seqNum)==10)firstDataRetryTick=ticks.load();
        if(index && observeFlightControlSocket.load()>=0){
            const auto& control=g_sockets[observeFlightControlSocket.load()].tcpFlightControl;
            observedRetryCwnd=control.cwnd;observedRetryThreshold=control.threshold;
        }
        uint8_t* mutate=mutateUserOnSend.load();
        if(mutate){const unsigned n=stagedPayloadCount.fetch_add(1);if(n<2)stagedPayloads[n]=static_cast<const uint8_t*>(data)[sizeof(TcpHeader)];if(n==0)*mutate=9;}
        if(rejectDataRemaining.load() && ntohl(tcp->seqNum)==rejectDataSeq.load()){
            --rejectDataRemaining;return -11;
        }
        if(failDataSubmissions.load() || (failDataAttempt.load() && index+1==failDataAttempt.load())){
            if(failDataSubmissions.load())--failDataSubmissions;
            failDataAttempt=0;
            if(ackUnsentOnFailure.exchange(false) || shrinkWindowOnFailure.load()){
                const bool shrink=shrinkWindowOnFailure.exchange(false);
                Ipv4Header ip{};ip.srcIp=dst;ip.dstIp=src;
                TcpHeader ack{};ack.srcPort=tcp->dstPort;ack.dstPort=tcp->srcPort;ack.seqNum=tcp->ackNum;
                const uint32_t override=failureAckOverride.exchange(0);
                ack.ackNum=htonl(override?override:ntohl(tcp->seqNum)+(shrink?0:len-sizeof(TcpHeader)));
                ack.flags=TCP_ACK;ack.dataOff=5<<4;ack.window=htons(shrink?0:65535);HandleTcpChecked(&ip,&ack,sizeof(ack));
            }
            return -11;
        }
        if(flightPartialMode.load()){
            unsigned n=flightPartialCount.fetch_add(1);
            unsigned mode=flightPartialMode.load();
            if((mode==1 && n==0) || (mode==2 && n==1) || n==2){Ipv4Header ip{};ip.srcIp=dst;ip.dstIp=src;
                TcpHeader ack{};ack.srcPort=tcp->dstPort;ack.dstPort=tcp->srcPort;ack.seqNum=tcp->ackNum;
                if(n!=2)ack.ackNum=htonl(ntohl(tcp->seqNum)+10);
                else {flightRetrySeq=ntohl(tcp->seqNum);flightRetryLen=len-sizeof(TcpHeader);ack.ackNum=htonl(1082);}
                ack.flags=TCP_ACK;ack.dataOff=5<<4;ack.window=htons(65535);HandleTcpChecked(&ip,&ack,sizeof(ack));}
            return 0;
        }
        if(fourLossMode.load()){
            unsigned n=fourLossCount.fetch_add(1);
            if(n!=1){Ipv4Header ip{};ip.srcIp=dst;ip.dstIp=src;
                TcpHeader ack{};ack.srcPort=tcp->dstPort;ack.dstPort=tcp->srcPort;ack.seqNum=tcp->ackNum;
                ack.ackNum=htonl(n==4?2154:546);ack.flags=TCP_ACK;ack.dataOff=5<<4;ack.window=htons(65535);
                HandleTcpChecked(&ip,&ack,sizeof(ack));}
            return 0;
        }
        if(signalOnDataSend.exchange(false))__atomic_store_n(&currentProcess->sigPending,1,__ATOMIC_RELEASE);
    }
    if (pauseTransmit.load() && (!pauseOnlyPureAck.load() || (tcp->flags==TCP_ACK && len==sizeof(TcpHeader)))) {
        transmitting = true;
        while (!releaseTransmit.load()) std::this_thread::yield();
    }
    if(tcp->flags==TCP_ACK && len==sizeof(TcpHeader)) {
        if(rejectPureAcks.load()) {
            --rejectPureAcks;
            int slot=updateAckSlot.exchange(-1);
            if(slot>=0){auto& socket=g_sockets[slot];SpinLockAcquire(&socket.lock);
                ++socket.tcpRcvNxt;socket.tcpUnackedSegs=1;socket.tcpLastDataTick=7;
                SpinLockRelease(&socket.lock);}
            return -11;
        }
        ++acceptedPureAcks;lastAck=ntohl(tcp->ackNum);lastWindow=ntohs(tcp->window);
    }
    if (acknowledgeFin.load() && (tcp->flags & TCP_FIN)) {
        // Deliver synchronously, just as local RX may reenter the sender.
        Ipv4Header ip{}; ip.srcIp = dst; ip.dstIp = src;
        TcpHeader ack{}; ack.srcPort = tcp->dstPort; ack.dstPort = tcp->srcPort;
        ack.seqNum = tcp->ackNum; ack.ackNum = htonl(ntohl(tcp->seqNum) + 1);
        ack.dataOff = 5 << 4; ack.flags = TCP_ACK; ack.window = htons(65535);
        HandleTcpChecked(&ip, &ack, sizeof(ack));
    }
    if ((tcp->flags & TCP_PSH) && len>sizeof(TcpHeader) && skipDataAcks.load()) {
        --skipDataAcks;
    } else if ((tcp->flags & TCP_PSH) && len>sizeof(TcpHeader) && acknowledgeDataCount.load()) {
        --acknowledgeDataCount;
        Ipv4Header ip{};ip.srcIp=dst;ip.dstIp=src;
        TcpHeader ack{};ack.srcPort=tcp->dstPort;ack.dstPort=tcp->srcPort;
        const uint32_t ackBytes=partialFirstQueueAck ? 10 : len-sizeof(TcpHeader);
        partialFirstQueueAck=false;
        ack.seqNum=tcp->ackNum;ack.ackNum=htonl(ntohl(tcp->seqNum)+ackBytes);
        ack.flags=TCP_ACK;ack.dataOff=5<<4;ack.window=htons(dataAckWindow.load());HandleTcpChecked(&ip,&ack,sizeof(ack));
    }
    assert(len >= sizeof(TcpHeader));
    return 0;
}
}
using namespace brook;
static void buildArp(uint8_t* out,uint16_t op,const MacAddr& ethDst,const MacAddr& sha,uint32_t spa,const MacAddr& tha,uint32_t tpa) {
    memset(out,0,42);
    auto* eth=reinterpret_cast<EthHeader*>(out);auto* arp=reinterpret_cast<ArpPacket*>(out+sizeof(EthHeader));
    eth->dst=ethDst;eth->src=sha;eth->etherType=htons(ETH_TYPE_ARP);
    arp->htype=htons(1);arp->ptype=htons(ETH_TYPE_IPV4);arp->hlen=6;arp->plen=4;arp->oper=htons(op);
    arp->sha=sha;arp->spa=spa;arp->tha=tha;arp->tpa=tpa;
}
static void runTestWorker() {
    for(auto& w:testWorkers)if(w.scheduled){
        auto* process=w.process;auto fn=w.fn;void* arg=w.arg;w={};
        Process* previous=currentProcess;currentProcess=process;fn(arg);currentProcess=previous;
        assert(process->refCount==1 && process->kernelRegionDepth==0);delete process;return;
    }
    assert(false);
}
template<class F> void await(F predicate) {
    auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
    while (!predicate()) {
        assert(std::chrono::steady_clock::now() < deadline);
        std::this_thread::yield();
    }
}
static int create(int type = SOCK_STREAM) {
    int i = SockCreateOwned(AF_INET, type, 0, 10, 1000, 1000);
    assert(i >= 0); return i;
}
static bool published(int i) {
    auto flags = IrqSpinLockAcquire(&g_socketRegistryLock);
    bool result = g_sockUsed[i];
    IrqSpinLockRelease(&g_socketRegistryLock, flags); return result;
}
static bool closingSlot(int i) {
    auto flags = IrqSpinLockAcquire(&g_socketRegistryLock);
    bool result = g_sockClosing[i];
    IrqSpinLockRelease(&g_socketRegistryLock, flags); return result;
}
static bool reservedSlot(int i) {
    auto flags=IrqSpinLockAcquire(&g_socketRegistryLock);
    bool result=g_sockReserved[i];IrqSpinLockRelease(&g_socketRegistryLock,flags);return result;
}
static SockAddrIn localAddress(uint16_t port, uint32_t ip = 0) {
    return {AF_INET, htons(port), ip, {}};
}
static void bindPort(int socket, uint16_t port) {
    const auto address = localAddress(port);
    assert(SockBind(socket, &address) == 0);
}
static void listenPort(int socket, uint16_t port, int backlog) {
    bindPort(socket, port);
    assert(SockListen(socket, backlog) == 0);
}
static void setupTcp(int i) {
    auto& s = g_sockets[i];
    s.localIp = 1; s.remoteIp = 2;
    s.localPort = htons(100); s.remotePort = htons(200);
    s.tcpState = TcpState::Established; s.connected = true;
    s.tcpSndNxt = s.tcpSndUna = 10; s.tcpRcvNxt = 20;
}
static void deliver(int i, bool fin = false) {
    const auto& s = g_sockets[i];
    Ipv4Header ip{}; ip.srcIp = s.remoteIp; ip.dstIp = s.localIp;
    struct { TcpHeader tcp; uint8_t byte; } packet{};
    packet.tcp.srcPort = s.remotePort; packet.tcp.dstPort = s.localPort;
    packet.tcp.seqNum = htonl(s.tcpRcvNxt); packet.tcp.ackNum = htonl(s.tcpSndNxt);
    packet.tcp.flags = TCP_ACK | (fin ? TCP_FIN : 0);
    packet.tcp.dataOff = 5 << 4; packet.tcp.window = htons(65535);
    packet.byte = 42;
    HandleTcpChecked(&ip, &packet, sizeof(TcpHeader) + 1);
}
static void deliverControl(int i,uint32_t seq,uint32_t ack,uint8_t flags,uint16_t window) {
    const auto& s=g_sockets[i];Ipv4Header ip{};ip.srcIp=s.remoteIp;ip.dstIp=s.localIp;
    TcpHeader tcp{};tcp.srcPort=s.remotePort;tcp.dstPort=s.localPort;
    tcp.seqNum=htonl(seq);tcp.ackNum=htonl(ack);tcp.flags=flags;tcp.window=htons(window);tcp.dataOff=5<<4;
    HandleTcpChecked(&ip,&tcp,sizeof(tcp));
}
int main() {
    for(unsigned n=0;n<MAX_SOCKETS;++n)KMutexInit(&g_tcpSendGates[n]);
    {
        TcpHeader empty{};const auto loopback=htonl(0x7f000001);
        assert(NetSendIpv4AsyncNeighbor(loopback,loopback,IP_PROTO_TCP,&empty,sizeof(empty))==0);
    }
    {
        NetIf nif{};nif.transmit=captureFrame;nif.ipAddr=1;nif.netmask=2;nif.gateway=3;
        NetSingleInterfaceSnapshot first{},changed{},restored{};
        assert(!NetReadSingleInterface(&first));
        g_netIfs[0]=&nif;g_netIfCount=1;NetInterfaceChangedLocked();
        assert(NetReadSingleInterface(&first) && first.interface==&nif && first.ip==1 && first.gateway==3);
        nif.gateway=4;NetInterfaceChangedLocked();assert(NetReadSingleInterface(&changed));
        nif.gateway=3;NetInterfaceChangedLocked();assert(NetReadSingleInterface(&restored));
        assert(first.generation!=changed.generation && first.generation!=restored.generation && restored.gateway==first.gateway);
        g_netIfCount=2;assert(!NetReadSingleInterface(&changed) && changed.generation==0 && !changed.interface);g_netIfCount=1;
        g_interfaceGeneration=~uint64_t(0);NetInterfaceChangedLocked();
        assert(!NetReadSingleInterface(&changed));NetInterfaceChangedLocked();assert(g_interfaceGeneration==0);
        g_netIfs[0]=nullptr;g_netIfCount=0;g_interfaceGeneration=1;
    }
    {
        // A full table evicts its least recently used entry: insertion of a
        // confirmed mapping always succeeds (the Dell lost its bridge host
        // when a 32-entry table without eviction filled with LAN chatter).
        MacAddr mac={{2,2,3,4,5,6}},updated={{6,5,4,3,2,2}},found{};
        assert(!ArpCacheLookup(1,&found));
        for(uint32_t ip=1;ip<=ARP_CACHE_SIZE;++ip){ticks=ticks.load()+1;ArpCacheInsert(ip,mac);}
        ticks=ticks.load()+1;ArpCacheInsert(1,updated);
        assert(ArpCacheLookup(1,&found) && !memcmp(&found,&updated,sizeof(found)));
        ticks=ticks.load()+1;ArpCacheInsert(ARP_CACHE_SIZE+1,mac);
        assert(ArpCacheLookup(ARP_CACHE_SIZE+1,&found) && !ArpCacheLookup(2,&found));
        assert(g_arpTable.Count()==ARP_CACHE_SIZE && g_arpTable.Stats().evictions==1);
        g_arpTable.Flush();
    }
    assert(NetIpv4PayloadFits(1480) && !NetIpv4PayloadFits(1481) && !NetIpv4PayloadFits(~uint32_t(0)));
    {
        NetIf nif{};nif.transmit=captureFrame;nif.mac={{1,2,3,4,5,6}};
        const MacAddr destination={{7,8,9,10,11,12}};
        uint8_t payload[1480];for(unsigned n=0;n<sizeof(payload);++n)payload[n]=static_cast<uint8_t>(n);
        const uint32_t src=htonl(0x0a000201),dst=htonl(0x0a000202);
        assert(NetSendIpv4Resolved(&nif,destination,src,dst,IP_PROTO_TCP,payload,sizeof(payload))==0);
        assert(capturedFrameLength==ETH_FRAME_MAX && nif.txPackets==1 && nif.txBytes==ETH_FRAME_MAX);
        const auto* eth=reinterpret_cast<const EthHeader*>(capturedFrame);
        const auto* ip=reinterpret_cast<const Ipv4Header*>(capturedFrame+sizeof(EthHeader));
        assert(!memcmp(&eth->src,&nif.mac,sizeof(MacAddr)) && !memcmp(&eth->dst,&destination,sizeof(MacAddr)));
        assert(ntohs(eth->etherType)==ETH_TYPE_IPV4 && ip->verIhl==0x45 && ip->ttl==64 &&
               ntohs(ip->flagsFrag)==0x4000 && ntohs(ip->totalLen)==1500 &&
               ip->protocol==IP_PROTO_TCP && ip->srcIp==src && ip->dstIp==dst && InetChecksum(ip,sizeof(*ip))==0);
        assert(!memcmp(capturedFrame+sizeof(EthHeader)+sizeof(Ipv4Header),payload,sizeof(payload)));
        capturedFrameLength=0;const auto nextId=__atomic_load_n(&g_ipId,__ATOMIC_RELAXED);
        assert(NetSendIpv4Resolved(&nif,destination,src,dst,IP_PROTO_TCP,payload,1481)==-3);
        assert(NetSendIpv4Resolved(&nif,destination,src,dst,IP_PROTO_TCP,payload,~uint32_t(0))==-3);
        assert(capturedFrameLength==0 && nif.txPackets==1 && nif.txBytes==ETH_FRAME_MAX &&
               __atomic_load_n(&g_ipId,__ATOMIC_RELAXED)==nextId);
        frameTransmitResult=-11;
        assert(NetSendIpv4Resolved(&nif,destination,src,dst,IP_PROTO_TCP,payload,1)==-11);
        frameTransmitResult=0;
    }
    {
        NetIf nif{};nif.transmit=captureFrame;nif.mac={{1,2,3,4,5,6}};
        nif.ipAddr=htonl(0x0a000201);const uint32_t target=htonl(0x0a000202);
        capturedFrameLength=0;assert(ArpSendRequestOn(nullptr,target)==-1 && capturedFrameLength==0);
        assert(ArpSendRequestOn(&nif,target)==0 && capturedFrameLength==42);
        const auto* eth=reinterpret_cast<const EthHeader*>(capturedFrame);
        const auto* arp=reinterpret_cast<const ArpPacket*>(capturedFrame+sizeof(EthHeader));
        const MacAddr broadcast={{255,255,255,255,255,255}},zero={};
        assert(!memcmp(&eth->dst,&broadcast,sizeof(broadcast)) && !memcmp(&eth->src,&nif.mac,sizeof(MacAddr)));
        assert(ntohs(eth->etherType)==ETH_TYPE_ARP && ntohs(arp->htype)==1 &&
               ntohs(arp->ptype)==ETH_TYPE_IPV4 && arp->hlen==6 && arp->plen==4 && ntohs(arp->oper)==ARP_OP_REQUEST &&
               arp->spa==nif.ipAddr && arp->tpa==target && !memcmp(&arp->sha,&nif.mac,sizeof(MacAddr)) &&
               !memcmp(&arp->tha,&zero,sizeof(MacAddr)));
        frameTransmitResult=-11;assert(ArpSendRequestOn(&nif,target)==-11);frameTransmitResult=0;
    }
    {
        NetIf nif{};nif.transmit=captureFrame;nif.mac={{2,3,4,5,6,7}};
        nif.ipAddr=htonl(0x0a000201);nif.netmask=htonl(0xffffff00);
        const uint32_t target=htonl(0x0a000202);const MacAddr peer={{8,9,10,11,12,13}};
        g_netIfs[0]=&nif;g_netIfCount=1;g_interfaceGeneration=40;ticks=1;
        assert(ArpAsyncProbeQuery(target).status==AsyncArpTracker::Status::Invalid);
        g_arpAsyncProbeEnabled=true;
        assert(ArpAsyncProbeQuery(target).status==AsyncArpTracker::Status::Pending);
        assert(ArpAsyncProbeQuery(htonl(0x0a000301)).status==AsyncArpTracker::Status::Invalid);
        ArpAsyncProbeService();assert(capturedFrameLength==42);
        uint8_t reply[42]{};auto* eth=reinterpret_cast<EthHeader*>(reply);
        auto* arp=reinterpret_cast<ArpPacket*>(reply+sizeof(EthHeader));
        eth->dst=nif.mac;eth->src=peer;eth->etherType=htons(ETH_TYPE_ARP);
        arp->htype=htons(1);arp->ptype=htons(ETH_TYPE_IPV4);arp->hlen=6;arp->plen=4;
        arp->oper=htons(ARP_OP_REPLY);arp->sha=peer;arp->spa=target;arp->tha=nif.mac;arp->tpa=nif.ipAddr;
        arp->tha.b[0]^=2;HandleArp(&nif,reply,sizeof(reply));
        assert(ArpAsyncProbeQuery(target).status==AsyncArpTracker::Status::Pending);
        arp->tha=nif.mac;HandleArp(&nif,reply,sizeof(reply));
        auto result=ArpAsyncProbeQuery(target);
        assert(result.status==AsyncArpTracker::Status::Resolved && result.mac==0x0d0c0b0a0908ULL);
        NetInterfaceChangedLocked();
        assert(ArpAsyncProbeQuery(target).status==AsyncArpTracker::Status::Pending);
        HandleArp(&nif,reply,sizeof(reply)); // old reply before a new submission
        assert(ArpAsyncProbeQuery(target).status==AsyncArpTracker::Status::Pending);
        // A synchronous reply wins over the subsequent busy completion.
        g_arpAsyncProbe=AsyncArpTracker{};ticks=1;
        assert(ArpAsyncProbeQuery(target).status==AsyncArpTracker::Status::Pending);
        injectReplyDuringTransmit=true;frameTransmitResult=-11;ArpAsyncProbeService();frameTransmitResult=0;
        assert(ArpAsyncProbeQuery(target).status==AsyncArpTracker::Status::Resolved);
        // Repeated NIC busy is rate limited and expires rather than spinning.
        g_arpAsyncProbe=AsyncArpTracker{};ticks=1;frameTransmitCalls=0;
        assert(ArpAsyncProbeQuery(target).status==AsyncArpTracker::Status::Pending);
        frameTransmitResult=-11;ArpAsyncProbeService();ticks=2;ArpAsyncProbeService();
        assert(frameTransmitCalls==1);ticks=11;ArpAsyncProbeService();assert(frameTransmitCalls==2);
        ticks=2501;assert(ArpAsyncProbeQuery(target).status==AsyncArpTracker::Status::Failed);frameTransmitResult=0;
        // A generation change during transmit cannot resolve the new request.
        g_arpAsyncProbe=AsyncArpTracker{};ticks=1;
        assert(ArpAsyncProbeQuery(target).status==AsyncArpTracker::Status::Pending);
        changeConfigDuringTransmit=true;injectReplyDuringTransmit=true;ArpAsyncProbeService();
        assert(ArpAsyncProbeQuery(target).status==AsyncArpTracker::Status::Pending);
        // The experimental IPv4 submission retains its unsent packet while
        // resolution runs, then submits exactly that packet to the learned MAC.
        g_arpAsyncProbe=AsyncArpTracker{};ticks=1;frameTransmitCalls=0;
        uint8_t payload[]={0xa1,0xb2,0xc3};injectReplyDuringTransmit=true;
        assert(NetSendIpv4AsyncNeighbor(nif.ipAddr,target,IP_PROTO_TCP,payload,sizeof(payload))==-11);
        assert(frameTransmitCalls==1);
        assert(NetSendIpv4AsyncNeighbor(nif.ipAddr,target,IP_PROTO_TCP,payload,sizeof(payload))==0);
        assert(frameTransmitCalls==2 && capturedFrameLength==sizeof(EthHeader)+sizeof(Ipv4Header)+sizeof(payload));
        const auto* sentEth=reinterpret_cast<const EthHeader*>(capturedFrame);
        assert(!memcmp(&sentEth->dst,&peer,sizeof(peer)) &&
               !memcmp(capturedFrame+sizeof(EthHeader)+sizeof(Ipv4Header),payload,sizeof(payload)));
        frameTransmitResult=-11;
        assert(NetSendIpv4AsyncNeighbor(nif.ipAddr,target,IP_PROTO_TCP,payload,sizeof(payload))==-11);
        frameTransmitResult=0;
        assert(NetSendIpv4AsyncNeighbor(htonl(0x0a000204),target,IP_PROTO_TCP,payload,sizeof(payload))==-99);
        // Off-link traffic resolves the gateway but keeps the final IPv4
        // destination. A missing gateway fails without transmitting.
        const uint32_t remote=htonl(0x08080808);frameTransmitCalls=0;
        assert(NetSendIpv4AsyncNeighbor(nif.ipAddr,remote,IP_PROTO_TCP,payload,sizeof(payload))==-113);
        assert(frameTransmitCalls==0);
        nif.gateway=target;NetInterfaceChangedLocked();g_arpAsyncProbe=AsyncArpTracker{};
        injectReplyDuringTransmit=true;
        assert(NetSendIpv4AsyncNeighbor(nif.ipAddr,remote,IP_PROTO_TCP,payload,sizeof(payload))==-11);
        assert(NetSendIpv4AsyncNeighbor(nif.ipAddr,remote,IP_PROTO_TCP,payload,sizeof(payload))==0);
        const auto* routed=reinterpret_cast<const Ipv4Header*>(capturedFrame+sizeof(EthHeader));
        assert(routed->dstIp==remote && !memcmp(&reinterpret_cast<const EthHeader*>(capturedFrame)->dst,&peer,sizeof(peer)));
        // Try-only mode never falls back to the blocking callback. Both the
        // ARP request and TCP data use the optional immediate callback.
        g_arpAsyncProbe=AsyncArpTracker{};ticks=1;frameTransmitCalls=0;tryTransmitCalls=0;
        g_tcpTryTransmit=true;nif.gateway=0;NetInterfaceChangedLocked();
        assert(NetSendIpv4AsyncNeighbor(nif.ipAddr,target,IP_PROTO_TCP,payload,sizeof(payload))==-11);
        assert(frameTransmitCalls==0); // no callback: fail closed, no legacy transmit
        assert(NetSendIpv4AsyncNeighbor(nif.ipAddr,target,IP_PROTO_TCP,payload,sizeof(payload))==-95);
        g_arpAsyncProbe=AsyncArpTracker{};ticks=1;nif.tryTransmit=tryCaptureFrame;
        tryTransmitBusy=1;injectReplyDuringTransmit=true;
        assert(NetSendIpv4AsyncNeighbor(nif.ipAddr,target,IP_PROTO_TCP,payload,sizeof(payload))==-11);
        assert(tryTransmitCalls==1 && frameTransmitCalls==0);
        ticks=11;assert(NetSendIpv4AsyncNeighbor(nif.ipAddr,target,IP_PROTO_TCP,payload,sizeof(payload))==-11);
        assert(tryTransmitCalls==2 && frameTransmitCalls==1);
        tryTransmitBusy=1;
        assert(NetSendIpv4AsyncNeighbor(nif.ipAddr,target,IP_PROTO_TCP,payload,sizeof(payload))==-11);
        assert(frameTransmitCalls==1);
        assert(NetSendIpv4AsyncNeighbor(nif.ipAddr,target,IP_PROTO_TCP,payload,sizeof(payload))==0);
        assert(tryTransmitCalls==4 && frameTransmitCalls==2);
        g_tcpTryTransmit=false;nif.tryTransmit=nullptr;
        g_arpAsyncProbeEnabled=false;g_arpAsyncProbe=AsyncArpTracker{};
        g_netIfs[0]=nullptr;g_netIfCount=0;g_interfaceGeneration=1;
        g_arpTable.Flush();
    }
    {
        using Tracker=ArpProbeTracker<2>;Tracker tracker;Tracker::Ticket first{},other{},retry{};
        NetIf nif{};nif.transmit=captureFrame;nif.mac={{1,2,3,4,5,6}};nif.ipAddr=htonl(0x0a000201);
        const uint64_t interfaceId=reinterpret_cast<uint64_t>(&nif);
        const uint32_t a=htonl(0x0a000202),b=htonl(0x0a000203),c=htonl(0x0a000204);
        assert(tracker.Request(interfaceId,a,1,2000).status==Tracker::Status::Pending);
        assert(tracker.Request(interfaceId,a,2,2000).status==Tracker::Status::Pending);
        assert(tracker.Request(interfaceId,b,2,2000).status==Tracker::Status::Pending);
        assert(tracker.Request(interfaceId,c,2,2000).status==Tracker::Status::Full);
        assert(tracker.Next(2,&first) && first.ip==a);
        frameTransmitResult=-11;assert(tracker.Complete(first,ArpSendRequestOn(&nif,a),2));frameTransmitResult=0;
        assert(tracker.Next(2,&other) && other.ip==b);
        assert(tracker.Complete(other,ArpSendRequestOn(&nif,b),2));
        assert(!tracker.Next(11,&retry) && tracker.Next(12,&retry) && retry.ip==a);
        // A reply during transmit resolves the slot. A later request can
        // evict the resolved value, but stale completion cannot alter it.
        const uint64_t learned=0x060504030202ULL;
        assert(tracker.Reply(interfaceId,a,learned,12,100));
        auto resolved=tracker.Request(interfaceId,a,12,2000);
        assert(resolved.status==Tracker::Status::Resolved && resolved.mac==learned);
        assert(tracker.Request(interfaceId,c,12,2000).status==Tracker::Status::Pending);
        assert(!tracker.Complete(retry,0,12));
        assert(tracker.Next(12,&retry) && retry.ip==c);
        assert(tracker.Complete(retry,-5,12));
        assert(tracker.Request(interfaceId,c,13,2000).status==Tracker::Status::Failed);
        assert(tracker.Request(interfaceId,c,512,2000).status==Tracker::Status::Pending);
    }
    {
        using Tracker=ArpProbeTracker<1>;Tracker tracker;Tracker::Ticket ticket{};
        assert(tracker.Request(1,1,1,1200).status==Tracker::Status::Pending);
        for(uint64_t now : {1ULL,501ULL,1001ULL}){
            assert(tracker.Next(now,&ticket));assert(tracker.Complete(ticket,0,now));
        }
        assert(!tracker.Next(1201,&ticket));
        assert(tracker.Request(1,1,1201,1200).status==Tracker::Status::Failed);
        assert(tracker.Request(1,1,1701,1200).status==Tracker::Status::Pending);
    }
    {
        using Tracker=ArpProbeTracker<1>;Tracker tracker;Tracker::Ticket ticket{};
        assert(tracker.Request(1,2,1,5000).status==Tracker::Status::Pending);
        for(uint64_t now : {1ULL,501ULL,1001ULL}){
            assert(tracker.Next(now,&ticket));assert(tracker.Complete(ticket,0,now));
        }
        assert(!tracker.Next(1501,&ticket));
        assert(tracker.Request(1,2,1501,5000).status==Tracker::Status::Failed);
        Tracker busy;assert(busy.Request(1,3,1,25).status==Tracker::Status::Pending);
        for(uint64_t now : {1ULL,11ULL,21ULL}){
            assert(busy.Next(now,&ticket));assert(busy.Complete(ticket,-11,now));
        }
        assert(!busy.Next(26,&ticket));
        assert(busy.Request(1,3,26,25).status==Tracker::Status::Failed);
    }
    {
        using Tracker=ArpProbeTracker<2>;Tracker tracker;Tracker::Ticket first{},second{},replacement{};
        assert(tracker.Request(1,1,1,20).status==Tracker::Status::Pending);
        assert(tracker.Request(1,2,1,1000).status==Tracker::Status::Pending);
        assert(tracker.Next(1,&first) && first.ip==1);
        assert(tracker.Next(1,&second) && second.ip==2);
        assert(tracker.Complete(second,-11,1));
        assert(tracker.Next(11,&second) && second.ip==2);
        assert(tracker.Complete(second,-11,11));
        assert(tracker.Next(21,&replacement) && replacement.ip==2);
        assert(tracker.Complete(replacement,-11,21));
        assert(!tracker.Complete(first,0,21));
        assert(tracker.Request(1,1,21,20).status==Tracker::Status::Failed);
    }
    {
        using Tracker=ArpProbeTracker<2>;Tracker tracker;Tracker::Ticket ticket{};
        const uint64_t mac=0x060504030202ULL;
        assert(tracker.Request(1,42,1,1000).status==Tracker::Status::Pending);
        assert(!tracker.Reply(1,42,mac,1,100)); // no probe submitted or in flight
        assert(tracker.Next(1,&ticket));
        assert(!tracker.Reply(2,42,mac,1,100)); // another configuration
        assert(!tracker.Reply(1,42,1,1,100)); // multicast MAC
        assert(tracker.Reply(1,42,mac,1,100)); // reply during submission
        assert(!tracker.Complete(ticket,-11,1));
        assert(tracker.Request(1,42,2,1000).status==Tracker::Status::Resolved);
        assert(tracker.Request(2,42,2,1000).status==Tracker::Status::Pending);
        assert(tracker.Request(1,42,101,1000).status==Tracker::Status::Pending); // expired
    }
    {
        using Tracker=ArpProbeTracker<2>;Tracker tracker;Tracker::Ticket a{},b{};
        const uint64_t macA=0x060504030202ULL,macB=0x060504030204ULL;
        assert(tracker.Request(10,1,1,1000).status==Tracker::Status::Pending);
        assert(tracker.Request(10,2,1,1000).status==Tracker::Status::Pending);
        assert(tracker.Next(1,&a) && tracker.Complete(a,0,1));
        assert(tracker.Next(1,&b) && tracker.Complete(b,0,1));
        assert(tracker.Reply(10,1,macA,2,100));
        assert(tracker.Reply(10,2,macB,2,50));
        assert(tracker.Request(10,3,3,1000).status==Tracker::Status::Pending);
        auto kept=tracker.Request(10,1,3,1000);
        assert(kept.status==Tracker::Status::Resolved && kept.mac==macA);
        assert(tracker.Request(10,2,3,1000).status==Tracker::Status::Pending); // earliest expiry was evicted
        Tracker expired;assert(expired.Request(10,1,1,20).status==Tracker::Status::Pending);
        assert(expired.Next(1,&a) && expired.Complete(a,0,1));
        assert(!expired.Reply(10,1,macA,21,100));
        assert(expired.Request(10,1,21,20).status==Tracker::Status::Failed);
    }
    {
        TcpSendFlightState invalid(17);assert(!invalid.Allocate());
        TcpSendFlightState empty(0);assert(!empty.Allocate());
        TcpSendFlightState normal(8);assert(normal.Allocate() && !normal.Allocate());
        TcpSendFlightState wide(16);assert(wide.Allocate() && !wide.Allocate());
    }
    {
        g_tcpAsyncSend=true;g_tcpTwoPacketFlight=true;
        auto* caller=new Process{};caller->refCount=1;caller->pid=190;currentProcess=caller;ticks=1;
        int socket=create();setupTcp(socket);g_sockets[socket].tcpSndWnd=65535;
        g_sockets[socket].tcpState=TcpState::SynSent;
        assert(!SockPollReady(socket,false,true));
        g_sockets[socket].tcpState=TcpState::Established;
        const uint8_t bytes[]={1,2,3,4};const unsigned fins=sentFins.load();capturedDataCount=0;
        assert(SockSend(socket,bytes,sizeof(bytes))==sizeof(bytes));
        assert(capturedDataCount==0 && g_tcpAsyncJobs[socket] && g_tcpAsyncWorkers==1);
        SockClose(socket);assert(published(socket) && sentFins==fins);
        acknowledgeDataCount=1;acknowledgeFin=true;runTestWorker();acknowledgeFin=false;
        assert(!published(socket) && sentFins==fins+1 && lastFinSequence==14 && g_tcpAsyncWorkers==0);
        const int reused=create();assert(reused==socket);SockClose(reused);
        // Pool and creation failures accept no bytes and leak no work owner.
        socket=create();setupTcp(socket);g_sockets[socket].tcpSndWnd=65535;
        failAllocation=0;
        assert(SockSend(socket,bytes,sizeof(bytes))==-12 && !g_tcpAsyncJobs[socket] && !g_tcpAsyncWorkers && g_sockets[socket].refCount==1);
        failAllocation=-1;
        failWorkerCreate=true;const auto allocBefore=allocations.load(),freeBefore=frees.load();
        assert(SockSend(socket,bytes,sizeof(bytes))==-12);
        assert(!g_tcpAsyncJobs[socket] && !g_tcpAsyncWorkers && g_sockets[socket].refCount==1);
        assert(allocations==allocBefore+1 && frees==freeBefore+1);failWorkerCreate=false;
        g_tcpAsyncWorkers=TCP_ASYNC_WORKER_LIMIT;g_sockets[socket].nonblock=true;
        assert(!SockPollReady(socket,false,true) && SockSend(socket,bytes,sizeof(bytes))==-11);
        auto* p1=new Process{};auto* p2=new Process{};p1->refCount=p2->refCount=1;
        const uint64_t t1=NetTcpPoolWaitRegister(p1),t2=NetTcpPoolWaitRegister(p2);
        assert(t1 && t2 && t1!=t2 && p1->refCount==2 && p2->refCount==2);
        const unsigned wakeBefore=wakes;TcpAsyncReleaseWorker();
        assert(g_tcpAsyncWorkers==TCP_ASYNC_WORKER_LIMIT-1 && wakes==wakeBefore+2 && p1->refCount==1 && p2->refCount==1);
        NetTcpPoolWaitUnregister(t1);NetTcpPoolWaitUnregister(t2);
        assert(SockPollReady(socket,false,true));delete p1;delete p2;
        // Release before registration is observed by the post-registration
        // readiness check; an immediately reconsumed permit stays blocked
        // until a later release wakes its fresh registration.
        auto* poolRace=new Process{};poolRace->refCount=1;
        uint64_t token=NetTcpPoolWaitRegister(poolRace);
        assert(token && SockPollReady(socket,false,true));NetTcpPoolWaitUnregister(token);
        assert(TcpAsyncReserveWorker() && !SockPollReady(socket,false,true));
        token=NetTcpPoolWaitRegister(poolRace);assert(token && !SockPollReady(socket,false,true));
        const unsigned beforeRaceWake=wakes;TcpAsyncReleaseWorker();
        assert(wakes==beforeRaceWake+1 && SockPollReady(socket,false,true));
        NetTcpPoolWaitUnregister(token);assert(poolRace->refCount==1);
        // Cleanup racing notification must drop exactly one retained ref.
        for(unsigned n=0;n<100;++n){
            g_tcpAsyncWorkers=TCP_ASYNC_WORKER_LIMIT;
            token=NetTcpPoolWaitRegister(poolRace);assert(token);
            std::atomic<bool> go{false};
            std::thread unregister([&]{while(!go.load())std::this_thread::yield();NetTcpPoolWaitUnregister(token);});
            go=true;TcpAsyncReleaseWorker();unregister.join();
            assert(poolRace->refCount==1);
        }
        delete poolRace;
        // Attaching a queue makes this socket writable even if it consumes
        // the last global permit; wake an already installed socket waiter.
        auto* attachWaiter=new Process{};attachWaiter->refCount=1;
        g_tcpAsyncWorkers=TCP_ASYNC_WORKER_LIMIT-1;SockSetPollWaiter(socket,attachWaiter);
        const unsigned beforeAttachWake=wakes;
        assert(SockSend(socket,bytes,sizeof(bytes))==sizeof(bytes));
        assert(wakes==beforeAttachWake+1 && attachWaiter->refCount==1 && SockPollReady(socket,false,true));
        acknowledgeDataCount=1;runTestWorker();delete attachWaiter;
        g_tcpAsyncWorkers=0;g_sockets[socket].nonblock=false;SockClose(socket);
        // Tokens cannot clear a later registration, and a full table falls
        // back to the ordinary bounded poll/epoll rescan.
        auto* poolWaiter=new Process{};poolWaiter->refCount=1;
        uint64_t tokens[TCP_ASYNC_POOL_WAITERS];
        for(auto& token:tokens){token=NetTcpPoolWaitRegister(poolWaiter);assert(token);}
        assert(!NetTcpPoolWaitRegister(poolWaiter));
        const uint64_t stale=tokens[0];NetTcpPoolWaitUnregister(stale);
        tokens[0]=NetTcpPoolWaitRegister(poolWaiter);assert(tokens[0] && tokens[0]!=stale);
        NetTcpPoolWaitUnregister(stale);assert(poolWaiter->refCount==TCP_ASYNC_POOL_WAITERS+1);
        for(auto token:tokens)NetTcpPoolWaitUnregister(token);
        assert(poolWaiter->refCount==1);delete poolWaiter;
        // Capacity registrations retain all producers separately and cannot
        // consume another socket/epoch's registration or a newer token.
        g_tcpProducerWake=true;auto* capacityWaiter=new Process{};capacityWaiter->refCount=1;
        uint64_t capacityTokens[TCP_CAPACITY_WAITERS];
        for(auto& entry:capacityTokens){entry=TcpCapacityWaitRegister(socket,7,capacityWaiter);assert(entry);}
        assert(!TcpCapacityWaitRegister(socket,7,capacityWaiter));
        const auto staleCapacity=capacityTokens[0];TcpCapacityWaitUnregister(staleCapacity);
        capacityTokens[0]=TcpCapacityWaitRegister(socket,8,capacityWaiter);assert(capacityTokens[0]!=staleCapacity);
        TcpCapacityWaitUnregister(staleCapacity);
        Process* capacityWake[TCP_CAPACITY_WAITERS];
        assert(!TcpCapacityWaitTake(socket+1,7,capacityWake));
        unsigned capacityCount=TcpCapacityWaitTake(socket,7,capacityWake);
        assert(capacityCount==TCP_CAPACITY_WAITERS-1);
        for(unsigned n=0;n<capacityCount;++n)TcpAsyncWake(capacityWake[n]);
        assert(capacityWaiter->refCount==2 && capacityWaiter->pendingWakeup);
        TcpCapacityWaitUnregister(capacityTokens[0]);assert(capacityWaiter->refCount==1);
        const auto savedCapacityToken=g_tcpCapacityNextToken;g_tcpCapacityNextToken=~uint64_t(0);
        assert(!TcpCapacityWaitRegister(socket,7,capacityWaiter));g_tcpCapacityNextToken=savedCapacityToken;
        for(unsigned n=0;n<100;++n){
            const auto t=TcpCapacityWaitRegister(socket,7,capacityWaiter);assert(t);
            std::atomic<bool> go{false};std::thread unregister([&]{while(!go.load())std::this_thread::yield();TcpCapacityWaitUnregister(t);});
            go=true;capacityCount=TcpCapacityWaitTake(socket,7,capacityWake);
            for(unsigned j=0;j<capacityCount;++j)TcpAsyncWake(capacityWake[j]);
            unregister.join();assert(capacityWaiter->refCount==1);
        }
        g_tcpProducerWake=false;delete capacityWaiter;
        // A reconnect while an old producer allocates its worker cannot
        // publish old bytes into the new TCP incarnation.
        socket=create();setupTcp(socket);g_sockets[socket].tcpSndWnd=65535;
        auto* racing=new Process{};racing->refCount=1;racing->pid=191;
        pauseWorkerCreate=true;workerCreating=false;releaseWorkerCreate=false;capturedDataCount=0;
        int raceResult=0;std::thread producer([&]{currentProcess=racing;raceResult=SockSend(socket,bytes,sizeof(bytes));currentProcess=nullptr;});
        while(!workerCreating)std::this_thread::yield();
        SpinLockAcquire(&g_sockets[socket].lock);g_sockets[socket].tcpState=TcpState::Closed;SpinLockRelease(&g_sockets[socket].lock);
        SockSetNonblock(socket,true);SockAddrIn newPeer{};newPeer.sin_family=AF_INET;newPeer.sin_addr=3;newPeer.sin_port=htons(300);
        assert(SockConnect(socket,&newPeer)==-115);
        SpinLockAcquire(&g_sockets[socket].lock);g_sockets[socket].tcpState=TcpState::Established;SpinLockRelease(&g_sockets[socket].lock);
        releaseWorkerCreate=true;producer.join();pauseWorkerCreate=false;
        assert(raceResult==-104 && !g_tcpAsyncJobs[socket] && capturedDataCount==0);
        // A stale cleanup worker must not overwrite the probe identity or
        // waiting flags belonging to the newly attached worker.
        assert(SockSend(socket,bytes,sizeof(bytes))==sizeof(bytes));
        auto* probeNewWorker=new Process{};probeNewWorker->refCount=1;
        g_tcpSendProbe=true;g_tcpProbeWorker[socket]=probeNewWorker;
        g_tcpProbeWorkerWaiting[socket]=true;g_tcpProbeWorkerDisplaced[socket]=true;
        runTestWorker();
        assert(g_tcpAsyncWorkers==1 && capturedDataCount==0 && g_tcpProbeWorker[socket]==probeNewWorker);
        assert(g_tcpProbeWorkerWaiting[socket] && g_tcpProbeWorkerDisplaced[socket]);
        g_tcpProbeWorker[socket]=nullptr;g_tcpProbeWorkerWaiting[socket]=false;g_tcpProbeWorkerDisplaced[socket]=false;
        g_tcpSendProbe=false;delete probeNewWorker;acknowledgeDataCount=1;
        runTestWorker();assert(g_tcpAsyncWorkers==0 && capturedDataCount==1);
        acknowledgeFin=true;SockClose(socket);acknowledgeFin=false;delete racing;
        // Detach an empty old job, reconnect, and publish a new job before
        // the old worker releases its owner. Its cleanup must not detach or
        // send FIN for the new incarnation.
        socket=create();setupTcp(socket);g_sockets[socket].tcpSndWnd=65535;
        capturedDataCount=0;acknowledgeDataCount=2;
        assert(SockSend(socket,bytes,sizeof(bytes))==sizeof(bytes));
        pauseWorkerDetach=true;workerDetached=false;releaseWorkerDetach=false;
        std::thread oldWorker([]{runTestWorker();});
        while(!workerDetached)std::this_thread::yield();
        assert(!g_tcpAsyncJobs[socket] && g_tcpAsyncWorkers==1);
        SpinLockAcquire(&g_sockets[socket].lock);g_sockets[socket].tcpState=TcpState::Closed;SpinLockRelease(&g_sockets[socket].lock);
        SockSetNonblock(socket,true);assert(SockConnect(socket,&newPeer)==-115);
        SpinLockAcquire(&g_sockets[socket].lock);
        g_sockets[socket].tcpState=TcpState::Established;g_sockets[socket].tcpSndUna=g_sockets[socket].tcpSndNxt;
        const uint32_t newSequence=g_sockets[socket].tcpSndNxt;SpinLockRelease(&g_sockets[socket].lock);
        assert(SockSend(socket,bytes,sizeof(bytes))==sizeof(bytes));
        auto* newJob=g_tcpAsyncJobs[socket];assert(newJob && g_tcpAsyncWorkers==2);
        releaseWorkerDetach=true;oldWorker.join();pauseWorkerDetach=false;
        assert(g_tcpAsyncJobs[socket]==newJob && g_tcpAsyncWorkers==1);
        runTestWorker();assert(capturedDataCount==2 && capturedDataSeq[0]==10 && capturedDataSeq[1]==newSequence);
        assert(g_tcpAsyncWorkers==0 && !g_tcpAsyncJobs[socket]);
        acknowledgeFin=true;SockClose(socket);acknowledgeFin=false;
        // An ACKed prefix followed by timeout must not resend or silently
        // treat the unsent suffix as delivered after publication.
        socket=create();setupTcp(socket);g_sockets[socket].tcpSndWnd=65535;ticks=1;
        uint8_t terminal[1072]{};capturedDataCount=0;acknowledgeDataCount=1;
        assert(SockSend(socket,terminal,sizeof(terminal))==sizeof(terminal));
        runTestWorker();assert(g_sockets[socket].tcpState==TcpState::Closed && SockGetConnectError(socket)==110);
        assert(g_sockets[socket].tcpSndUna==546 && g_tcpAsyncWorkers==0 && !g_tcpAsyncJobs[socket]);
        SockClose(socket);
        // A peer RST reports ECONNRESET exactly once, whether it precedes
        // worker execution or arrives synchronously inside submission.
        socket=create();setupTcp(socket);g_sockets[socket].tcpSndWnd=65535;ticks=1;
        assert(SockSend(socket,bytes,sizeof(bytes))==sizeof(bytes));
        deliverControl(socket,20,10,TCP_RST,0);
        assert(SockGetConnectError(socket)==104 && SockGetConnectError(socket)==0);
        runTestWorker();assert(SockGetConnectError(socket)==0 && !g_tcpAsyncJobs[socket]);SockClose(socket);
        socket=create();setupTcp(socket);g_sockets[socket].tcpSndWnd=65535;ticks=1;
        assert(SockSend(socket,bytes,sizeof(bytes))==sizeof(bytes));
        resetOnDataSend=true;runTestWorker();
        assert(SockGetConnectError(socket)==104 && SockGetConnectError(socket)==0 && !g_tcpAsyncJobs[socket]);
        SockClose(socket);
        // A later user-copy fault returns the accepted prefix, which still
        // drains after the producer has returned.
        socket=create();setupTcp(socket);g_sockets[socket].tcpSndWnd=65535;ticks=1;
        failUserCopyAfter=1;acknowledgeDataCount=1;
        assert(SockSendUser(socket,reinterpret_cast<uint64_t>(terminal),sizeof(terminal))==536);
        failUserCopyAfter=-1;runTestWorker();assert(g_sockets[socket].tcpSndUna==546);
        SockClose(socket);
        // Exercise real worker selection with diagnostics disabled: the
        // application waiter and sender must both be woken by the same ACK.
        socket=create();setupTcp(socket);g_sockets[socket].tcpSndWnd=65535;ticks=1;
        g_tcpSendProbe=false;g_tcpSeparateWorkerWaiter=true;
        assert(SockSend(socket,bytes,sizeof(bytes))==sizeof(bytes));
        holdGatePoll=true;gatePollWaiting=false;releaseGatePoll=false;
        std::thread separateWorker([]{runTestWorker();});
        await([]{return gatePollWaiting.load();});
        auto* applicationWaiter=new Process{};applicationWaiter->refCount=1;
        SpinLockAcquire(&g_sockets[socket].lock);Process* senderWaiter=g_tcpWorkerWaiter[socket];
        assert(senderWaiter && senderWaiter==g_tcpProbeWorker[socket]);SpinLockRelease(&g_sockets[socket].lock);
        SockSetPollWaiter(socket,applicationWaiter);deliverControl(socket,20,14,TCP_ACK,65535);
        assert(senderWaiter->pendingWakeup && applicationWaiter->pendingWakeup);
        assert(!g_tcpWorkerWaiter[socket] && applicationWaiter->refCount==1);
        releaseGatePoll=true;separateWorker.join();holdGatePoll=false;
        assert(!g_tcpAsyncJobs[socket] && !g_tcpProbeWorker[socket] && !g_tcpWorkerWaiter[socket]);
        g_tcpSeparateWorkerWaiter=false;delete applicationWaiter;SockClose(socket);
        // A blocked worker must not stop an admitted worker on another TCP
        // connection from delivering its bytes.
        const int stalled=create();setupTcp(stalled);g_sockets[stalled].tcpSndWnd=0;
        const int flowing=create();setupTcp(flowing);g_sockets[flowing].localPort=htons(101);g_sockets[flowing].tcpSndWnd=65535;
        assert(SockSend(stalled,bytes,sizeof(bytes))==sizeof(bytes));
        holdGatePoll=true;gatePollWaiting=false;releaseGatePoll=false;ticks=1;
        std::thread stalledWorker([]{runTestWorker();});
        while(!gatePollWaiting)std::this_thread::yield();
        acknowledgeDataCount=1;assert(SockSend(flowing,bytes,sizeof(bytes))==sizeof(bytes));
        runTestWorker();assert(g_sockets[flowing].tcpSndUna==14 && !g_tcpAsyncJobs[flowing]);
        releaseGatePoll=true;stalledWorker.join();holdGatePoll=false;
        assert(g_tcpAsyncWorkers==0 && SockGetConnectError(stalled)==110);
        SockClose(stalled);SockClose(flowing);
        // A full queue reports backpressure and becomes writable once the
        // worker has delivered and retired its contents.
        socket=create();setupTcp(socket);g_sockets[socket].tcpSndWnd=65535;g_sockets[socket].nonblock=true;
        uint8_t data[TCP_ASYNC_QUEUE_BYTES]{};
        assert(SockSend(socket,data,sizeof(data))==sizeof(data));
        assert(!SockPollReady(socket,false,true) && SockSend(socket,bytes,1)==-11);
        acknowledgeDataCount=62;runTestWorker();
        assert(SockPollReady(socket,false,true) && g_tcpAsyncWorkers==0);
        acknowledgeDataCount=0;SockClose(socket);
        // A full queue arms a producer before dropping the gate; the worker
        // can wake it before it actually blocks and all refs are retired.
        socket=create();setupTcp(socket);g_sockets[socket].tcpSndWnd=65535;
        g_tcpProducerWake=true;g_tcpSendProbe=true;ticks=1;
        const auto queueWaitsBefore=g_tcpSendProbeStats.producerQueueWaits;
        const auto queueNoTokenBefore=g_tcpSendProbeStats.producerQueueNoToken;
        assert(SockSend(socket,data,sizeof(data))==sizeof(data));
        auto* blockedProducer=new Process{};blockedProducer->refCount=1;blockedProducer->pid=192;
        holdGatePoll=true;gatePollWaiting=false;releaseGatePoll=false;int blockedResult=0;
        std::thread blocked([&]{currentProcess=blockedProducer;blockedResult=SockSend(socket,bytes,1);currentProcess=nullptr;});
        await([]{return gatePollWaiting.load();});
        assert(blockedProducer->refCount>=2 && !blockedProducer->pendingWakeup);
        assert(KMutexTryLock(&g_tcpAsyncProducerGates[socket]));KMutexUnlock(&g_tcpAsyncProducerGates[socket]);
        acknowledgeDataCount=62;runTestWorker();assert(blockedProducer->pendingWakeup);
        releaseGatePoll=true;blocked.join();holdGatePoll=false;
        assert(blockedResult==1 && blockedProducer->refCount==1);
        assert(g_tcpSendProbeStats.producerQueueWaits==queueWaitsBefore+1 &&
               g_tcpSendProbeStats.producerQueueNoToken==queueNoTokenBefore);
        acknowledgeDataCount=1;runTestWorker();assert(!g_tcpAsyncJobs[socket] && !g_tcpAsyncWorkers);
        g_tcpProducerWake=false;g_tcpSendProbe=false;acknowledgeDataCount=0;SockClose(socket);delete blockedProducer;
        // Two independent blocked producers must both be notified when one
        // retirement makes capacity available, without retaining either ref.
        socket=create();setupTcp(socket);g_sockets[socket].tcpSndWnd=65535;g_tcpProducerWake=true;ticks=1;
        assert(SockSend(socket,data,sizeof(data))==sizeof(data));
        auto* producerA=new Process{};auto* producerB=new Process{};
        producerA->refCount=producerB->refCount=1;producerA->pid=195;producerB->pid=196;
        holdGatePoll=true;gatePollWaiting=false;releaseGatePoll=false;int resultA=0,resultB=0;
        auto registrations=[&]{unsigned count=0;auto flags=IrqSpinLockAcquire(&g_tcpCapacityWaitLock);
            for(const auto& entry:g_tcpCapacityWaiters)if(entry.process && entry.index==socket)++count;
            IrqSpinLockRelease(&g_tcpCapacityWaitLock,flags);return count;};
        std::thread producerThreadA([&]{currentProcess=producerA;resultA=SockSend(socket,bytes,1);currentProcess=nullptr;});
        await([&]{return registrations()==1;});
        std::thread producerThreadB([&]{currentProcess=producerB;resultB=SockSend(socket,bytes,1);currentProcess=nullptr;});
        await([&]{return registrations()==2;});
        acknowledgeDataCount=62;runTestWorker();
        assert(producerA->pendingWakeup && producerB->pendingWakeup && registrations()==0);
        releaseGatePoll=true;producerThreadA.join();producerThreadB.join();holdGatePoll=false;
        assert(resultA==1 && resultB==1 && producerA->refCount==1 && producerB->refCount==1);
        acknowledgeDataCount=1;runTestWorker();assert(!g_tcpAsyncJobs[socket] && !g_tcpAsyncWorkers);
        g_tcpProducerWake=false;acknowledgeDataCount=0;SockClose(socket);delete producerA;delete producerB;
        // A signal during the registered wait drops the token and socket
        // reference before the queued worker later drains.
        socket=create();setupTcp(socket);g_sockets[socket].tcpSndWnd=65535;g_tcpProducerWake=true;ticks=1;
        assert(SockSend(socket,data,sizeof(data))==sizeof(data));
        blockedProducer=new Process{};blockedProducer->refCount=1;blockedProducer->pid=193;
        holdGatePoll=true;gatePollWaiting=false;releaseGatePoll=false;blockedResult=0;
        std::thread interruptedProducer([&]{currentProcess=blockedProducer;blockedResult=SockSend(socket,bytes,1);currentProcess=nullptr;});
        await([]{return gatePollWaiting.load();});assert(blockedProducer->refCount>=2);
        __atomic_store_n(&blockedProducer->sigPending,1,__ATOMIC_RELEASE);
        releaseGatePoll=true;interruptedProducer.join();holdGatePoll=false;
        assert(blockedResult==-4 && blockedProducer->refCount==1);
        Process* leftover[TCP_CAPACITY_WAITERS];assert(!TcpCapacityWaitTake(socket,g_tcpAsyncEpoch[socket],leftover));
        acknowledgeDataCount=62;runTestWorker();assert(!g_tcpAsyncJobs[socket]);
        g_tcpProducerWake=false;acknowledgeDataCount=0;SockClose(socket);delete blockedProducer;
        // A terminal peer reset causes attached-job teardown to notify an
        // already registered producer, which sees the reset on retry.
        socket=create();setupTcp(socket);g_sockets[socket].tcpSndWnd=65535;g_tcpProducerWake=true;ticks=1;
        assert(SockSend(socket,data,sizeof(data))==sizeof(data));
        blockedProducer=new Process{};blockedProducer->refCount=1;blockedProducer->pid=194;
        holdGatePoll=true;gatePollWaiting=false;releaseGatePoll=false;blockedResult=0;
        std::thread resetProducer([&]{currentProcess=blockedProducer;blockedResult=SockSend(socket,bytes,1);currentProcess=nullptr;});
        await([]{return gatePollWaiting.load();});deliverControl(socket,20,10,TCP_RST,0);
        runTestWorker();assert(blockedProducer->pendingWakeup);
        releaseGatePoll=true;resetProducer.join();holdGatePoll=false;
        assert(blockedResult==-104 && blockedProducer->refCount==1 && !g_tcpAsyncJobs[socket]);
        g_tcpProducerWake=false;SockClose(socket);delete blockedProducer;
        // Classify queue fallback and worker-pool waits independently. The
        // fake scheduler advances to each deadline before returning.
        for(int mode=0;mode<3;++mode){
            socket=create();setupTcp(socket);g_sockets[socket].tcpSndWnd=65535;ticks=1;
            g_tcpProducerWake=false;g_tcpSendProbe=true;
            if(mode!=1)assert(SockSend(socket,data,sizeof(data))==sizeof(data));
            else g_tcpAsyncWorkers=TCP_ASYNC_WORKER_LIMIT;
            const auto queueBefore=g_tcpSendProbeStats.producerQueueWaits;
            const auto noTokenBefore=g_tcpSendProbeStats.producerQueueNoToken;
            const auto queueDeadlineBefore=g_tcpSendProbeStats.producerQueueDeadline;
            const auto poolBefore=g_tcpSendProbeStats.producerPoolWaits;
            const auto poolDeadlineBefore=g_tcpSendProbeStats.producerPoolDeadline;
            blockedProducer=new Process{};blockedProducer->refCount=1;blockedProducer->pid=197+mode;
            holdGatePoll=true;gatePollWaiting=false;releaseGatePoll=false;blockedResult=0;
            std::thread reasonProducer([&]{currentProcess=blockedProducer;blockedResult=SockSend(socket,bytes,1);currentProcess=nullptr;});
            await([]{return gatePollWaiting.load();});
            __atomic_store_n(&blockedProducer->sigPending,1,__ATOMIC_RELEASE);
            if(mode==2)earlySchedulerBlock=true;
            releaseGatePoll=true;reasonProducer.join();holdGatePoll=false;
            assert(blockedResult==-4 && blockedProducer->refCount==1);
            if(mode!=1){
                assert(g_tcpSendProbeStats.producerQueueWaits==queueBefore+1 && g_tcpSendProbeStats.producerQueueNoToken==noTokenBefore+1);
                assert(g_tcpSendProbeStats.producerQueueDeadline==queueDeadlineBefore+(mode==2?0:1) && g_tcpSendProbeStats.producerPoolWaits==poolBefore);
                acknowledgeDataCount=62;runTestWorker();acknowledgeDataCount=0;
            }else{
                assert(g_tcpSendProbeStats.producerPoolWaits==poolBefore+1 && g_tcpSendProbeStats.producerPoolDeadline==poolDeadlineBefore+1);
                assert(g_tcpSendProbeStats.producerQueueWaits==queueBefore);g_tcpAsyncWorkers=0;
            }
            g_tcpSendProbe=false;SockClose(socket);delete blockedProducer;
        }
        // A separate producer-gate wait is attributed to the gate, not the
        // send queue or worker pool.
        socket=create();setupTcp(socket);g_tcpSendProbe=true;ticks=1;
        const auto gateBefore=g_tcpSendProbeStats.producerGateWaits;
        const auto gateDeadlineBefore=g_tcpSendProbeStats.producerGateDeadline;
        const auto gateQueueBefore=g_tcpSendProbeStats.producerQueueWaits;
        const auto gatePoolBefore=g_tcpSendProbeStats.producerPoolWaits;
        assert(KMutexTryLock(&g_tcpAsyncProducerGates[socket]));
        blockedProducer=new Process{};blockedProducer->refCount=1;blockedProducer->pid=199;
        holdGatePoll=true;gatePollWaiting=false;releaseGatePoll=false;blockedResult=0;
        std::thread gateProducer([&]{currentProcess=blockedProducer;blockedResult=SockSend(socket,bytes,1);currentProcess=nullptr;});
        await([]{return gatePollWaiting.load();});
        __atomic_store_n(&blockedProducer->sigPending,1,__ATOMIC_RELEASE);
        releaseGatePoll=true;gateProducer.join();holdGatePoll=false;
        assert(blockedResult==-4 && g_tcpSendProbeStats.producerGateWaits==gateBefore+1 &&
               g_tcpSendProbeStats.producerGateDeadline==gateDeadlineBefore+1);
        assert(g_tcpSendProbeStats.producerQueueWaits==gateQueueBefore && g_tcpSendProbeStats.producerPoolWaits==gatePoolBefore);
        KMutexUnlock(&g_tcpAsyncProducerGates[socket]);g_tcpSendProbe=false;SockClose(socket);delete blockedProducer;
        g_tcpAsyncSend=false;g_tcpTwoPacketFlight=false;currentProcess=nullptr;delete caller;
    }
    {
        IrqSpinLock lock{};uint64_t flags=123;
        assert(IrqSpinLockTryAcquire(&lock,&flags));
        const auto next=lock.next,serving=lock.serving;uint64_t untouched=456;
        assert(!IrqSpinLockTryAcquire(&lock,&untouched));
        assert(untouched==456 && lock.next==next && lock.serving==serving);
        IrqSpinLockRelease(&lock,flags);
        lock.next=2;lock.serving=1; // queued ticket, even without a holder
        assert(!IrqSpinLockTryAcquire(&lock,&untouched) && lock.next==2 && lock.serving==1);
        lock.serving=2;assert(IrqSpinLockTryAcquire(&lock,&flags));IrqSpinLockRelease(&lock,flags);
        lock.next=lock.serving=~uint32_t(0);
        assert(IrqSpinLockTryAcquire(&lock,&flags) && lock.next==0);
        IrqSpinLockRelease(&lock,flags);assert(lock.serving==0);
        unsigned protectedCount=0;
        std::thread blocking([&]{for(unsigned n=0;n<10000;++n){
            auto held=IrqSpinLockAcquire(&lock);++protectedCount;IrqSpinLockRelease(&lock,held);
        }});
        std::thread trying([&]{for(unsigned n=0;n<10000;++n){
            uint64_t held;while(!IrqSpinLockTryAcquire(&lock,&held))std::this_thread::yield();
            ++protectedCount;IrqSpinLockRelease(&lock,held);
        }});
        blocking.join();trying.join();assert(protectedCount==20000 && lock.next==lock.serving);
    }
    // The pump itself does not need a current process. Its waiting result
    // transfers the held socket lock so a caller can arm a wakeup atomically.
    {
        int socket=create();setupTcp(socket);auto& s=g_sockets[socket];
        TcpSendFlightState flight(2);assert(flight.Allocate());
        TcpFlightPump pump{s,flight,10,4,536,static_cast<uint32_t>(socket),2,false};
        assert(currentProcess==nullptr);s.tcpSndWnd=0;
        const auto wait=pump.Step(1,100);
        assert(wait.action==FlightAction::WaitLocked && wait.wakeTick==21);
        SpinLockRelease(&s.lock);
        s.tcpSndWnd=65535;
        const auto copy=pump.Step(2,100);
        assert(copy.action==FlightAction::Copy && copy.copyLength==4);
        SockClose(socket);
    }
    {
        const char a[]="abc",b[]="defgh";
        TcpSendVector vectors[]={{reinterpret_cast<uint64_t>(a),3},{~uint64_t(0),0},
                                 {reinterpret_cast<uint64_t>(b),5}};
        TcpSendSource source{nullptr,true,vectors,3};char out[8]{};
        assert(source.Copy(reinterpret_cast<uint8_t*>(out),1,6));
        assert(!memcmp(out,"bcdefg",6));
        assert(!source.Copy(reinterpret_cast<uint8_t*>(out),7,2));
        TcpSendVector bad[]={{~uint64_t(0),2}};
        TcpSendSource badSource{nullptr,true,bad,1};
        assert(!badSource.Copy(reinterpret_cast<uint8_t*>(out),1,1));
    }
    // A caller needing ownership must distinguish a retained socket from a
    // slot already entering final close; an RX borrow is not that guarantee.
    assert(!SockTryRef(-1) && !SockTryRef(MAX_SOCKETS));
    int ownerSocket=create();setupTcp(ownerSocket);
    assert(SockTryRef(ownerSocket));
    SockUnref(ownerSocket);assert(published(ownerSocket));
    SpinLockAcquire(&g_sockets[ownerSocket].lock);
    std::thread finalOwner([&] { SockUnref(ownerSocket); });
    await([&] { return closingSlot(ownerSocket); });
    assert(!SockTryRef(ownerSocket));
    SpinLockRelease(&g_sockets[ownerSocket].lock);
    finalOwner.join();assert(!published(ownerSocket));
    assert(!SockTryRef(ownerSocket));
    // A future queued sender must retain an owner after the application's
    // reference is dropped. Its final release sends FIN only after the last
    // accepted bytes have actually been acknowledged.
    {
        int socket=create();setupTcp(socket);g_sockets[socket].tcpSndWnd=65535;
        auto* worker=new Process{};worker->refCount=1;worker->pid=110;
        assert(SockTryRef(socket));
        const unsigned before=sentFins.load();
        SockClose(socket);assert(published(socket) && sentFins==before);
        currentProcess=worker;ticks=1;acknowledgeDataCount=1;
        g_tcpTwoPacketFlight=true;const uint8_t data[]={1,2,3,4};
        assert(SockSend(socket,data,sizeof(data))==sizeof(data));
        assert(sentFins==before && g_sockets[socket].tcpSndUna==14);
        g_tcpTwoPacketFlight=false;acknowledgeFin=true;
        SockUnref(socket);
        assert(sentFins==before+1 && lastFinSequence==14 && !published(socket));
        acknowledgeFin=false;currentProcess=nullptr;delete worker;
        const int reused=create();assert(reused==socket && g_sockets[reused].tcpSndNxt==0);
        SockClose(reused);
    }
    // Real KMutex ownership and retained socket references prevent the last
    // FD close from racing either the current sender or a queued sender.
    int gateSocket=create();setupTcp(gateSocket);
    auto* gateOwner=new Process{};auto* gateWaiter=new Process{};
    gateOwner->refCount=gateWaiter->refCount=1;gateOwner->pid=101;gateWaiter->pid=102;
    currentProcess=gateOwner;ticks=1;holdGatePoll=true;gatePollWaiting=false;releaseGatePoll=false;
    std::thread queued;
    {
        TcpSendOwnership owner(gateSocket,gateOwner);assert(owner.Acquire(30001)==0);
        queued=std::thread([&] {
            currentProcess=gateWaiter;
            { TcpSendOwnership queuedOwner(gateSocket,gateWaiter);assert(queuedOwner.Acquire(30001)==0); }
            currentProcess=nullptr;
        });
        await([] { return gatePollWaiting.load(); });
        SockClose(gateSocket);assert(published(gateSocket) && !closingSlot(gateSocket));
        assert(g_sockets[gateSocket].refCount==2);
        acknowledgeFin=true;
    }
    releaseGatePoll=true;queued.join();holdGatePoll=false;acknowledgeFin=false;
    assert(!published(gateSocket));assert(gateOwner->kernelRegionDepth==0 && gateWaiter->kernelRegionDepth==0);
    assert(gateOwner->refCount==1 && gateWaiter->refCount==1);
    currentProcess=nullptr;delete gateOwner;delete gateWaiter;
    // A timeout or signal while waiting for ownership must not consume TCP
    // sequence space or close the stream belonging to the active writer.
    gateSocket=create();setupTcp(gateSocket);gateOwner=new Process{};gateWaiter=new Process{};
    gateOwner->refCount=gateWaiter->refCount=1;gateOwner->pid=103;gateWaiter->pid=104;
    currentProcess=gateOwner;ticks=1;
    {
        TcpSendOwnership owner(gateSocket,gateOwner);assert(owner.Acquire(30001)==0);
        currentProcess=gateWaiter;
        {TcpSendOwnership waiting(gateSocket,gateWaiter);assert(waiting.Acquire(21)==-110);}
        assert(g_sockets[gateSocket].tcpSndNxt==10 && g_sockets[gateSocket].tcpState==TcpState::Established);
        SockSetNonblock(gateSocket,true);
        {const uint8_t data=0;assert(SockSend(gateSocket,&data,1)==-11);}
        SockSetNonblock(gateSocket,false);
        gateWaiter->sigPending=1;
        {TcpSendOwnership waiting(gateSocket,gateWaiter);assert(waiting.Acquire(30001)==-4);}
        assert(g_sockets[gateSocket].refCount==2 && gateWaiter->kernelRegionDepth==0);
        currentProcess=gateOwner;
    }
    currentProcess=nullptr;SockClose(gateSocket);delete gateOwner;delete gateWaiter;
    // A signal arriving while a contended writer sleeps unwinds its owner
    // reference and outer region without disturbing the active writer.
    gateSocket=create();setupTcp(gateSocket);gateOwner=new Process{};gateWaiter=new Process{};
    gateOwner->refCount=gateWaiter->refCount=1;gateOwner->pid=107;gateWaiter->pid=108;
    currentProcess=gateOwner;ticks=1;holdGatePoll=true;gatePollWaiting=false;releaseGatePoll=false;
    {
        TcpSendOwnership owner(gateSocket,gateOwner);assert(owner.Acquire(30001)==0);
        std::thread interrupted([&]{
            currentProcess=gateWaiter;
            {TcpSendOwnership waiting(gateSocket,gateWaiter);assert(waiting.Acquire(30001)==-4);}
            currentProcess=nullptr;
        });
        await([]{return gatePollWaiting.load();});
        __atomic_store_n(&gateWaiter->sigPending,1,__ATOMIC_RELEASE);
        releaseGatePoll=true;interrupted.join();holdGatePoll=false;
        assert(gateWaiter->kernelRegionDepth==0 && gateWaiter->refCount==1);
        assert(g_sockets[gateSocket].refCount==2 && g_sockets[gateSocket].tcpSndNxt==10);
    }
    currentProcess=nullptr;SockClose(gateSocket);delete gateOwner;delete gateWaiter;
    gateSocket=create();setupTcp(gateSocket);
    {const uint8_t data=0;assert(SockSend(gateSocket,&data,1)==-11 && g_sockets[gateSocket].tcpSndNxt==10);}
    SockClose(gateSocket);
    // Run two actual writers while the first submission is paused. Closing
    // the FD leaves both operations owned; their sequence ranges do not overlap.
    gateSocket=create();setupTcp(gateSocket);gateOwner=new Process{};gateWaiter=new Process{};
    gateOwner->refCount=gateWaiter->refCount=1;gateOwner->pid=105;gateWaiter->pid=106;
    ticks=1;pauseTransmit=true;transmitting=false;releaseTransmit=false;
    holdGatePoll=true;gatePollWaiting=false;releaseGatePoll=false;
    capturedDataCount=0;acknowledgeDataCount=2;acknowledgeFin=true;
    std::thread writer1([&]{currentProcess=gateOwner;const uint8_t data=1;assert(SockSend(gateSocket,&data,1)==1);currentProcess=nullptr;});
    await([]{return transmitting.load();});
    std::thread writer2([&]{currentProcess=gateWaiter;const uint8_t data=2;assert(SockSend(gateSocket,&data,1)==1);currentProcess=nullptr;});
    await([]{return gatePollWaiting.load();});
    assert(capturedDataCount==1 && g_sockets[gateSocket].tcpSndNxt==11);
    SockClose(gateSocket);assert(published(gateSocket));
    releaseTransmit=true;writer1.join();releaseGatePoll=true;writer2.join();
    pauseTransmit=false;holdGatePoll=false;acknowledgeFin=false;
    assert(capturedDataCount==2 && capturedDataSeq[0]==10 && capturedDataSeq[1]==11);
    assert(!published(gateSocket) && gateOwner->kernelRegionDepth==0 && gateWaiter->kernelRegionDepth==0);
    assert(gateOwner->refCount==1 && gateWaiter->refCount==1);delete gateOwner;delete gateWaiter;
    // Queued RX ticket must finish before buffer retirement/reset.
    int i = create(); setupTcp(i);
    auto& s = g_sockets[i];
    SpinLockAcquire(&s.lock);
    uint32_t next = s.lock.next;
    std::thread rx([&] { deliver(i); });
    await([&] { return __atomic_load_n(&s.lock.next, __ATOMIC_ACQUIRE) > next; });
    std::atomic<bool> closed{false};
    std::thread close([&] { SockClose(i); closed = true; });
    await([&] { return __atomic_load_n(&s.lock.next, __ATOMIC_ACQUIRE) >= next + 2; });
    assert(!closed && s.rxBuf);
    SpinLockRelease(&s.lock);
    rx.join(); close.join(); assert(closed);
    assert(s.lock.next == s.lock.serving && s.lock.next > next);

    // A paused post-unlock transmit tail still pins buffers and reservation.
    i = create(); setupTcp(i); uint64_t generation = g_sockGeneration[i];
    pauseTransmit = true; transmitting = false; releaseTransmit = false;
    std::thread tail([&] { deliver(i, true); });
    await([] { return transmitting.load(); });
    unsigned before = frees.load(); closed = false;
    std::thread closer([&] { SockClose(i); closed = true; });
    // Close itself may transmit FIN; release both send tails only after the
    // callback has been observed alive. No freed buffers are allowed yet.
    await([&] { return closingSlot(i); });
    assert(!closed && frees == before && g_sockets[i].rxBuf);
    releaseTransmit = true; tail.join(); closer.join(); pauseTransmit = false;
    int reused = create(); assert(reused == i);
    { SocketBorrow stale(i, generation); assert(!stale); }
    { SocketBorrow current(i, g_sockGeneration[i]); assert(current); }
    SockClose(i);

    // A caller holding a callback borrow must prevent reuse after unpublish.
    i = create(SOCK_DGRAM); generation = g_sockGeneration[i];
    std::thread draining;
    {
        SocketBorrow borrow(i, generation); assert(borrow);
        closed = false;
        draining = std::thread([&] { SockClose(i); closed = true; });
        await([&] { return !published(i); });
        assert(!closed && g_sockets[i].rxBuf);
        int other = create(SOCK_DGRAM); assert(other != i); SockClose(other);
        // Leave the borrowed scope before joining its finalizer.

    }
    draining.join(); assert(closed);

    // Loopback FIN/ACK reentry cannot wait on the sender's own socket lock.
    i = create(); setupTcp(i); acknowledgeFin = true; SockClose(i);
    acknowledgeFin = false; assert(!published(i));

    // Direct close consumes one owner rather than forcibly destroying aliases.
    i = create(); SockRef(i); SockClose(i); assert(published(i));
    SockUnref(i); assert(!published(i));

    // Concurrent last-owner drops must claim exactly one finalizer.
    i = create(); SockRef(i); before = frees;
    std::atomic<bool> start{false};
    std::thread ownerA([&] { while (!start.load()) std::this_thread::yield(); SockClose(i); });
    std::thread ownerB([&] { while (!start.load()) std::this_thread::yield(); SockClose(i); });
    start = true; ownerA.join(); ownerB.join();
    assert(!published(i) && frees == before + 2);

    // Allocation failure never resets synchronization and frees partial RX.
    for (int fail = 0; fail < 2; ++fail) {
        uint32_t beforeTicket = g_sockets[0].lock.next;
        failAllocation = fail;
        assert(SockCreateOwned(AF_INET, SOCK_STREAM, 0, 1, 0, 0) < 0);
        failAllocation = -1;
        assert(g_sockets[0].lock.next == beforeTicket);
    }
    // Listener close during child allocation must reject publication and drop
    // the child's creator reference exactly once, outside the queue guard.
    i = create(); auto& listener = g_sockets[i];
    listenPort(i, 100, 4);
    Ipv4Header ip{}; ip.srcIp = 2; ip.dstIp = 1;
    TcpHeader syn{}; syn.srcPort = htons(200); syn.dstPort = htons(100);
    syn.seqNum = htonl(10); syn.dataOff = 5 << 4; syn.flags = TCP_SYN;
    pauseAllocation = true; allocating = false; releaseAllocation = false;
    std::thread incoming([&] { HandleTcpChecked(&ip, &syn, sizeof(syn)); });
    await([] { return allocating.load(); });
    closed = false;
    std::thread listenerClose([&] { SockClose(i); closed = true; });
    await([&] {
        auto f = IrqSpinLockAcquire(&g_acceptQueueLock);
        bool closing = !listener.listening;
        IrqSpinLockRelease(&g_acceptQueueLock, f); return closing;
    });
    assert(!closed);
    releaseAllocation = true; incoming.join(); listenerClose.join();
    assert(!published(i));

    // A deferred UDP wake owns its Process until SchedulerUnblock returns.
    i = create(SOCK_DGRAM);
    Process* waiter = new Process{}; waiter->refCount = 1;
    bindPort(i, 123);
    SockSetPollWaiter(i, waiter); assert(waiter->refCount == 2);
    const uint8_t byte = 7; unsigned wakeCount = wakes;
    SockDeliverUdp(2, 200, 1, 123, &byte, 1);
    assert(wakes == wakeCount + 1 && waiter->refCount == 1);
    SockSetPollWaiter(i, waiter); SockClearPollWaiter(i, waiter);
    assert(waiter->refCount == 1);
    SockSetPollWaiter(i, waiter); SockClose(i);
    assert(waiter->refCount == 1); delete waiter;
    // The sender diagnostic records a real ACK after an application poller
    // replaces the worker's waiter; it does not rely on a timeout estimate.
    i=create();setupTcp(i);g_sockets[i].tcpSndNxt=11;
    Process* workerProbe=new Process{};workerProbe->refCount=1;
    Process* appProbe=new Process{};appProbe->refCount=1;
    g_tcpSendProbe=true;g_tcpProbeWorker[i]=workerProbe;
    g_tcpProbeWorkerWaiting[i]=true;g_tcpProbeWorkerDisplaced[i]=false;
    const auto displacedBefore=g_tcpSendProbeStats.workerDisplacements;
    const auto ackBefore=g_tcpSendProbeStats.ackWhileWorkerDisplaced;
    SockSetPollWaiter(i,workerProbe);SockSetPollWaiter(i,appProbe);
    assert(g_tcpSendProbeStats.workerDisplacements==displacedBefore+1 && g_tcpProbeWorkerDisplaced[i]);
    Ipv4Header probeIp{};probeIp.srcIp=2;probeIp.dstIp=1;
    TcpHeader probeAck{};probeAck.srcPort=htons(200);probeAck.dstPort=htons(100);
    probeAck.seqNum=htonl(20);probeAck.ackNum=htonl(11);probeAck.flags=TCP_ACK;
    probeAck.dataOff=5<<4;probeAck.window=htons(65535);HandleTcpChecked(&probeIp,&probeAck,sizeof(probeAck));
    assert(g_tcpSendProbeStats.ackWhileWorkerDisplaced==ackBefore+1);
    assert(workerProbe->pendingWakeup==0 && appProbe->pendingWakeup==1);
    assert(workerProbe->refCount==1 && appProbe->refCount==1);
    g_tcpProbeWorker[i]=nullptr;g_tcpProbeWorkerWaiting[i]=false;g_tcpProbeWorkerDisplaced[i]=false;g_tcpSendProbe=false;
    SockClose(i);delete workerProbe;delete appProbe;
    // A dedicated sender registration and an application poll registration
    // both receive an ACK wake, and each transferred ref is dropped once.
    i=create();setupTcp(i);g_sockets[i].tcpSndNxt=11;
    workerProbe=new Process{};workerProbe->refCount=1;
    appProbe=new Process{};appProbe->refCount=1;
    SpinLockAcquire(&g_sockets[i].lock);SetTcpWorkerWaiterLocked(i,workerProbe);SpinLockRelease(&g_sockets[i].lock);
    SockSetPollWaiter(i,appProbe);assert(workerProbe->refCount==2 && appProbe->refCount==2);
    HandleTcpChecked(&probeIp,&probeAck,sizeof(probeAck));
    assert(workerProbe->pendingWakeup==1 && appProbe->pendingWakeup==1);
    assert(workerProbe->refCount==1 && appProbe->refCount==1 && !g_tcpWorkerWaiter[i]);
    // A timeout or interruption removes only the registration owned by it.
    {SocketWaitRegistration registration(g_sockets[i],workerProbe,true);
     SpinLockAcquire(&g_sockets[i].lock);SetTcpWorkerWaiterLocked(i,workerProbe);SpinLockRelease(&g_sockets[i].lock);
     SockSetPollWaiter(i,appProbe);}
    assert(workerProbe->refCount==1 && appProbe->refCount==2 && !g_tcpWorkerWaiter[i]);
    SockClearPollWaiter(i,appProbe);SockClose(i);delete workerProbe;delete appProbe;
    // Blocking timeouts release waiter refs without relying on socket close.
    // Another FD owner outlives the waiting thread, as with dup/fork.
    waiter = new Process{}; waiter->refCount = 1;
    i = create(); SockRef(i);
    std::thread timeoutConnect([&] {
        currentProcess = waiter;
        SockAddrIn address{}; address.sin_addr = htonl(0x7f000001);
        address.sin_port = htons(200);
        assert(SockConnect(i, &address) == -110);
        assert(waiter->refCount == 1 && g_sockets[i].pollWaiter == nullptr);
        SockClose(i); // the other owner survives thread exit
        ProcessUnref(waiter); currentProcess = nullptr;
    });
    timeoutConnect.join();
    assert(waiter->refCount == 0 && published(i));
    SockClose(i); delete waiter;

    waiter = new Process{}; waiter->refCount = 1;
    i = create(); setupTcp(i); currentProcess = waiter;
    uint8_t payload = 1;
    assert(TcpWaitForDataAck(g_sockets[i], i, 10, &payload, 1) == -110);
    assert(waiter->refCount == 1 && g_sockets[i].pollWaiter == nullptr);
    assert(g_sockets[i].tcpState == TcpState::Closed && g_sockets[i].tcpRstRecv);
    assert(SockGetConnectError(i) == 110 && SockGetConnectError(i) == 0);
    currentProcess = nullptr; SockClose(i); delete waiter;
    // The full send path may not leave an established stream after the
    // caller's sole retransmission copy is lost to a timeout.
    waiter = new Process{}; waiter->refCount = 1;
    i=create();setupTcp(i);currentProcess=waiter;ticks=1;
    unsigned finsBefore=sentFins;
    assert(SockSend(i,&payload,1)==-110);
    assert(g_sockets[i].tcpState==TcpState::Closed && !g_sockets[i].connected);
    assert(SockGetConnectError(i)==110 && SockGetConnectError(i)==0);
    uint8_t recvByte=0;assert(SockRecv(i,&recvByte,1,true)==-104);
    assert(SockSend(i,&payload,1)==-104);
    assert(waiter->refCount==1 && !g_sockets[i].pollWaiter);
    currentProcess=nullptr;SockClose(i);assert(sentFins==finsBefore);delete waiter;
    // An ACK delivered on the deadline wake wins before the locked timeout decision.
    waiter=new Process{};waiter->refCount=1;
    i=create();setupTcp(i);currentProcess=waiter;g_sockets[i].tcpSndNxt=11;ticks=1;
    deadlineAckTick=30001;deadlineAckSocket=i;
    assert(TcpWaitForDataAck(g_sockets[i],i,10,&payload,1)==0);
    assert(deadlineAckSocket==-1 && g_sockets[i].tcpSndUna==11);
    assert(g_sockets[i].tcpState==TcpState::Established && SockGetConnectError(i)==0);
    currentProcess=nullptr;SockClose(i);delete waiter;
    // The optional flight emits two segments before the first cumulative ACK.
    waiter=new Process{};waiter->refCount=1;
    i=create();setupTcp(i);currentProcess=waiter;ticks=1;g_sockets[i].tcpSndWnd=65535;
    g_tcpTwoPacketFlight=true;skipDataAcks=1;acknowledgeDataCount=1;capturedDataCount=0;
    {uint8_t data[1072]{};assert(SockSend(i,data,sizeof(data))==sizeof(data));}
    assert(capturedDataCount==2 && capturedDataSeq[0]==10 && capturedDataSeq[1]==546 && ticks==1);
    assert(g_sockets[i].tcpSndUna==1082 && g_sockets[i].tcpSndNxt==1082);
    g_tcpTwoPacketFlight=false;currentProcess=nullptr;SockClose(i);delete waiter;
    // One vectored send fills MSS slots across boundaries in both sender
    // modes. An empty vector may have an invalid base without being read.
    for (bool flight : {false,true}) {
        waiter=new Process{};waiter->refCount=1;
        i=create();setupTcp(i);currentProcess=waiter;ticks=1;g_sockets[i].tcpSndWnd=65535;
        g_tcpTwoPacketFlight=flight;acknowledgeDataCount=2;capturedDataCount=0;
        uint8_t a[300]{},b[772]{};
        TcpSendVector v[]={{reinterpret_cast<uint64_t>(a),sizeof(a)},{~uint64_t(0),0},
                           {reinterpret_cast<uint64_t>(b),sizeof(b)}};
        assert(SockSendUserVector(i,v,3,1072)==1072);
        assert(capturedDataCount==2 && capturedDataSeq[0]==10 && capturedDataSeq[1]==546);
        g_tcpTwoPacketFlight=false;currentProcess=nullptr;SockClose(i);delete waiter;
    }
    // A failure in the next vector cannot reserve its slot; the preceding
    // acknowledged slot is returned as partial progress.
    for (bool flight : {false,true}) {
        waiter=new Process{};waiter->refCount=1;
        i=create();setupTcp(i);currentProcess=waiter;ticks=1;g_sockets[i].tcpSndWnd=65535;
        g_tcpTwoPacketFlight=flight;acknowledgeDataCount=1;failUserCopyAfter=1;
        uint8_t a[536]{},b[536]{};
        TcpSendVector v[]={{reinterpret_cast<uint64_t>(a),sizeof(a)},
                           {reinterpret_cast<uint64_t>(b),sizeof(b)}};
        assert(SockSendUserVector(i,v,2,1072)==536);
        assert(g_sockets[i].tcpSndNxt==546);
        failUserCopyAfter=-1;g_tcpTwoPacketFlight=false;currentProcess=nullptr;SockClose(i);delete waiter;
    }
    // A retry uses the retained vector bytes, not the modified user source.
    for (bool flight : {false,true}) {
        waiter=new Process{};waiter->refCount=1;
        i=create();setupTcp(i);currentProcess=waiter;ticks=1;g_sockets[i].tcpSndWnd=65535;
        g_tcpTwoPacketFlight=flight;uint8_t value=3;stagedPayloadCount=0;
        mutateUserOnSend=&value;skipDataAcks=1;acknowledgeDataCount=1;
        TcpSendVector v[]={{reinterpret_cast<uint64_t>(&value),1}};
        assert(SockSendUserVector(i,v,1,1)==1);
        assert(value==9 && stagedPayloadCount==2 && stagedPayloads[0]==3 && stagedPayloads[1]==3);
        mutateUserOnSend=nullptr;g_tcpTwoPacketFlight=false;currentProcess=nullptr;SockClose(i);delete waiter;
    }
    // A window change during caller-side copy must be observed before any
    // sequence reservation. Partial credit trims the first packet; zero
    // credit publishes nothing until a later window update.
    waiter=new Process{};waiter->refCount=1;
    i=create();setupTcp(i);currentProcess=waiter;ticks=1;g_sockets[i].tcpSndWnd=65535;
    g_tcpTwoPacketFlight=true;capturedDataCount=0;acknowledgeDataCount=3;
    shrinkWindowOnCopy=i;copyWindowValue=200;dataAckWindow=200;
    {uint8_t data[536]{};assert(SockSendUser(i,reinterpret_cast<uint64_t>(data),sizeof(data))==536);}
    assert(capturedDataCount==3 && capturedDataSeq[0]==10 && capturedDataSeq[1]==210 && capturedDataSeq[2]==410);
    dataAckWindow=65535;g_tcpTwoPacketFlight=false;currentProcess=nullptr;SockClose(i);delete waiter;
    waiter=new Process{};waiter->refCount=1;
    i=create();setupTcp(i);currentProcess=waiter;ticks=1;g_sockets[i].tcpSndWnd=65535;
    g_tcpTwoPacketFlight=true;capturedDataCount=0;acknowledgeDataCount=1;lastDataSubmitTick=0;
    shrinkWindowOnCopy=i;copyWindowValue=0;windowUpdateSocket=i;windowUpdateTick=11;
    {uint8_t data=7;assert(SockSendUser(i,reinterpret_cast<uint64_t>(&data),1)==1);}
    assert(capturedDataCount==1 && capturedDataSeq[0]==10 && lastDataSubmitTick>=11);
    g_tcpTwoPacketFlight=false;currentProcess=nullptr;SockClose(i);delete waiter;
    // A fault after a valid prefix within the same MSS must discard the
    // unfinished slot, without reserving or transmitting any of that prefix.
    for (bool flight : {false,true}) {
        waiter=new Process{};waiter->refCount=1;
        i=create();setupTcp(i);currentProcess=waiter;ticks=1;g_sockets[i].tcpSndWnd=65535;
        g_tcpTwoPacketFlight=flight;capturedDataCount=0;failUserCopyAfter=1;
        uint8_t a[300]{},b[236]{};
        TcpSendVector v[]={{reinterpret_cast<uint64_t>(a),sizeof(a)},
                           {reinterpret_cast<uint64_t>(b),sizeof(b)}};
        assert(SockSendUserVector(i,v,2,536)==-14);
        assert(capturedDataCount==0 && g_sockets[i].tcpSndNxt==10);
        failUserCopyAfter=-1;g_tcpTwoPacketFlight=false;currentProcess=nullptr;SockClose(i);delete waiter;
    }
    // Four-slot control: cumulative ACK after all four submissions, and local
    // EAGAIN at each position must retry the same range without a hole.
    for(unsigned failAt=0;failAt<=4;++failAt){
        waiter=new Process{};waiter->refCount=1;
        i=create();setupTcp(i);currentProcess=waiter;ticks=1;g_sockets[i].tcpSndWnd=65535;
        g_tcpFourPacketFlight=true;skipDataAcks=3;acknowledgeDataCount=1;capturedDataCount=0;failDataAttempt=failAt;
        {uint8_t data[2144]{};assert(SockSend(i,data,sizeof(data))==sizeof(data));}
        assert(capturedDataCount==(failAt?5u:4u) && g_sockets[i].tcpSndUna==2154 && g_sockets[i].tcpSndNxt==2154);
        if(failAt)assert(capturedDataSeq[failAt-1]==capturedDataSeq[failAt]);
        g_tcpFourPacketFlight=false;currentProcess=nullptr;SockClose(i);delete waiter;
    }
    // Reuse ring slots over a longer stream, including a short final packet.
    waiter=new Process{};waiter->refCount=1;
    i=create();setupTcp(i);currentProcess=waiter;ticks=1;g_sockets[i].tcpSndWnd=65535;
    g_tcpFourPacketFlight=true;skipDataAcks=3;acknowledgeDataCount=10;capturedDataCount=0;
    {uint8_t data[6439]{};assert(SockSend(i,data,sizeof(data))==sizeof(data));}
    assert(g_sockets[i].tcpSndUna==6449 && g_sockets[i].tcpSndNxt==6449);
    acknowledgeDataCount=0;g_tcpFourPacketFlight=false;currentProcess=nullptr;SockClose(i);delete waiter;
    // Drop the second of four packets; later packets elicit duplicate ACKs
    // and the timer retransmits the missing middle before completing.
    waiter=new Process{};waiter->refCount=1;
    i=create();setupTcp(i);currentProcess=waiter;ticks=1;g_sockets[i].tcpSndWnd=65535;
    g_tcpFourPacketFlight=true;fourLossMode=true;fourLossCount=0;capturedDataCount=0;
    {uint8_t data[2144]{};assert(SockSend(i,data,sizeof(data))==sizeof(data));}
    assert(fourLossCount==5 && capturedDataSeq[0]==10 && capturedDataSeq[1]==546 &&
           capturedDataSeq[2]==1082 && capturedDataSeq[3]==1618 && capturedDataSeq[4]==546);
    assert(g_sockets[i].tcpSndUna==2154 && g_sockets[i].tcpSndNxt==2154);
    fourLossMode=false;g_tcpFourPacketFlight=false;currentProcess=nullptr;SockClose(i);delete waiter;
    // ACK-driven growth persists across calls, reaches a bounded eight-MSS
    // flight, and is reset when the socket slot is reused.
    waiter=new Process{};waiter->refCount=1;
    i=create();setupTcp(i);currentProcess=waiter;ticks=1;g_sockets[i].tcpSndWnd=65535;
    g_tcpAdaptiveFlight=true;
    for(unsigned n=0;n<6;++n){uint8_t data[536]{};acknowledgeDataCount=1;assert(SockSend(i,data,sizeof(data))==sizeof(data));}
    assert(g_sockets[i].tcpFlightControl.cwnd==8*536);
    skipDataAcks=7;acknowledgeDataCount=1;capturedDataCount=0;
    {uint8_t data[8*536]{};assert(SockSend(i,data,sizeof(data))==sizeof(data));}
    assert(capturedDataCount==8 && g_sockets[i].tcpFlightControl.cwnd==8*536);
    const int oldSlot=i;g_tcpAdaptiveFlight=false;currentProcess=nullptr;SockClose(i);delete waiter;
    i=create();assert(i==oldSlot && g_sockets[i].tcpFlightControl.cwnd==0);SockClose(i);
    // The separate 16-slot mode starts at two MSS, grows across calls, and
    // reuses the larger ring over several turns without leaking its buffer.
    waiter=new Process{};waiter->refCount=1;
    i=create();setupTcp(i);currentProcess=waiter;ticks=1;g_sockets[i].tcpSndWnd=65535;
    g_tcpAdaptiveFlight=true;g_tcpAdaptiveFlight16=true;
    skipDataAcks=1;acknowledgeDataCount=1;capturedDataCount=0;
    {uint8_t data[1072]{};assert(SockSend(i,data,sizeof(data))==sizeof(data));}
    assert(capturedDataCount==2 && g_sockets[i].tcpFlightControl.cwnd==4*536);
    for(unsigned n=0;n<12;++n){uint8_t data[536]{};acknowledgeDataCount=1;assert(SockSend(i,data,sizeof(data))==sizeof(data));}
    assert(g_sockets[i].tcpFlightControl.cwnd==16*536);
    const unsigned wideFrees=frees.load();skipDataAcks=15;acknowledgeDataCount=40;capturedDataCount=0;
    {uint8_t data[48*536]{};assert(SockSend(i,data,sizeof(data))==sizeof(data));}
    assert(capturedDataCount==48 && frees==wideFrees+1);
    for(unsigned n=1;n<48;++n)assert(capturedDataSeq[n]==capturedDataSeq[n-1]+536);
    acknowledgeDataCount=0;g_tcpAdaptiveFlight16=false;g_tcpAdaptiveFlight=false;
    currentProcess=nullptr;SockClose(i);delete waiter;
    // Allocation failure precedes any sequence reservation or transmission.
    waiter=new Process{};waiter->refCount=1;
    i=create();setupTcp(i);currentProcess=waiter;ticks=1;g_sockets[i].tcpSndWnd=65535;
    g_tcpAdaptiveFlight=true;g_tcpAdaptiveFlight16=true;capturedDataCount=0;failAllocation=0;
    {uint8_t data[536]{};assert(SockSend(i,data,sizeof(data))==-12);}
    assert(capturedDataCount==0 && g_sockets[i].tcpSndNxt==10 && g_sockets[i].tcpSndUna==10);
    failAllocation=-1;g_tcpAdaptiveFlight16=false;g_tcpAdaptiveFlight=false;
    currentProcess=nullptr;SockClose(i);delete waiter;
    // RTO reduces the flight before a retransmission and clears its recovery
    // episode only after forward ACK progress.
    waiter=new Process{};waiter->refCount=1;
    i=create();setupTcp(i);currentProcess=waiter;ticks=1;g_sockets[i].tcpSndWnd=65535;
    g_tcpAdaptiveFlight=true;skipDataAcks=1;acknowledgeDataCount=1;capturedDataCount=0;observeFlightControlSocket=i;
    {uint8_t data[536]{};assert(SockSend(i,data,sizeof(data))==sizeof(data));}
    assert(observedRetryCwnd==536 && observedRetryThreshold==1072 && !g_sockets[i].tcpFlightControl.recovering);
    observeFlightControlSocket=-1;g_tcpAdaptiveFlight=false;currentProcess=nullptr;SockClose(i);delete waiter;
    // Opt-in diagnostics count real sends and exclude retransmitted segments
    // from timing samples, without changing their completion semantics.
    waiter=new Process{};waiter->refCount=1;
    i=create();setupTcp(i);currentProcess=waiter;ticks=1;g_sockets[i].tcpSndWnd=65535;
    g_tcpAdaptiveFlight=true;g_tcpSendProbe=true;g_tcpSendProbeStats={};
    acknowledgeDataCount=1;
    {uint8_t data[536]{};assert(SockSend(i,data,sizeof(data))==sizeof(data));}
    assert(g_tcpSendProbeStats.calls==1 && g_tcpSendProbeStats.bytes==536 &&
           g_tcpSendProbeStats.submitted==536 && g_tcpSendProbeStats.acked==536 &&
           g_tcpSendProbeStats.samples==1 && g_tcpSendProbeStats.retries==0);
    skipDataAcks=1;acknowledgeDataCount=1;
    {uint8_t data[536]{};assert(SockSend(i,data,sizeof(data))==sizeof(data));}
    assert(g_tcpSendProbeStats.calls==2 && g_tcpSendProbeStats.samples==1 && g_tcpSendProbeStats.retries==1);
    g_tcpSendProbe=false;g_tcpAdaptiveFlight=false;currentProcess=nullptr;SockClose(i);delete waiter;
    // Two ACKs before the sender resumes use the latest observed ACK time,
    // not a claimed first-covering RTT.
    waiter=new Process{};waiter->refCount=1;
    i=create();setupTcp(i);currentProcess=waiter;ticks=1;g_sockets[i].tcpSndWnd=65535;
    g_tcpAdaptiveFlight=true;g_tcpSendProbe=true;g_tcpSendProbeStats={};
    skipDataAcks=2;deadlineAckTick=21;deadlineAckValue=546;deadlineSecondAckValue=1082;deadlineAckSocket=i;
    {uint8_t data[1072]{};assert(SockSend(i,data,sizeof(data))==sizeof(data));}
    assert(g_tcpSendProbeStats.samples==2 && g_tcpSendProbeStats.rttTicks==46 &&
           g_tcpSendProbeStats.resumeTicks==0 && g_tcpSendProbeStats.drainWaits>0);
    g_tcpSendProbe=false;g_tcpAdaptiveFlight=false;currentProcess=nullptr;SockClose(i);delete waiter;
    // A full eight-slot flight counts both slot and congestion waits even
    // before the ninth segment can be reserved.
    waiter=new Process{};waiter->refCount=1;
    i=create();setupTcp(i);currentProcess=waiter;ticks=1;g_sockets[i].tcpSndWnd=65535;
    g_tcpAdaptiveFlight=true;g_tcpSendProbe=true;g_tcpSendProbeStats={};
    g_sockets[i].tcpFlightControl.Init(536);g_sockets[i].tcpFlightControl.Ack(6*536,536);
    skipDataAcks=8;acknowledgeDataCount=1;deadlineAckTick=21;deadlineAckValue=10+8*536;deadlineAckSocket=i;
    {uint8_t data[9*536]{};assert(SockSend(i,data,sizeof(data))==sizeof(data));}
    assert(g_tcpSendProbeStats.slotWaits>0 && g_tcpSendProbeStats.congestionWaits>0 &&
           g_tcpSendProbeStats.maxOutstanding==8*536);
    g_tcpSendProbe=false;g_tcpAdaptiveFlight=false;currentProcess=nullptr;SockClose(i);delete waiter;
    // A lost middle packet in an adaptive flight must recover the missing
    // range, preserve later submitted bytes, and reduce the congestion window.
    for(bool wide : {false,true}) {
    waiter=new Process{};waiter->refCount=1;
    i=create();setupTcp(i);currentProcess=waiter;ticks=1;g_sockets[i].tcpSndWnd=65535;
    g_tcpAdaptiveFlight=true;g_tcpAdaptiveFlight16=wide;g_sockets[i].tcpFlightControl.Init(536,wide?16:8);
    g_sockets[i].tcpFlightControl.Ack(2*536,536,wide?16:8);
    fourLossMode=true;fourLossCount=0;capturedDataCount=0;observeFlightControlSocket=i;
    {uint8_t data[2144]{};assert(SockSend(i,data,sizeof(data))==sizeof(data));}
    assert(fourLossCount==5 && capturedDataSeq[0]==10 && capturedDataSeq[1]==546 &&
           capturedDataSeq[2]==1082 && capturedDataSeq[3]==1618 && capturedDataSeq[4]==546);
    assert(observedRetryCwnd==536 && observedRetryThreshold>=2*536);
    assert(g_sockets[i].tcpSndUna==2154 && g_sockets[i].tcpSndNxt==2154 &&
           !g_sockets[i].tcpFlightControl.recovering);
    observeFlightControlSocket=-1;fourLossMode=false;g_tcpAdaptiveFlight16=false;g_tcpAdaptiveFlight=false;
    currentProcess=nullptr;SockClose(i);delete waiter;
    }
    // An EAGAIN tail stays unsent after head RTO shrinks cwnd, until forward
    // ACK progress grants credit again.
    for(bool wide : {false,true}) {
    waiter=new Process{};waiter->refCount=1;
    i=create();setupTcp(i);currentProcess=waiter;ticks=1;g_sockets[i].tcpSndWnd=65535;
    g_tcpAdaptiveFlight=true;g_tcpAdaptiveFlight16=wide;capturedDataCount=0;skipDataAcks=2;acknowledgeDataCount=1;
    rejectDataSeq=546;rejectDataRemaining=20;firstDataRetryTick=0;
    deadlineAckTick=251;deadlineAckValue=546;deadlineAckSocket=i;
    {uint8_t data[1072]{};assert(SockSend(i,data,sizeof(data))==sizeof(data));}
    assert(deadlineAckSocket==-1 && capturedDataCount==23 && capturedDataSeq[0]==10 &&
           capturedDataSeq[1]==546 && firstDataRetryTick==201 && lastDataSubmitTick>=251);
    g_tcpAdaptiveFlight16=false;g_tcpAdaptiveFlight=false;currentProcess=nullptr;SockClose(i);delete waiter;
    }
    // Wide mode preserves wraparound, forged-ACK rejection, partial-copy and
    // window-reopen behavior through its separately allocated flight buffer.
    waiter=new Process{};waiter->refCount=1;
    i=create();setupTcp(i);currentProcess=waiter;ticks=1;g_sockets[i].tcpSndWnd=65535;
    g_tcpAdaptiveFlight=true;g_tcpAdaptiveFlight16=true;g_sockets[i].tcpSndNxt=g_sockets[i].tcpSndUna=0xffffff00u;
    skipDataAcks=1;acknowledgeDataCount=1;
    {uint8_t data[1072]{};assert(SockSend(i,data,sizeof(data))==sizeof(data));}
    assert(g_sockets[i].tcpSndUna==0xffffff00u+1072u);
    g_tcpAdaptiveFlight16=false;g_tcpAdaptiveFlight=false;currentProcess=nullptr;SockClose(i);delete waiter;
    waiter=new Process{};waiter->refCount=1;
    i=create();setupTcp(i);currentProcess=waiter;ticks=1;g_sockets[i].tcpSndWnd=65535;
    g_tcpAdaptiveFlight=true;g_tcpAdaptiveFlight16=true;failDataSubmissions=1;ackUnsentOnFailure=true;
    {uint8_t data=0;assert(SockSend(i,&data,1)==-5);}
    assert(g_sockets[i].tcpState==TcpState::Closed);
    g_tcpAdaptiveFlight16=false;g_tcpAdaptiveFlight=false;currentProcess=nullptr;SockClose(i);delete waiter;
    waiter=new Process{};waiter->refCount=1;
    i=create();setupTcp(i);currentProcess=waiter;ticks=1;g_sockets[i].tcpSndWnd=65535;
    g_tcpAdaptiveFlight=true;g_tcpAdaptiveFlight16=true;failUserCopyAfter=1;deadlineAckTick=11;deadlineAckSocket=i;
    {uint8_t data[1072]{};assert(SockSendUser(i,reinterpret_cast<uint64_t>(data),sizeof(data))==536);}
    assert(g_sockets[i].tcpState==TcpState::Established);failUserCopyAfter=-1;
    g_tcpAdaptiveFlight16=false;g_tcpAdaptiveFlight=false;currentProcess=nullptr;SockClose(i);delete waiter;
    waiter=new Process{};waiter->refCount=1;
    i=create();setupTcp(i);currentProcess=waiter;ticks=1;g_sockets[i].tcpSndWnd=0;
    g_tcpAdaptiveFlight=true;g_tcpAdaptiveFlight16=true;windowUpdateTick=11;windowUpdateSocket=i;acknowledgeDataCount=1;
    {uint8_t data=0;assert(SockSend(i,&data,1)==1);}
    assert(windowUpdateSocket==-1 && g_sockets[i].tcpSndNxt==11);
    g_tcpAdaptiveFlight16=false;g_tcpAdaptiveFlight=false;currentProcess=nullptr;SockClose(i);delete waiter;
    waiter=new Process{};waiter->refCount=1;
    i=create();setupTcp(i);currentProcess=waiter;ticks=1;g_sockets[i].tcpSndWnd=65535;
    g_tcpAdaptiveFlight=true;g_tcpAdaptiveFlight16=true;flightPartialMode=1;flightPartialCount=0;
    {uint8_t data[1072]{};assert(SockSend(i,data,sizeof(data))==sizeof(data));}
    assert(flightPartialCount==3 && flightRetrySeq==20 && flightRetryLen==526);
    flightPartialMode=0;g_tcpAdaptiveFlight16=false;g_tcpAdaptiveFlight=false;currentProcess=nullptr;SockClose(i);delete waiter;
    waiter=new Process{};waiter->refCount=1;
    i=create();setupTcp(i);currentProcess=waiter;ticks=1;g_sockets[i].tcpSndWnd=65535;
    g_tcpAdaptiveFlight=true;g_tcpAdaptiveFlight16=true;signalOnDataSend=true;
    {uint8_t data[1072]{};assert(SockSend(i,data,sizeof(data))==-4);}
    assert(g_sockets[i].tcpState==TcpState::Closed);
    g_tcpAdaptiveFlight16=false;g_tcpAdaptiveFlight=false;currentProcess=nullptr;SockClose(i);delete waiter;
    waiter=new Process{};waiter->refCount=1;
    i=create();setupTcp(i);currentProcess=waiter;ticks=1;g_sockets[i].tcpSndWnd=0;
    g_tcpAdaptiveFlight=true;g_tcpAdaptiveFlight16=true;
    {uint8_t data=0;assert(SockSend(i,&data,1)==-110);}
    assert(g_sockets[i].tcpSndNxt==10 && g_sockets[i].tcpState==TcpState::Established);
    g_tcpAdaptiveFlight16=false;g_tcpAdaptiveFlight=false;currentProcess=nullptr;SockClose(i);delete waiter;
    // Reconnecting an existing socket starts with fresh congestion state.
    i=create();g_sockets[i].tcpFlightControl.Init(536);g_sockets[i].tcpFlightControl.Ack(536,536);
    SockSetNonblock(i,true);
    {SockAddrIn address{};address.sin_family=AF_INET;address.sin_addr=htonl(0x7f000001);address.sin_port=htons(200);
     assert(SockConnect(i,&address)==-115);}
    assert(g_sockets[i].tcpFlightControl.cwnd==0 && !g_sockets[i].tcpFlightControl.recovering);
    SockClose(i);
    // The opt-in neighbor path retains the reserved range while ARP resolves,
    // then sends it once and completes only after the peer acknowledges it.
    {
        NetIf nif{};nif.transmit=captureFrame;nif.mac={{2,3,4,5,6,7}};
        nif.ipAddr=htonl(0x0a000201);nif.netmask=htonl(0xffffff00);
        g_netIfs[0]=&nif;g_netIfCount=1;++g_interfaceGeneration;
        g_arpAsyncProbe=AsyncArpTracker{};g_arpAsyncProbeEnabled=true;
        g_tcpAsyncNeighbor=true;g_tcpTwoPacketFlight=true;
        waiter=new Process{};waiter->refCount=1;i=create();setupTcp(i);currentProcess=waiter;ticks=1;
        g_sockets[i].localIp=nif.ipAddr;g_sockets[i].remoteIp=htonl(0x0a000202);g_sockets[i].tcpSndWnd=65535;
        injectReplyDuringTransmit=true;injectTcpAck=true;acknowledgeDataCount=1;capturedDataCount=0;frameTransmitCalls=0;
        uint8_t data[64];for(unsigned n=0;n<sizeof(data);++n)data[n]=static_cast<uint8_t>(n+1);
        assert(SockSend(i,data,sizeof(data))==sizeof(data));
        assert(capturedDataCount==1 && capturedDataSeq[0]==10 && g_sockets[i].tcpSndUna==74);
        assert(frameTransmitCalls>=2);
        assert(capturedFrameLength>=sizeof(EthHeader)+sizeof(Ipv4Header)+sizeof(TcpHeader)+sizeof(data));
        assert(memcmp(capturedFrame+sizeof(EthHeader)+sizeof(Ipv4Header)+sizeof(TcpHeader),data,sizeof(data))==0);
        injectTcpAck=false;g_tcpAsyncNeighbor=false;g_tcpTwoPacketFlight=false;g_arpAsyncProbeEnabled=false;
        currentProcess=nullptr;SockClose(i);delete waiter;g_netIfs[0]=nullptr;g_netIfCount=0;
        g_arpAsyncProbe=AsyncArpTracker{};
    }
    // An unresolved neighbor times out without publishing the reserved data.
    {
        NetIf nif{};nif.transmit=captureFrame;nif.mac={{2,3,4,5,6,7}};
        nif.ipAddr=htonl(0x0a000201);nif.netmask=htonl(0xffffff00);
        g_netIfs[0]=&nif;g_netIfCount=1;++g_interfaceGeneration;
        g_arpAsyncProbe=AsyncArpTracker{};g_arpAsyncProbeEnabled=true;
        g_tcpAsyncNeighbor=true;g_tcpTwoPacketFlight=true;
        waiter=new Process{};waiter->refCount=1;i=create();setupTcp(i);currentProcess=waiter;ticks=1;
        g_sockets[i].localIp=nif.ipAddr;g_sockets[i].remoteIp=htonl(0x0a000202);g_sockets[i].tcpSndWnd=65535;
        injectReplyDuringTransmit=false;injectTcpAck=true;capturedDataCount=0;frameTransmitCalls=0;
        uint8_t data[64]{};assert(SockSend(i,data,sizeof(data))==-110);
        assert(capturedDataCount==0 && g_sockets[i].tcpState==TcpState::Closed && SockGetConnectError(i)==110);
        assert(frameTransmitCalls==3 && ticks.load()>=1501 && ticks.load()<=3001);
        injectTcpAck=false;g_tcpAsyncNeighbor=false;g_tcpTwoPacketFlight=false;g_arpAsyncProbeEnabled=false;
        currentProcess=nullptr;SockClose(i);delete waiter;g_netIfs[0]=nullptr;g_netIfCount=0;
        g_arpAsyncProbe=AsyncArpTracker{};
    }
    // Run the real flight through queue storage for the following loss,
    // copy-fault, cancellation, wrap, window and forged-ACK cases.
    g_tcpQueueStage=true;
    waiter=new Process{};waiter->refCount=1;
    i=create();setupTcp(i);currentProcess=waiter;ticks=1;g_sockets[i].tcpSndWnd=65535;
    g_tcpTwoPacketFlight=true;failAllocation=0;capturedDataCount=0;
    {uint8_t data=1;assert(SockSend(i,&data,1)==-12);}
    assert(g_sockets[i].tcpSndNxt==10 && capturedDataCount==0);
    failAllocation=-1;g_tcpTwoPacketFlight=false;currentProcess=nullptr;SockClose(i);delete waiter;
    // Wrap the byte ring repeatedly in a real send, checking every original
    // and retried byte against a position-dependent pattern.
    waiter=new Process{};waiter->refCount=1;
    i=create();setupTcp(i);currentProcess=waiter;ticks=1;g_sockets[i].tcpSndWnd=65535;
    g_tcpTwoPacketFlight=true;failDataSubmissions=1;acknowledgeDataCount=41;capturedDataCount=0;verifyQueuePayload=true;partialFirstQueueAck=true;
    {uint8_t data[40*536+17];for(unsigned n=0;n<sizeof(data);++n)data[n]=static_cast<uint8_t>(n%251);
     assert(SockSend(i,data,sizeof(data))==sizeof(data));}
    assert(capturedDataCount==42 && g_sockets[i].tcpSndUna==10+40*536+17);
    verifyQueuePayload=false;partialFirstQueueAck=false;acknowledgeDataCount=0;g_tcpTwoPacketFlight=false;currentProcess=nullptr;SockClose(i);delete waiter;
    // A rejected second submission retries its original range and payload.
    waiter=new Process{};waiter->refCount=1;
    i=create();setupTcp(i);currentProcess=waiter;ticks=1;g_sockets[i].tcpSndWnd=65535;
    g_tcpTwoPacketFlight=true;failDataAttempt=2;skipDataAcks=1;acknowledgeDataCount=1;capturedDataCount=0;
    {uint8_t data[1072]{};assert(SockSend(i,data,sizeof(data))==sizeof(data));}
    assert(capturedDataCount==3 && capturedDataSeq[0]==10 && capturedDataSeq[1]==546 && capturedDataSeq[2]==546);
    g_tcpTwoPacketFlight=false;currentProcess=nullptr;SockClose(i);delete waiter;
    // Sequence arithmetic across wrap still permits two outstanding packets.
    waiter=new Process{};waiter->refCount=1;
    i=create();setupTcp(i);currentProcess=waiter;ticks=1;g_sockets[i].tcpSndWnd=65535;
    g_sockets[i].tcpSndNxt=g_sockets[i].tcpSndUna=0xffffff00u;
    g_tcpTwoPacketFlight=true;skipDataAcks=1;acknowledgeDataCount=1;capturedDataCount=0;
    {uint8_t data[1072]{};assert(SockSend(i,data,sizeof(data))==sizeof(data));}
    assert(g_sockets[i].tcpSndUna==0xffffff00u+1072u && capturedDataCount==2);
    g_tcpTwoPacketFlight=false;currentProcess=nullptr;SockClose(i);delete waiter;
    // A failed second copy drains the first outstanding packet and returns
    // its acknowledged bytes, preserving the stream.
    waiter=new Process{};waiter->refCount=1;
    i=create();setupTcp(i);currentProcess=waiter;ticks=1;g_sockets[i].tcpSndWnd=65535;
    g_tcpTwoPacketFlight=true;failUserCopyAfter=1;deadlineAckTick=11;deadlineAckSocket=i;
    {uint8_t data[1072]{};assert(SockSendUser(i,reinterpret_cast<uint64_t>(data),sizeof(data))==536);}
    assert(deadlineAckSocket==-1 && g_sockets[i].tcpState==TcpState::Established && SockGetConnectError(i)==0);
    failUserCopyAfter=-1;g_tcpTwoPacketFlight=false;currentProcess=nullptr;SockClose(i);delete waiter;
    // A pending signal while bytes are outstanding closes the stream rather
    // than abandoning retained retransmission data.
    waiter=new Process{};waiter->refCount=1;
    i=create();setupTcp(i);currentProcess=waiter;ticks=1;g_sockets[i].tcpSndWnd=65535;
    g_tcpTwoPacketFlight=true;signalOnDataSend=true;
    {uint8_t data[1072]{};assert(SockSend(i,data,sizeof(data))==-4);}
    assert(g_sockets[i].tcpState==TcpState::Closed && SockGetConnectError(i)==4);
    g_tcpTwoPacketFlight=false;currentProcess=nullptr;SockClose(i);delete waiter;
    // A peer ACK cannot turn an EAGAIN-rejected local reservation into a
    // successful write. The compromised stream is made terminal.
    waiter=new Process{};waiter->refCount=1;
    i=create();setupTcp(i);currentProcess=waiter;ticks=1;g_sockets[i].tcpSndWnd=65535;
    g_tcpTwoPacketFlight=true;failDataSubmissions=1;ackUnsentOnFailure=true;
    {uint8_t data=0;assert(SockSend(i,&data,1)==-5);}
    assert(g_sockets[i].tcpState==TcpState::Closed && SockGetConnectError(i)==5);
    g_tcpTwoPacketFlight=false;currentProcess=nullptr;SockClose(i);delete waiter;
    // A local retry waits when the peer closes its window after reservation.
    waiter=new Process{};waiter->refCount=1;
    i=create();setupTcp(i);currentProcess=waiter;ticks=1;g_sockets[i].tcpSndWnd=65535;
    g_tcpTwoPacketFlight=true;failDataSubmissions=1;shrinkWindowOnFailure=true;
    windowUpdateTick=51;windowUpdateSocket=i;acknowledgeDataCount=1;
    {uint8_t data=0;assert(SockSend(i,&data,1)==1);}
    assert(windowUpdateSocket==-1 && lastDataSubmitTick>=51 && g_sockets[i].tcpSndUna==11);
    g_tcpTwoPacketFlight=false;currentProcess=nullptr;SockClose(i);delete waiter;
    // A window-blocked unsent second slot must not suppress retransmission
    // of a lost first slot. Reopen the window only after that retransmission.
    waiter=new Process{};waiter->refCount=1;
    i=create();setupTcp(i);currentProcess=waiter;ticks=1;g_sockets[i].tcpSndWnd=65535;
    g_tcpTwoPacketFlight=true;capturedDataCount=0;skipDataAcks=1;acknowledgeDataCount=2;
    failDataAttempt=2;shrinkWindowOnFailure=true;failureAckOverride=10;dataAckWindow=0;
    windowUpdateTick=251;windowUpdateSocket=i;
    {uint8_t data[1072]{};assert(SockSend(i,data,sizeof(data))==sizeof(data));}
    assert(capturedDataCount==4 && capturedDataSeq[0]==10 && capturedDataSeq[1]==546 &&
           capturedDataSeq[2]==10 && capturedDataSeq[3]==546);
    assert(windowUpdateSocket==-1 && lastDataSubmitTick>=251);
    dataAckWindow=65535;g_tcpTwoPacketFlight=false;currentProcess=nullptr;SockClose(i);delete waiter;
    // Repeated local EAGAIN for the second packet cannot starve the first
    // packet's retransmission timer.
    waiter=new Process{};waiter->refCount=1;
    i=create();setupTcp(i);currentProcess=waiter;ticks=1;g_sockets[i].tcpSndWnd=65535;
    g_tcpTwoPacketFlight=true;capturedDataCount=0;skipDataAcks=1;acknowledgeDataCount=2;
    rejectDataSeq=546;rejectDataRemaining=25;firstDataRetryTick=0;
    {uint8_t data[1072]{};assert(SockSend(i,data,sizeof(data))==sizeof(data));}
    assert(firstDataRetryTick==201 && rejectDataRemaining==0);
    g_tcpTwoPacketFlight=false;currentProcess=nullptr;SockClose(i);delete waiter;
    // Short local retries must not starve an older unacknowledged packet's RTO.
    waiter=new Process{};waiter->refCount=1;
    i=create();setupTcp(i);currentProcess=waiter;ticks=1;g_sockets[i].tcpSndWnd=65535;
    g_tcpTwoPacketFlight=true;g_tcpAsyncFastLocalRetry=true;capturedDataCount=0;skipDataAcks=1;acknowledgeDataCount=2;
    rejectDataSeq=546;rejectDataRemaining=250;firstDataRetryTick=0;
    {uint8_t data[1072]{};assert(SockSend(i,data,sizeof(data))==sizeof(data));}
    assert(firstDataRetryTick==201 && rejectDataRemaining==0);
    g_tcpAsyncFastLocalRetry=false;g_tcpTwoPacketFlight=false;currentProcess=nullptr;SockClose(i);delete waiter;
    // Partial ACK followed by loss retries only the oldest missing suffix.
    waiter=new Process{};waiter->refCount=1;
    i=create();setupTcp(i);currentProcess=waiter;ticks=1;g_sockets[i].tcpSndWnd=65535;
    g_tcpTwoPacketFlight=true;flightPartialMode=1;flightPartialCount=0;
    {uint8_t data[1072]{};assert(SockSend(i,data,sizeof(data))==sizeof(data));}
    assert(flightPartialCount==3 && flightRetrySeq==20 && flightRetryLen==526);
    assert(g_sockets[i].tcpSndUna==1082 && g_sockets[i].tcpSndNxt==1082);
    flightPartialMode=0;g_tcpTwoPacketFlight=false;currentProcess=nullptr;SockClose(i);delete waiter;
    waiter=new Process{};waiter->refCount=1;
    i=create();setupTcp(i);currentProcess=waiter;ticks=1;g_sockets[i].tcpSndWnd=65535;
    g_tcpTwoPacketFlight=true;flightPartialMode=2;flightPartialCount=0;
    {uint8_t data[1072]{};assert(SockSend(i,data,sizeof(data))==sizeof(data));}
    assert(flightPartialCount==3 && flightRetrySeq==556 && flightRetryLen==526);
    flightPartialMode=0;g_tcpTwoPacketFlight=false;currentProcess=nullptr;SockClose(i);delete waiter;
    // Zero-window wait consumes no sequence space; a later window-only ACK
    // permits progress, while a persistent zero window ends without aborting.
    waiter=new Process{};waiter->refCount=1;
    i=create();setupTcp(i);currentProcess=waiter;ticks=1;g_sockets[i].tcpSndWnd=0;
    g_tcpTwoPacketFlight=true;windowUpdateTick=11;windowUpdateSocket=i;acknowledgeDataCount=1;
    {uint8_t data=0;assert(SockSend(i,&data,1)==1);}
    assert(windowUpdateSocket==-1 && g_sockets[i].tcpSndNxt==11);
    g_tcpTwoPacketFlight=false;currentProcess=nullptr;SockClose(i);delete waiter;
    waiter=new Process{};waiter->refCount=1;
    i=create();setupTcp(i);currentProcess=waiter;ticks=1;g_sockets[i].tcpSndWnd=0;g_tcpTwoPacketFlight=true;
    {uint8_t data=0;assert(SockSend(i,&data,1)==-110);}
    assert(g_sockets[i].tcpSndNxt==10 && g_sockets[i].tcpState==TcpState::Established);
    g_tcpTwoPacketFlight=false;currentProcess=nullptr;SockClose(i);delete waiter;
    // Local EAGAIN retries the same sequence rather than reserving a hole.
    waiter=new Process{};waiter->refCount=1;
    i=create();setupTcp(i);currentProcess=waiter;ticks=1;g_sockets[i].tcpSndWnd=65535;
    g_tcpTwoPacketFlight=true;failDataSubmissions=1;acknowledgeDataCount=2;capturedDataCount=0;
    {uint8_t data[1072]{};assert(SockSend(i,data,sizeof(data))==sizeof(data));}
    assert(capturedDataCount==3 && capturedDataSeq[0]==10 && capturedDataSeq[1]==10);
    assert(g_sockets[i].tcpSndUna==1082 && g_sockets[i].tcpSndNxt==1082);
    g_tcpTwoPacketFlight=false;g_tcpQueueStage=false;currentProcess=nullptr;SockClose(i);delete waiter;
    // Local retry preserves the reservation and is bounded even if busy persists.
    waiter=new Process{};waiter->refCount=1;
    i=create();setupTcp(i);currentProcess=waiter;ticks=1;g_sockets[i].tcpSndWnd=65535;
    g_tcpTwoPacketFlight=true;g_tcpAsyncFastLocalRetry=true;failDataSubmissions=1;acknowledgeDataCount=2;capturedDataCount=0;firstDataRetryTick=0;
    {uint8_t data[1072]{};assert(SockSend(i,data,sizeof(data))==sizeof(data));}
    assert(capturedDataCount==3 && capturedDataSeq[0]==10 && capturedDataSeq[1]==10 && firstDataRetryTick==2);
    assert(g_sockets[i].tcpSndUna==1082 && g_sockets[i].tcpSndNxt==1082);
    g_tcpAsyncFastLocalRetry=false;g_tcpTwoPacketFlight=false;currentProcess=nullptr;SockClose(i);delete waiter;
    waiter=new Process{};waiter->refCount=1;
    i=create();setupTcp(i);currentProcess=waiter;ticks=1;g_sockets[i].tcpSndWnd=65535;
    g_tcpTwoPacketFlight=true;g_tcpAsyncFastLocalRetry=true;rejectDataSeq=10;rejectDataRemaining=100000;capturedDataCount=0;
    {uint8_t data=0;assert(SockSend(i,&data,1)==-110);}
    assert(g_sockets[i].tcpState==TcpState::Closed && SockGetConnectError(i)==110);
    rejectDataRemaining=0;g_tcpAsyncFastLocalRetry=false;g_tcpTwoPacketFlight=false;currentProcess=nullptr;SockClose(i);delete waiter;
    // Previously ACKed chunks are reported even when the next one times out.
    waiter=new Process{};waiter->refCount=1;
    i=create();setupTcp(i);currentProcess=waiter;ticks=1;acknowledgeDataCount=1;
    {uint8_t data[537]{};assert(SockSend(i,data,sizeof(data))==536);}
    assert(g_sockets[i].tcpState==TcpState::Closed && SockGetConnectError(i)==110);
    currentProcess=nullptr;SockClose(i);delete waiter;
    // Faulting user copies never reserve the next sequence range, and a
    // later fault returns only previously acknowledged bytes.
    waiter=new Process{};waiter->refCount=1;
    i=create();setupTcp(i);currentProcess=waiter;ticks=1;failUserCopyAfter=0;
    {uint8_t data[537]{};assert(SockSendUser(i,reinterpret_cast<uint64_t>(data),sizeof(data))==-14);}
    assert(g_sockets[i].tcpSndNxt==10 && g_sockets[i].tcpState==TcpState::Established);
    failUserCopyAfter=1;acknowledgeDataCount=1;
    {uint8_t data[537]{};assert(SockSendUser(i,reinterpret_cast<uint64_t>(data),sizeof(data))==536);}
    assert(g_sockets[i].tcpSndNxt==546 && g_sockets[i].tcpState==TcpState::Established);
    failUserCopyAfter=-1;currentProcess=nullptr;SockClose(i);delete waiter;
    // A mutation after transmission must not alter a retransmission.
    waiter=new Process{};waiter->refCount=1;
    i=create();setupTcp(i);currentProcess=waiter;ticks=1;
    {uint8_t data=3;stagedPayloadCount=0;mutateUserOnSend=&data;skipDataAcks=1;acknowledgeDataCount=1;
     assert(SockSendUser(i,reinterpret_cast<uint64_t>(&data),1)==1);
     assert(data==9 && stagedPayloadCount==2 && stagedPayloads[0]==3 && stagedPayloads[1]==3);mutateUserOnSend=nullptr;}
    currentProcess=nullptr;SockClose(i);delete waiter;
    // Data received before the timeout stays readable before the error.
    waiter=new Process{};waiter->refCount=1;
    i=create();setupTcp(i);currentProcess=waiter;ticks=1;
    SpinLockAcquire(&g_sockets[i].lock);TcpEnqueueData(g_sockets[i],&payload,1);SpinLockRelease(&g_sockets[i].lock);
    assert(SockSend(i,&payload,1)==-110);
    recvByte=0;assert(SockRecv(i,&recvByte,1,true)==1 && recvByte==payload);
    assert(SockRecv(i,&recvByte,1,true)==-104);
    currentProcess=nullptr;SockClose(i);delete waiter;
    // A busy NIC must not lose a cumulative ACK. Exercise actual HandleTcp,
    // real send failure and the production maintenance timer, without any
    // later packet prompting the retry.
    i=create();setupTcp(i);ticks=100;rejectPureAcks=2;acceptedPureAcks=0;
    uint64_t failuresBefore=__atomic_load_n(&g_tcpAckSubmissionFailures,__ATOMIC_RELAXED);
    deliver(i);deliver(i);
    assert(g_sockets[i].tcpRcvNxt==22 && g_sockets[i].tcpUnackedSegs==1 && acceptedPureAcks==0);
    ticks=141;TcpStatsMaybeFlush();assert(g_sockets[i].tcpUnackedSegs==1 && acceptedPureAcks==0);
    // Receive progress and free-window changes may occur while the first ACK
    // is in flight; a retry must use a fresh snapshot rather than stale bytes.
    SpinLockAcquire(&g_sockets[i].lock);
    g_sockets[i].tcpRcvNxt=25;g_sockets[i].rxCount=3;
    const auto expectedWindow=TcpAdvertisedWindow(TcpReceiveFree(g_sockets[i]),g_sockets[i].tcpRcvWndScale,0);
    SpinLockRelease(&g_sockets[i].lock);
    ticks=182;TcpStatsMaybeFlush();
    assert(acceptedPureAcks==1 && lastAck==25 && lastWindow==expectedWindow && g_sockets[i].tcpUnackedSegs==0);
    assert(__atomic_load_n(&g_tcpAckSubmissionFailures,__ATOMIC_RELAXED)==failuresBefore+2);
    SockClose(i);
    i=create();setupTcp(i);ticks=200;rejectPureAcks=1;acceptedPureAcks=0;updateAckSlot=i;
    deliver(i);deliver(i);
    assert(g_sockets[i].tcpRcvNxt==23 && g_sockets[i].tcpUnackedSegs==1 && g_sockets[i].tcpLastDataTick==7);
    ticks=201;TcpStatsMaybeFlush();assert(acceptedPureAcks==1 && lastAck==23);
    SockClose(i);
    i=create();setupTcp(i);ticks=300;rejectPureAcks=1;acceptedPureAcks=0;
    deliver(i);deliver(i);assert(g_sockets[i].tcpUnackedSegs==1);
    SpinLockAcquire(&g_sockets[i].lock);g_sockets[i].tcpState=TcpState::Closed;SpinLockRelease(&g_sockets[i].lock);
    ticks=341;TcpStatsMaybeFlush();assert(acceptedPureAcks==0 && g_sockets[i].tcpUnackedSegs==0);
    SockClose(i);
    // Draining a nearly full receive buffer must succeed even when its window
    // update is rejected; maintenance retries the current window afterward.
    i=create();setupTcp(i);ticks=400;rejectPureAcks=1;acceptedPureAcks=0;
    g_sockets[i].rxCount=Socket::RX_DEFAULT-100;g_sockets[i].rxTail=0;
    uint8_t received[2048]{};assert(SockRecv(i,received,sizeof(received),true)==sizeof(received));
    assert(g_sockets[i].tcpUnackedSegs==1 && acceptedPureAcks==0);
    const auto reopened=TcpAdvertisedWindow(TcpReceiveFree(g_sockets[i]),g_sockets[i].tcpRcvWndScale,0);
    ticks=441;TcpStatsMaybeFlush();assert(acceptedPureAcks==1 && lastWindow==reopened && g_sockets[i].tcpUnackedSegs==0);
    SockClose(i);
    // The unlocked window-update tail pins its incarnation while close is
    // pending; no receive storage is reclaimed before that tail returns.
    i=create();setupTcp(i);ticks=500;rejectPureAcks=1;pauseOnlyPureAck=true;pauseTransmit=true;transmitting=false;releaseTransmit=false;
    g_sockets[i].rxCount=Socket::RX_DEFAULT-100;g_sockets[i].rxTail=0;
    before=frees;std::thread reader([&]{uint8_t bytes[2048];assert(SockRecv(i,bytes,sizeof(bytes),true)==sizeof(bytes));});
    await([]{return transmitting.load();});closed=false;
    std::thread closeDuringWindow([&]{SockClose(i);closed=true;});
    await([&]{return !published(i);});assert(reservedSlot(i) && !closed && frees==before && g_sockets[i].rxBuf);
    releaseTransmit=true;reader.join();closeDuringWindow.join();pauseTransmit=false;pauseOnlyPureAck=false;assert(closed);
    // Real receive dispatch must ignore stale, future, unacknowledged and
    // out-of-window advertisements, while accepting an equal-sequence reopen.
    i=create();setupTcp(i);g_sockets[i].tcpSndNxt=12;g_sockets[i].tcpSndWnd=100;
    deliverControl(i,20,10,TCP_ACK,50);
    assert(g_sockets[i].tcpSndWnd==50 && g_sockets[i].tcpSndWlValid);
    deliverControl(i,19,10,TCP_ACK,99);assert(g_sockets[i].tcpSndWnd==50);
    deliverControl(i,20,9,TCP_ACK,99);assert(g_sockets[i].tcpSndWnd==50);
    deliverControl(i,20,13,TCP_ACK,99);assert(g_sockets[i].tcpSndWnd==50);
    deliverControl(i,20,10,0,99);assert(g_sockets[i].tcpSndWnd==50);
    deliverControl(i,1000000,10,TCP_ACK,99);assert(g_sockets[i].tcpSndWnd==50);
    deliverControl(i,20,10,TCP_ACK,0);assert(g_sockets[i].tcpSndWnd==0);
    waiter=new Process{};waiter->refCount=1;SockSetPollWaiter(i,waiter);wakeCount=wakes;
    deliverControl(i,20,10,TCP_ACK,80);
    assert(g_sockets[i].tcpSndWnd==80 && wakes==wakeCount+1 && waiter->refCount==1);
    deliverControl(i,20,10,TCP_RST|TCP_ACK,99);assert(g_sockets[i].tcpSndWnd==80);
    SockClose(i);delete waiter;
    // Sequence and ACK ordering use modular comparisons around wraparound.
    i=create();setupTcp(i);g_sockets[i].tcpRcvNxt=0xfffffffeu;
    g_sockets[i].tcpSndUna=0xfffffffeu;g_sockets[i].tcpSndNxt=2;
    deliverControl(i,0xfffffffeu,0xfffffffeu,TCP_ACK,30);
    deliverControl(i,0u,1u,TCP_ACK,40);assert(g_sockets[i].tcpSndWnd==40);
    deliverControl(i,0xffffffffu,1u,TCP_ACK,50);assert(g_sockets[i].tcpSndWnd==40);
    SockClose(i);
    // Active-open SYN window is unscaled even when scaling is negotiated;
    // subsequent acceptable ACK windows are scaled.
    i=create();setupTcp(i);g_sockets[i].tcpState=TcpState::SynSent;
    g_sockets[i].tcpSndUna=10;g_sockets[i].tcpSndNxt=11;g_sockets[i].tcpSndWnd=90;
    deliverControl(i,70,9,TCP_SYN|TCP_ACK,1234);
    assert(g_sockets[i].tcpState==TcpState::SynSent && g_sockets[i].tcpSndWnd==90 && !g_sockets[i].tcpSndWlValid);
    {
        Ipv4Header packetIp{};packetIp.srcIp=2;packetIp.dstIp=1;
        struct {TcpHeader tcp;uint8_t option[4];} packet{};
        packet.tcp.srcPort=htons(200);packet.tcp.dstPort=htons(100);packet.tcp.seqNum=htonl(70);
        packet.tcp.ackNum=htonl(11);packet.tcp.flags=TCP_SYN|TCP_ACK;packet.tcp.window=htons(1234);packet.tcp.dataOff=6<<4;
        packet.option[0]=1;packet.option[1]=3;packet.option[2]=3;packet.option[3]=3;
        HandleTcpChecked(&packetIp,&packet,sizeof(packet));
    }
    assert(g_sockets[i].tcpState==TcpState::Established && g_sockets[i].tcpSndWnd==1234 && g_sockets[i].tcpSndWndScale==3);
    deliverControl(i,71,11,TCP_ACK,30);assert(g_sockets[i].tcpSndWnd==240);
    SockClose(i);
    // A passive SYN supplies an unscaled initial window and its final ACK
    // initializes ordering without negotiating scale.
    i=create();listenPort(i, 100, 4);
    {Ipv4Header packetIp{};packetIp.srcIp=2;packetIp.dstIp=1;TcpHeader packet{};
     packet.srcPort=htons(200);packet.dstPort=htons(100);packet.seqNum=htonl(70);
     packet.flags=TCP_SYN;packet.window=htons(1234);packet.dataOff=5<<4;HandleTcpChecked(&packetIp,&packet,sizeof(packet));}
    assert(g_sockets[i].acceptQueueCount==1);int child=g_sockets[i].acceptQueue[0];
    assert(g_sockets[child].tcpSndWnd==1234 && !g_sockets[child].tcpSndWlValid);
    deliverControl(child,71,g_sockets[child].tcpSndNxt,TCP_ACK,500);
    assert(g_sockets[child].tcpState==TcpState::Established && g_sockets[child].tcpSndWnd==500 && g_sockets[child].tcpSndWlValid);
    SockClose(i);
    // A zero receive window permits an empty ACK at RCV.NXT, but not a
    // payload-bearing update, even when the ACK number itself is valid.
    i=create();setupTcp(i);g_sockets[i].rxCount=Socket::RX_DEFAULT;
    deliverControl(i,20,10,TCP_ACK,200);assert(g_sockets[i].tcpSndWnd==200);
    auto clippedBefore=__atomic_load_n(&g_tcpReceiveDiagnostics.clippedSegments,__ATOMIC_RELAXED);
    {Ipv4Header packetIp{};packetIp.srcIp=2;packetIp.dstIp=1;
     struct {TcpHeader tcp;uint8_t byte;} packet{};packet.tcp.srcPort=htons(200);packet.tcp.dstPort=htons(100);
     packet.tcp.seqNum=htonl(20);packet.tcp.ackNum=htonl(10);packet.tcp.flags=TCP_ACK;
     packet.tcp.window=htons(300);packet.tcp.dataOff=5<<4;HandleTcpChecked(&packetIp,&packet,sizeof(TcpHeader)+1);}
    assert(g_sockets[i].tcpSndWnd==200);
    assert(__atomic_load_n(&g_tcpReceiveDiagnostics.clippedSegments,__ATOMIC_RELAXED)==clippedBefore+1);SockClose(i);
    // An overlapping segment is trimmed by receive processing; the window
    // order retains its original sequence rather than the trimmed position.
    i=create();setupTcp(i);
    {Ipv4Header packetIp{};packetIp.srcIp=2;packetIp.dstIp=1;
     struct {TcpHeader tcp;uint8_t bytes[2];} packet{};packet.tcp.srcPort=htons(200);packet.tcp.dstPort=htons(100);
     packet.tcp.seqNum=htonl(19);packet.tcp.ackNum=htonl(10);packet.tcp.flags=TCP_ACK;
     packet.tcp.window=htons(400);packet.tcp.dataOff=5<<4;HandleTcpChecked(&packetIp,&packet,sizeof(TcpHeader)+2);}
    assert(g_sockets[i].tcpSndWnd==400 && g_sockets[i].tcpSndWl1==19 && g_sockets[i].tcpRcvNxt==21);
    SockClose(i);
    // Diagnostic counters reflect the actual OOO admission and overlap paths.
    i=create();setupTcp(i);
    auto arrivals=__atomic_load_n(&g_tcpReceiveDiagnostics.oooArrivals,__ATOMIC_RELAXED);
    auto held=__atomic_load_n(&g_tcpReceiveDiagnostics.oooStored,__ATOMIC_RELAXED);
    auto overlaps=__atomic_load_n(&g_tcpReceiveDiagnostics.oooOverlap,__ATOMIC_RELAXED);
    {Ipv4Header packetIp{};packetIp.srcIp=2;packetIp.dstIp=1;
     struct {TcpHeader tcp;uint8_t byte;} packet{};packet.tcp.srcPort=htons(200);packet.tcp.dstPort=htons(100);
     packet.tcp.seqNum=htonl(21);packet.tcp.ackNum=htonl(10);packet.tcp.flags=TCP_ACK;
     packet.tcp.window=htons(400);packet.tcp.dataOff=5<<4;
     HandleTcpChecked(&packetIp,&packet,sizeof(TcpHeader)+1);HandleTcpChecked(&packetIp,&packet,sizeof(TcpHeader)+1);}
    assert(__atomic_load_n(&g_tcpReceiveDiagnostics.oooArrivals,__ATOMIC_RELAXED)==arrivals+2);
    assert(__atomic_load_n(&g_tcpReceiveDiagnostics.oooStored,__ATOMIC_RELAXED)==held+1);
    assert(__atomic_load_n(&g_tcpReceiveDiagnostics.oooOverlap,__ATOMIC_RELAXED)==overlaps+1);
    SockClose(i);
    // Sparse future segments use sequence positions, without a slot cap.
    i=create();setupTcp(i);
    {
        auto& socket=g_sockets[i];
        constexpr unsigned flights=2048;
        const uint8_t byte=42;
        for(unsigned n=0;n<flights;++n)assert(TcpStoreOoo(socket,21+2*n,&byte,1,100,g_tcpReceiveDiagnostics));
        assert(socket.tcpOooBytes==flights);
        assert(TcpReceiveFree(socket)==Socket::RX_DEFAULT);
        assert(!TcpStoreOoo(socket,20+Socket::RX_DEFAULT,&byte,1,100,g_tcpReceiveDiagnostics));
        TcpReapOoo(socket,30100);
        assert(socket.tcpOooBytes==0);
    }
    SockClose(i);
    // Reassemble a full advertised window backwards across both TCP
    // sequence wrap and receive-buffer wrap, without copying retained bytes.
    i=create();setupTcp(i);
    {
        auto& socket=g_sockets[i];
        constexpr uint32_t sequence=0xffffffe0u;
        socket.tcpRcvNxt=sequence;
        socket.rxHead=socket.rxTail=Socket::RX_DEFAULT-31;
        Ipv4Header ip{};ip.srcIp=2;ip.dstIp=1;
        struct {TcpHeader tcp;uint8_t bytes[1460];} packet{};
        packet.tcp.srcPort=htons(200);packet.tcp.dstPort=htons(100);
        packet.tcp.ackNum=htonl(10);packet.tcp.flags=TCP_ACK;
        packet.tcp.window=htons(400);packet.tcp.dataOff=5<<4;
        for(uint32_t end=Socket::RX_DEFAULT;end>1;){
            const uint32_t start=end>sizeof(packet.bytes)+1 ? end-sizeof(packet.bytes) : 1;
            packet.tcp.seqNum=htonl(sequence+start);
            for(uint32_t n=start;n<end;++n)packet.bytes[n-start]=static_cast<uint8_t>(n);
            HandleTcpChecked(&ip,&packet,sizeof(TcpHeader)+end-start);
            end=start;
        }
        assert(socket.tcpOooBytes==Socket::RX_DEFAULT-1 && socket.rxCount==0);
        packet.tcp.seqNum=htonl(sequence);packet.bytes[0]=0;
        HandleTcpChecked(&ip,&packet,sizeof(TcpHeader)+1);
        assert(socket.tcpOooBytes==0 && socket.tcpRcvNxt==sequence+Socket::RX_DEFAULT);
        uint8_t data[4096];
        for(uint32_t base=0;base<Socket::RX_DEFAULT;base+=sizeof(data)){
            assert(SockRecv(i,data,sizeof(data),true)==sizeof(data));
            for(uint32_t n=0;n<sizeof(data);++n)assert(data[n]==static_cast<uint8_t>(base+n));
        }
    }
    SockClose(i);
    // Overlapping future data fills its novel suffix and preserves the
    // first arrival in the shared bytes.
    i=create();setupTcp(i);
    {
        auto& socket=g_sockets[i];
        const uint8_t first[]={2,3,4}, second[]={99,5,6}, prefix[]={0,1};
        assert(TcpStoreOoo(socket,22,first,sizeof(first),100,g_tcpReceiveDiagnostics));
        assert(TcpStoreOoo(socket,24,second,sizeof(second),100,g_tcpReceiveDiagnostics));
        assert(socket.tcpOooBytes==5);
        TcpEnqueueData(socket,prefix,sizeof(prefix));
        socket.tcpRcvNxt+=sizeof(prefix);
        assert(TcpDrainOoo(socket));
        uint8_t output[7];
        assert(SockRecv(i,output,sizeof(output),true)==sizeof(output));
        for(uint32_t n=0;n<sizeof(output);++n)assert(output[n]==n);
    }
    SockClose(i);
    // A retransmission that covers retained future bytes must retire those
    // entries without delivering them twice.
    i=create();setupTcp(i);
    {Ipv4Header ip{};ip.srcIp=2;ip.dstIp=1;
     struct {TcpHeader tcp;uint8_t bytes[4];} packet{};packet.tcp.srcPort=htons(200);packet.tcp.dstPort=htons(100);
     packet.tcp.ackNum=htonl(10);packet.tcp.flags=TCP_ACK;packet.tcp.window=htons(400);packet.tcp.dataOff=5<<4;
     packet.tcp.seqNum=htonl(22);packet.bytes[0]=2;HandleTcpChecked(&ip,&packet,sizeof(TcpHeader)+1);
     packet.tcp.seqNum=htonl(20);for(unsigned n=0;n<4;++n)packet.bytes[n]=n;HandleTcpChecked(&ip,&packet,sizeof(TcpHeader)+4);}
    {uint8_t data[4]{};assert(SockRecv(i,data,sizeof(data),true)==4);for(unsigned n=0;n<4;++n)assert(data[n]==n);}
    assert(g_sockets[i].tcpOooBytes==0);
    SockClose(i);
    // A partially covered retained segment contributes only its new suffix.
    i=create();setupTcp(i);
    {Ipv4Header ip{};ip.srcIp=2;ip.dstIp=1;
     struct {TcpHeader tcp;uint8_t bytes[3];} packet{};packet.tcp.srcPort=htons(200);packet.tcp.dstPort=htons(100);
     packet.tcp.ackNum=htonl(10);packet.tcp.flags=TCP_ACK;packet.tcp.window=htons(400);packet.tcp.dataOff=5<<4;
     packet.tcp.seqNum=htonl(22);for(unsigned n=0;n<3;++n)packet.bytes[n]=n+2;HandleTcpChecked(&ip,&packet,sizeof(TcpHeader)+3);
     packet.tcp.seqNum=htonl(20);for(unsigned n=0;n<3;++n)packet.bytes[n]=n;HandleTcpChecked(&ip,&packet,sizeof(TcpHeader)+3);}
    {uint8_t data[5]{};assert(SockRecv(i,data,sizeof(data),true)==5);for(unsigned n=0;n<5;++n)assert(data[n]==n);}
    assert(g_sockets[i].tcpOooBytes==0);SockClose(i);
    // A segment corrupted after its checksum was computed is dropped before
    // any state change; the intact retransmission is then accepted.
    i=create();setupTcp(i);
    {Ipv4Header ip{};ip.srcIp=2;ip.dstIp=1;
     struct {TcpHeader tcp;uint8_t bytes[4];} packet{};packet.tcp.srcPort=htons(200);packet.tcp.dstPort=htons(100);
     packet.tcp.ackNum=htonl(10);packet.tcp.flags=TCP_ACK;packet.tcp.window=htons(400);packet.tcp.dataOff=5<<4;
     packet.tcp.seqNum=htonl(20);for(unsigned n=0;n<4;++n)packet.bytes[n]=uint8_t(n+1);
     packet.tcp.checksum=TcpChecksum(ip.srcIp,ip.dstIp,&packet,sizeof(packet));
     const uint64_t bad=g_tcpReceiveDiagnostics.checksumBad;const uint32_t packets=g_sockets[i].rxPktCount;
     packet.bytes[2]^=0x10;HandleTcp(&ip,&packet,sizeof(packet));
     assert(g_tcpReceiveDiagnostics.checksumBad==bad+1);
     assert(g_sockets[i].rxCount==0 && g_sockets[i].tcpRcvNxt==20 && g_sockets[i].rxPktCount==packets);
     packet.bytes[2]^=0x10;HandleTcp(&ip,&packet,sizeof(packet));
     assert(g_tcpReceiveDiagnostics.checksumBad==bad+1 && g_sockets[i].tcpRcvNxt==24);}
    {uint8_t data[4]{};assert(SockRecv(i,data,sizeof(data),true)==4);for(unsigned n=0;n<4;++n)assert(data[n]==n+1);}
    SockClose(i);
    // Retained data shares the RX budget, leaving room for a missing prefix.
    i=create();setupTcp(i);g_sockets[i].rxCount=Socket::RX_DEFAULT-4;
    {Ipv4Header ip{};ip.srcIp=2;ip.dstIp=1;
     struct {TcpHeader tcp;uint8_t bytes[2];} packet{};packet.tcp.srcPort=htons(200);packet.tcp.dstPort=htons(100);
     packet.tcp.ackNum=htonl(10);packet.tcp.flags=TCP_ACK;packet.tcp.window=htons(400);packet.tcp.dataOff=5<<4;
     packet.tcp.seqNum=htonl(22);HandleTcpChecked(&ip,&packet,sizeof(TcpHeader)+2);
     assert(g_sockets[i].tcpOooBytes==2 && TcpReceiveFree(g_sockets[i])==4);
     packet.tcp.seqNum=htonl(20);HandleTcpChecked(&ip,&packet,sizeof(TcpHeader)+2);}
    assert(g_sockets[i].tcpOooBytes==0 && g_sockets[i].rxCount==Socket::RX_DEFAULT && g_sockets[i].tcpRcvNxt==24);
    SockClose(i);
    // Neighbor resolution from receive processing (Dell 2026-11-16). The
    // bridge host's replies arrived, but the SYN-ACK was resolved by net_poll,
    // which waited 1.5 s for a reply only it could process, and the 32-entry
    // table (filled by LAN chatter, no eviction) could not retain the reply.
    {
        g_arpTable.Flush();
        NetIf nif{};nif.transmit=captureFrame;nif.mac={{2,0,0,0,0,1}};
        nif.ipAddr=htonl(0xc0a85506);nif.netmask=htonl(0xffffff00);
        g_netIfs[0]=&nif;g_netIfCount=1;g_netIf=&nif; // service requests route by subnet
        const MacAddr broadcast={{0xff,0xff,0xff,0xff,0xff,0xff}},zero={};
        const uint32_t host=htonl(0xc0a85508);const MacAddr hostMac={{0xa4,0xbb,0x6d,0x81,0x34,0x13}};
        uint8_t arp[42];
        Process poll{};poll.refCount=1;Process user{};user.refCount=1;
        Process* previous=currentProcess;currentProcess=&poll;g_netPollThread=&poll;
        assert(NetNeighborWaitMode()==NeighborWait::Never);
        // Requests between other hosts are not learned.
        for(uint32_t n=0;n<200;++n){
            MacAddr sha={{0x10,0,0,0,static_cast<uint8_t>(n>>8),static_cast<uint8_t>(n)}};
            buildArp(arp,ARP_OP_REQUEST,broadcast,sha,htonl(0xc0a85500+10+n%200),zero,htonl(0xc0a85501));
            NetReceive(&nif,arp,sizeof(arp));
        }
        assert(g_arpTable.Count()==0);
        // Requests for us create entries (answered); more than fit: eviction.
        frameTransmitCalls=0;
        for(uint32_t n=0;n<ARP_CACHE_SIZE+8;++n){
            ticks=ticks.load()+1;
            MacAddr sha={{0x12,0,0,0,static_cast<uint8_t>(n>>8),static_cast<uint8_t>(n)}};
            buildArp(arp,ARP_OP_REQUEST,broadcast,sha,htonl(0x0a000000+20+n),zero,nif.ipAddr);
            NetReceive(&nif,arp,sizeof(arp));
        }
        assert(g_arpTable.Count()==ARP_CACHE_SIZE && frameTransmitCalls==ARP_CACHE_SIZE+8);
        // SYN-ACK to the host from net_poll: queued plus one broadcast request, no wait.
        uint8_t frame[60]{};reinterpret_cast<EthHeader*>(frame)->etherType=htons(ETH_TYPE_IPV4);frame[59]=0x5a;
        frameTransmitCalls=0;uint64_t before=ticks.load();
        assert(NetNeighborTransmit(&nif,host,frame,sizeof(frame))==0 && ticks.load()==before);
        const auto* request=reinterpret_cast<const ArpPacket*>(capturedFrame+sizeof(EthHeader));
        assert(frameTransmitCalls==1 && capturedFrameLength==42 && request->tpa==host && ntohs(request->oper)==ARP_OP_REQUEST);
        assert(g_arpTable.QueuedFrames()==1);
        // The reply, received by the same thread, releases the queued frame.
        buildArp(arp,ARP_OP_REPLY,nif.mac,hostMac,host,nif.mac,nif.ipAddr);
        NetReceive(&nif,arp,sizeof(arp));
        assert(frameTransmitCalls==2 && capturedFrameLength==sizeof(frame) && capturedFrame[59]==0x5a);
        assert(!memcmp(capturedFrame,&hostMac,6) && g_arpTable.QueuedFrames()==0);
        assert(NetNeighborTransmit(&nif,host,frame,sizeof(frame))==0 && frameTransmitCalls==3);
        // An unsolicited (gratuitous) announcement updates the existing entry.
        const MacAddr moved={{0xa4,0xbb,0x6d,0x81,0x34,0x99}};
        buildArp(arp,ARP_OP_REPLY,broadcast,moved,host,broadcast,host);
        NetReceive(&nif,arp,sizeof(arp));
        assert(NetNeighborTransmit(&nif,host,frame,sizeof(frame))==0 && !memcmp(capturedFrame,&moved,6));
        // A reply addressed to us is retained even with no outstanding entry.
        g_arpTable.Flush();buildArp(arp,ARP_OP_REPLY,nif.mac,hostMac,host,nif.mac,nif.ipAddr);
        NetReceive(&nif,arp,sizeof(arp));
        frameTransmitCalls=0;
        assert(NetNeighborTransmit(&nif,host,frame,sizeof(frame))==0 && frameTransmitCalls==1 && !memcmp(capturedFrame,&hostMac,6));
        // Probes (spa 0), our own address and multicast senders are not learned.
        const unsigned count=g_arpTable.Count();
        buildArp(arp,ARP_OP_REQUEST,broadcast,hostMac,0,zero,nif.ipAddr);NetReceive(&nif,arp,sizeof(arp));
        buildArp(arp,ARP_OP_REPLY,nif.mac,hostMac,nif.ipAddr,nif.mac,nif.ipAddr);NetReceive(&nif,arp,sizeof(arp));
        buildArp(arp,ARP_OP_REPLY,nif.mac,broadcast,htonl(0xc0a85509),nif.mac,nif.ipAddr);NetReceive(&nif,arp,sizeof(arp));
        assert(g_arpTable.Count()==count);
        // Unresolved neighbors are failed by the poll-loop service, dropping frames.
        const uint32_t dead=htonl(0xc0a85563);const auto failDrops=g_arpTable.Stats().failDrops;
        frameTransmitCalls=0;
        for(int n=0;n<6;++n)assert(NetNeighborTransmit(&nif,dead,frame,sizeof(frame))==0);
        assert(g_arpTable.QueuedFrames()==ARP_QUEUE_PER_NEIGHBOR && frameTransmitCalls==1);
        for(int n=0;n<4;++n){ticks=ticks.load()+ARP_RETRY_MS;ArpService();}
        assert(g_arpTable.QueuedFrames()==0 && g_arpTable.Stats().failDrops==failDrops+ARP_QUEUE_PER_NEIGHBOR);
        assert(frameTransmitCalls==3); // three requests in total, then failure
        // Ordinary threads may wait (bounded); the same thread inside NetReceive may not.
        currentProcess=&user;
        assert(NetNeighborWaitMode()==NeighborWait::Block);
        {NetRxScope scope;assert(NetNeighborWaitMode()==NeighborWait::Never);
         {NetRxScope nested;assert(NetNeighborWaitMode()==NeighborWait::Never);}
         assert(NetNeighborWaitMode()==NeighborWait::Never);}
        assert(NetNeighborWaitMode()==NeighborWait::Block);
        before=ticks.load();frameTransmitCalls=0;
        assert(NetNeighborTransmit(&nif,dead,frame,sizeof(frame))==-2);
        assert(ticks.load()-before>=3*ARP_RETRY_MS && frameTransmitCalls==3 && !g_arpWaiters[0].process);
        // A blocked resolver is woken by the reply for its address.
        g_arpTable.Flush();
        {MacAddr mac{};std::atomic<bool> done{false};
         wakeOnlyProcess=&user;
         std::thread resolver([&]{currentProcess=&user;assert(ArpResolve(host,&mac));done=true;});
         await([&]{SpinLockAcquire(&g_arpLock);bool waiting=g_arpWaiters[0].process==&user;SpinLockRelease(&g_arpLock);return waiting;});
         buildArp(arp,ARP_OP_REPLY,nif.mac,hostMac,host,nif.mac,nif.ipAddr);
         currentProcess=&poll;NetReceive(&nif,arp,sizeof(arp));
         resolver.join();wakeOnlyProcess=nullptr;assert(done && !memcmp(&mac,&hostMac,6) && user.refCount==1);}
        currentProcess=previous;g_netPollThread=nullptr;g_arpTable.Flush();
        g_netIfs[0]=nullptr;g_netIfCount=0;g_netIf=nullptr;
    }
    // A fast stream doubles its backing ring on application drain. Preserve
    // wrapped future bytes and their bitmap while the reader makes room.
    i=create();setupTcp(i);
    {
        auto& s=g_sockets[i];
        s.tcpRcvWndScale=Socket::RX_WINDOW_SCALE;
        s.tcpRxRtt=100;
        constexpr uint32_t drain=Socket::RX_DEFAULT*3/4;
        s.rxHead=s.rxTail=s.rxCapacity-drain-2;
        auto* data=static_cast<uint8_t*>(std::malloc(drain));
        auto* read=static_cast<uint8_t*>(std::malloc(drain));
        assert(data && read);
        for (uint32_t n=0;n<drain;++n)data[n]=static_cast<uint8_t>(n);
        TcpEnqueueData(s,data,drain);
        const uint8_t future[]={4,5,6,7};
        assert(TcpStoreOoo(s,s.tcpRcvNxt+1,future,sizeof(future),100,g_tcpReceiveDiagnostics));
        assert(SockRecv(i,read,drain,true)==int(drain) && !memcmp(data,read,drain));
        assert(s.rxCapacity==2*Socket::RX_DEFAULT && SockGetReceiveBuffer(i)==int(s.rxCapacity));
        assert(s.tcpOooBytes==sizeof(future));
        const uint8_t missing=3;
        TcpEnqueueData(s,&missing,1);
        ++s.tcpRcvNxt;
        assert(TcpDrainOoo(s) && SockRecv(i,read,5,true)==5);
        assert(read[0]==missing && !memcmp(read+1,future,sizeof(future)));
        const auto snap=CaptureTcpTxLocked(s);
        assert((uint32_t(snap.window)<<snap.windowScale)==s.rxLimit && snap.synWindow==65535);
        assert(SockSetReceiveBuffer(i,4096)==0 && SockGetReceiveBuffer(i)==8192);
        assert(TcpReceiveFree(s)==2*Socket::RX_DEFAULT); // bytes already promised
        s.tcpRcvNxt=s.tcpRxRightEdge;
        assert(TcpReceiveFree(s)==8192);
        assert(!TcpReceiveGrowthLocked(s,8192,101)); // manual option locks autotuning
        std::free(read);std::free(data);
    }
    SockClose(i);
    i=create();setupTcp(i);
    {
        auto& s=g_sockets[i];
        s.tcpRcvWndScale=Socket::RX_WINDOW_SCALE;s.tcpRxRtt=100;
        assert(!TcpReceiveGrowthLocked(s,Socket::RX_DEFAULT/2,10));
        assert(!TcpReceiveGrowthLocked(s,Socket::RX_DEFAULT/2,211)); // slow drain
        failAllocation=1;
        const auto charged=g_socketRxBytes;
        assert(SockSetReceiveBuffer(i,Socket::RX_MAX)==-105);
        failAllocation=-1;
        assert(g_socketRxBytes==charged && s.rxLimit==Socket::RX_DEFAULT && !s.rxUserLimit);
        g_socketRxBytes=SocketRxBudget;
        assert(SockSetReceiveBuffer(i,Socket::RX_MAX)==-105);
        g_socketRxBytes=charged;
        assert(SockSetReceiveBuffer(i,-1)==0 && SockGetReceiveBuffer(i)==int(Socket::RX_MAX));
        assert(SockSetReceiveBuffer(i,0)==0 && SockGetReceiveBuffer(i)==int(Socket::RX_MIN));
    }
    SockClose(i);
    // MSG_PEEK copies without consuming and without touching flow control:
    // no window-update ACK, no growth accounting, readiness unchanged. A
    // consuming peek lost two thirds of a body read as {peek, peek, recv}.
    i=create();setupTcp(i);
    {
        auto& s=g_sockets[i];
        std::vector<uint8_t> stream(s.rxLimit);
        for(size_t n=0;n<stream.size();++n)stream[n]=static_cast<uint8_t>(n*7+n/251);
        s.rxTail=s.rxHead=s.rxCapacity-300; // the ring wraps inside the stream
        TcpEnqueueData(s,stream.data(),static_cast<uint32_t>(stream.size()));
        s.tcpRcvNxt+=static_cast<uint32_t>(stream.size());
        const uint32_t queued=s.rxCount,tail=s.rxTail,drained=s.tcpRxDrained;
        const uint64_t generation=s.pollGeneration;
        const unsigned sent=tcpSegmentsSent.load();
        uint8_t one=0;
        assert(SockRecvFlags(i,&one,1,SOCK_RECV_PEEK)==1 && one==stream[0]);
        std::vector<uint8_t> out(8192);
        for(int pass=0;pass<2;++pass){
            assert(SockRecvFlags(i,out.data(),4096,SOCK_RECV_PEEK|SOCK_RECV_DONTWAIT)==4096);
            assert(!memcmp(out.data(),stream.data(),4096));
        }
        assert(SockRecvFlags(i,out.data(),4096,SOCK_RECV_PEEK,5000)==4096 && !memcmp(out.data(),stream.data()+5000,4096));
        assert(SockRecvFlags(i,out.data(),4096,SOCK_RECV_PEEK,queued-10)==10 && !memcmp(out.data(),stream.data()+queued-10,10));
        assert(SockRecvFlags(i,out.data(),4096,SOCK_RECV_PEEK|SOCK_RECV_DONTWAIT,queued)==-11);
        assert(SockRecvFlags(i,nullptr,4096,SOCK_RECV_PEEK)==4096); // MSG_PEEK|MSG_TRUNC
        // Window full: a waiting MSG_WAITALL peek cannot get more, so it
        // returns at once (no block, which would advance the fixture clock).
        assert(TcpReceiveFree(s)==0);
        {auto* peeker=new Process{};peeker->refCount=1;peeker->pid=192;int result=0;const uint64_t before=ticks.load();
         std::thread t([&]{currentProcess=peeker;result=SockRecvFlags(i,out.data(),8192,SOCK_RECV_PEEK|SOCK_RECV_WAITALL,queued-100);currentProcess=nullptr;});
         t.join();assert(result==100 && ticks.load()==before && !memcmp(out.data(),stream.data()+queued-100,100));delete peeker;}
        assert(s.rxCount==queued && s.rxTail==tail && s.tcpRxDrained==drained && s.pollGeneration==generation);
        assert(tcpSegmentsSent.load()==sent && SockPollReady(i,true,false));
        // {peek, peek, recv} delivers the exact stream; consuming reads (only)
        // reopen the constrained window.
        std::vector<uint8_t> got;
        for(;;){
            uint8_t a[1000],b[1000],c[1000];
            const int pa=SockRecvFlags(i,a,sizeof(a),SOCK_RECV_PEEK|SOCK_RECV_DONTWAIT);
            if(pa==-11)break;
            const int pb=SockRecvFlags(i,b,sizeof(b),SOCK_RECV_PEEK|SOCK_RECV_DONTWAIT);
            const int pc=SockRecv(i,c,sizeof(c),true);
            assert(pa>0 && pa==pb && pb==pc && !memcmp(a,b,pa) && !memcmp(a,c,pa));
            got.insert(got.end(),c,c+pc);
        }
        assert(got==stream && s.rxCount==0 && tcpSegmentsSent.load()>sent);
        assert(!SockPollReady(i,true,false));
        // TCP MSG_TRUNC discards: the next read starts after the skipped bytes.
        const uint8_t more[]={1,2,3,4,5,6};
        TcpEnqueueData(s,more,sizeof(more));s.tcpRcvNxt+=sizeof(more);
        assert(SockRecvFlags(i,nullptr,3,SOCK_RECV_DISCARD)==3);
        assert(SockRecv(i,&one,1,true)==1 && one==4);
        // MSG_PEEK|MSG_WAITALL waits, but returns what is queued on a signal,
        // the receive deadline or EOF; an empty peek then reports EOF.
        auto* reader=new Process{};reader->refCount=1;reader->pid=191;
        int deadlineResult=0,signalResult=0,emptySignal=0;
        std::thread waiting([&]{
            currentProcess=reader;
            s.rcvTimeoutMs=500; // SO_RCVTIMEO: the only receive deadline
            deadlineResult=SockRecvFlags(i,out.data(),100,SOCK_RECV_PEEK|SOCK_RECV_WAITALL);
            s.rcvTimeoutMs=0;
            __atomic_store_n(&reader->sigPending,1,__ATOMIC_RELEASE);
            signalResult=SockRecvFlags(i,out.data(),100,SOCK_RECV_PEEK|SOCK_RECV_WAITALL);
            uint8_t sink[8];SockRecv(i,sink,sizeof(sink),true);
            emptySignal=SockRecvFlags(i,out.data(),100,SOCK_RECV_PEEK|SOCK_RECV_WAITALL);
            __atomic_store_n(&reader->sigPending,0,__ATOMIC_RELEASE);
            currentProcess=nullptr;
        });
        waiting.join();
        assert(deadlineResult==2 && signalResult==2 && out[0]==5 && out[1]==6 && emptySignal==-4);
        TcpEnqueueData(s,more,sizeof(more));s.tcpRcvNxt+=sizeof(more);s.tcpFinRecv=true;
        assert(SockRecvFlags(i,out.data(),100,SOCK_RECV_PEEK|SOCK_RECV_WAITALL)==6);
        assert(SockRecv(i,out.data(),100,true)==6 && SockRecvFlags(i,out.data(),100,SOCK_RECV_PEEK)==0);
        delete reader;
    }
    SockClose(i);
    // A blocking TCP receive has no built-in deadline: idle connections wait
    // past the old 30 s ETIMEDOUT. SO_RCVTIMEO ends the wait with EAGAIN,
    // a signal with EINTR, and SHUT_RD (from another thread) with EOF.
    i=create();setupTcp(i);
    {
        auto& s=g_sockets[i];
        auto* reader=new Process{};reader->refCount=1;reader->pid=193;
        std::atomic<int> timed{0},interrupted{0};std::atomic<uint64_t> waited{0};
        std::thread t([&]{
            currentProcess=reader;uint8_t b[4];
            assert(SockSetReceiveTimeout(i,60000)==0);
            const uint64_t start=ticks.load();
            timed=SockRecv(i,b,sizeof(b));waited=ticks.load()-start;
            assert(SockSetReceiveTimeout(i,0)==0);
            __atomic_store_n(&reader->sigPending,1,__ATOMIC_RELEASE);
            interrupted=SockRecv(i,b,sizeof(b));
            __atomic_store_n(&reader->sigPending,0,__ATOMIC_RELEASE);
            currentProcess=nullptr;
        });
        t.join();
        assert(timed==-11 && waited>=60000 && interrupted==-4);
        uint32_t ms=1;assert(SockGetReceiveTimeout(i,&ms)==0 && ms==0);
        std::atomic<int> shut{1};
        std::thread blocked([&]{currentProcess=reader;uint8_t b[4];shut=SockRecv(i,b,sizeof(b));currentProcess=nullptr;});
        while(!s.pollWaiter)std::this_thread::yield();
        assert(SockShutdown(i,0)==0 && s.rxShutdown && SockPollReady(i,true,false));
        blocked.join();
        assert(shut.load()==0);
        delete reader;
    }
    SockClose(i);
    // A blocked TCP receive ends when its group is being terminated (SIGKILL,
    // exit_group) even with every signal masked and no data: the deferred
    // termination (terminalPending) must not be lost in the wait loop.
    i=create();setupTcp(i);
    {
        auto* reader=new Process{};reader->refCount=1;reader->pid=195;reader->sigMask=~0ULL;
        std::atomic<int> killed{1};
        std::thread blocked([&]{currentProcess=reader;uint8_t b[4];killed=SockRecv(i,b,sizeof(b));currentProcess=nullptr;});
        while(!__atomic_load_n(&g_sockets[i].pollWaiter,__ATOMIC_ACQUIRE))std::this_thread::yield();
        __atomic_store_n(&reader->sigPending,1ULL<<8,__ATOMIC_RELEASE); // masked: no effect
        __atomic_store_n(&reader->terminalPending,true,__ATOMIC_RELEASE);
        blocked.join();
        assert(killed.load()==-4);
        // Already terminating: the receive does not wait at all.
        currentProcess=reader;uint8_t b[4];
        assert(SockRecvFlags(i,b,sizeof(b),SOCK_RECV_PEEK|SOCK_RECV_WAITALL)==-4);
        currentProcess=nullptr;
        delete reader;
    }
    SockClose(i);
    {
        const int u=create(SOCK_DGRAM);
        auto& s=g_sockets[u];
        bindPort(u, 5353);s.rxTail=s.rxHead=s.rxCapacity-5;
        uint8_t bytes[512]{};
        auto send=[&](uint32_t n) {
            bytes[0]=static_cast<uint8_t>(n);
            SockDeliverUdp(2,53,1,5353,bytes,sizeof(bytes));
        };
        const auto drops=g_netCounters.udpRxFull;
        for (uint32_t n=0;n<100;++n)send(n);
        assert(SockSetReceiveBuffer(u,300001)==0 && SockGetReceiveBuffer(u)==600002);
        for (uint32_t n=100;n<1000;++n)send(n);
        assert(g_netCounters.udpRxFull==drops);
        assert(SockSetReceiveBuffer(u,4096)==0);
        send(1000);
        assert(g_netCounters.udpRxFull==drops+1);
        for (uint32_t n=0;n<1000;++n) {
            assert(SockRecvFrom(u,bytes,sizeof(bytes),nullptr)==int(sizeof(bytes)));
            assert(bytes[0]==static_cast<uint8_t>(n));
        }
        assert(SockRecvFrom(u,bytes,sizeof(bytes),nullptr)==-11);
        SockClose(u);
    }
    // A datagram meeting a full device transmit ring is retried briefly and then
    // dropped as sent (Linux without IP_RECVERR). It must never surface as an
    // error: Chromium's QUIC writer closed its connection on EIO, failing every
    // in-flight YouTube request on the Dell's eight-slot USB Ethernet ring.
    {
        const int u=create(SOCK_DGRAM);
        const SockAddrIn peer{AF_INET,htons(443),Ipv4Addr(198,51,100,7),{}};
        assert(SockConnect(u,&peer)==0);
        const uint8_t datagram[1350]{};
        const auto retries=g_udpTxBusyRetries,drops=g_udpTxBusyDrops;
        udpSent=0;udpBusyRemaining=3;
        assert(SockSendTo(u,datagram,sizeof(datagram),nullptr)==0);
        assert(udpSent==4 && g_udpTxBusyRetries==retries+3 && g_udpTxBusyDrops==drops);
        // A ring that stays full: the tick is frozen here, so the attempt
        // bound ends the wait; the datagram is dropped and reported as sent.
        udpSent=0;udpBusyRemaining=1000;
        assert(SockSendTo(u,datagram,sizeof(datagram),nullptr)==0);
        assert(udpSent==UDP_TX_BUSY_RETRY_LIMIT+1 && g_udpTxBusyDrops==drops+1);
        udpBusyRemaining=0;
        // Real failures keep a datagram errno instead of a generic EIO.
        udpTransmitResult=-2;assert(SockSendTo(u,datagram,1,nullptr)==-113);
        udpTransmitResult=-1;assert(SockSendTo(u,datagram,1,nullptr)==-101);
        udpTransmitResult=0;
        assert(SockSendTo(u,datagram,1473,nullptr)==-90); // 1481-byte UDP payload: no fragmentation
        // Adding the 8-byte header to these lengths wraps 32 bits to 0 and to
        // 7: both once passed the size check and copied almost 4 GiB.
        udpSent=0;
        assert(SockSendTo(u,datagram,0xfffffff8u,nullptr)==-90);
        assert(SockSendTo(u,datagram,0xffffffffu,nullptr)==-90);
        assert(udpSent==0);
        const int unconnected=create(SOCK_DGRAM);
        assert(SockSendTo(unconnected,datagram,1,nullptr)==-89);
        SockClose(unconnected);SockClose(u);
    }
    // UDP MSG_PEEK returns the head datagram without dequeuing it, and the
    // real length is reported for MSG_TRUNC.
    {
        const int u=create(SOCK_DGRAM);bindPort(u,5354);
        const uint8_t first[]="hello world",second[]="2nd";
        SockDeliverUdp(2,53,1,5354,first,11);SockDeliverUdp(2,53,1,5354,second,3);
        uint8_t out[16]{};uint32_t full=0;SockAddrIn from{};
        for(int pass=0;pass<2;++pass){
            assert(SockRecvFrom(u,out,4,&from,true,&full)==4 && full==11 && !memcmp(out,"hell",4) && from.sin_port==htons(53));
        }
        assert(SockRecvFrom(u,out,sizeof(out),nullptr,true,&full)==11 && full==11);
        assert(SockRecvFrom(u,out,2,nullptr,false,&full)==2 && full==11);
        assert(SockRecvFrom(u,out,sizeof(out),nullptr,true,&full)==3 && full==3 && !memcmp(out,"2nd",3));
        assert(SockRecvFrom(u,out,sizeof(out),nullptr,false,&full)==3);
        assert(SockRecvFrom(u,out,sizeof(out),nullptr,true,&full)==-11);
        // Blocking receive: woken by a datagram; SO_RCVTIMEO gives EAGAIN;
        // a signal EINTR; SHUT_RD (ENOTCONN when unconnected, as on Linux) EOF.
        auto* reader=new Process{};reader->refCount=1;reader->pid=194;
        std::atomic<int> got{0},timed{0},interrupted{0},eof{1};
        std::thread t([&]{
            currentProcess=reader;
            got=SockRecvFromWait(u,out,sizeof(out),nullptr,0,&full);
            assert(SockSetReceiveTimeout(u,1000)==0);
            const uint64_t start=ticks.load();
            timed=SockRecvFromWait(u,out,sizeof(out),nullptr,0);
            assert(ticks.load()-start>=1000);
            assert(SockSetReceiveTimeout(u,0)==0);
            __atomic_store_n(&reader->sigPending,1,__ATOMIC_RELEASE);
            interrupted=SockRecvFromWait(u,out,sizeof(out),nullptr,0);
            __atomic_store_n(&reader->sigPending,0,__ATOMIC_RELEASE);
            eof=SockRecvFromWait(u,out,sizeof(out),nullptr,0);
            currentProcess=nullptr;
        });
        while(!g_sockets[u].pollWaiter)std::this_thread::yield();
        SockDeliverUdp(2,53,1,5354,second,3);
        // Wait for the fourth (indefinite) receive to register, then shut it down.
        while(interrupted.load()!=-4 || !__atomic_load_n(&g_sockets[u].pollWaiter,__ATOMIC_ACQUIRE))std::this_thread::yield();
        assert(SockShutdown(u,0)==-107);
        t.join();
        assert(got==3 && full==3 && timed==-11 && interrupted==-4 && eof==0);
        assert(SockShutdown(u,1)==-107 && SockSendTo(u,"x",1,nullptr)==-32);
        delete reader;
        SockClose(u);
    }
    // The same for a blocked UDP receive (the BG3 zombie: SIGKILL left a
    // thread in recvfrom forever because only sigPending was checked).
    {
        const int u=create(SOCK_DGRAM);bindPort(u,5355);
        auto* reader=new Process{};reader->refCount=1;reader->pid=196;reader->sigMask=~0ULL;
        std::atomic<int> killed{1};
        std::thread blocked([&]{currentProcess=reader;uint8_t b[16];killed=SockRecvFromWait(u,b,sizeof(b),nullptr,0);currentProcess=nullptr;});
        while(!__atomic_load_n(&g_sockets[u].pollWaiter,__ATOMIC_ACQUIRE))std::this_thread::yield();
        __atomic_store_n(&reader->terminalPending,true,__ATOMIC_RELEASE);
        blocked.join();
        assert(killed.load()==-4);
        currentProcess=reader;uint8_t b[16];
        assert(SockRecvFromWait(u,b,sizeof(b),nullptr,SOCK_RECV_PEEK)==-4);
        // Queued data still comes first (the task exits at its boundary).
        SockDeliverUdp(2,53,1,5355,"ok",2);
        assert(SockRecvFromWait(u,b,sizeof(b),nullptr,0)==2);
        currentProcess=nullptr;
        delete reader;
        SockClose(u);
    }
    // An application that stops reading costs one counter per datagram, and
    // stale half-open children cannot lock the debug listener (backlog 2).
    {
        int u=create(SOCK_DGRAM);bindPort(u, 5353);
        static uint8_t dns[512];const auto fullBefore=g_netCounters.udpRxFull;
        for(unsigned n=0;n<2000;++n)SockDeliverUdp(2,53,1,5353,dns,sizeof(dns));
        assert(g_netCounters.udpRxFull-fullBefore==2000-Socket::RX_DEFAULT/(10+sizeof(dns)));
        // Drain: every queued datagram comes back whole, then EAGAIN.
        {const unsigned queued=Socket::RX_DEFAULT/(10+sizeof(dns));uint8_t out[600];SockAddrIn from{};
         for(unsigned n=0;n<queued;++n)assert(SockRecvFrom(u,out,sizeof(out),&from)==int(sizeof(dns)) && from.sin_port==htons(53));
         assert(SockRecvFrom(u,out,sizeof(out),&from)==-11 && g_sockets[u].rxCount==0);}
        // Gen 441: delivery appends under s.lock while a reader dequeues. A
        // lost rxCount update used to misframe the ring. Stress both sides.
        {const auto corruptBefore=g_netCounters.udpRxCorrupt;std::atomic<bool> stop{false};std::atomic<unsigned> sent{0};
         std::thread producer([&]{uint8_t d[1400];for(unsigned n=0;n<40000;++n){const unsigned len=1+(n*37)%1400;
             for(unsigned i=0;i<len;++i)d[i]=uint8_t(n+i);d[0]=uint8_t(n);SockDeliverUdp(2,443,1,5353,d,len);sent=n+1;}stop=true;});
         unsigned got=0;uint8_t out[1500];SockAddrIn from{};
         for(;;){const int r=SockRecvFrom(u,out,sizeof(out),&from);
             if(r==-11){if(stop.load() && g_sockets[u].rxCount==0)break;continue;}
             assert(r>=1 && r<=1400 && from.sin_port==htons(443));
             for(int i=1;i<r;++i)assert(out[i]==uint8_t(out[0]+i)); // payload intact and framed
             ++got;}
         producer.join();
         assert(g_netCounters.udpRxCorrupt==corruptBefore && got==sent.load()-(g_netCounters.udpRxFull-fullBefore-(2000-Socket::RX_DEFAULT/(10+sizeof(dns)))));}
        // An inconsistent length resets the ring instead of spinning.
        {uint8_t one=7;SockDeliverUdp(2,53,1,5353,&one,1);auto& q=g_sockets[u];
         q.rxBuf[q.rxTail]=0xff;q.rxBuf[(q.rxTail+1)%Socket::RX_DEFAULT]=0xff; // length 0xffff+ > rxCount
         const auto corrupt=g_netCounters.udpRxCorrupt;uint8_t out[16];
         assert(SockRecvFrom(u,out,sizeof(out),nullptr)==-11 && q.rxCount==0 && g_netCounters.udpRxCorrupt==corrupt+1);}
        int l=create();listenPort(l, 1234, 2);
        auto syn=[&](uint16_t port){Ipv4Header ip{};ip.srcIp=2+(port-40000);ip.dstIp=1;TcpHeader t{};
            t.srcPort=htons(port);t.dstPort=htons(1234);t.seqNum=htonl(70);t.flags=TCP_SYN;
            t.window=htons(1000);t.dataOff=5<<4;HandleTcpChecked(&ip,&t,sizeof(t));};
        syn(40000);syn(40001);assert(g_sockets[l].acceptQueueCount==2);
        const auto fullDrops=g_netCounters.synQueueFull,evicted=g_netCounters.synRecvEvicted;
        syn(40002);assert(g_sockets[l].acceptQueueCount==2 && g_netCounters.synQueueFull==fullDrops+1);
        ticks=ticks.load()+1001;syn(40002);
        assert(g_netCounters.synRecvEvicted==evicted+1 && g_sockets[l].acceptQueueCount==2);
        assert(g_sockets[g_sockets[l].acceptQueue[0]].remotePort==htons(40001));
        assert(g_sockets[g_sockets[l].acceptQueue[1]].remotePort==htons(40002));
        SockClose(l);SockClose(u);
    }
    {
        const int initial=SockCreateOwned(AF_INET,SOCK_DGRAM,0,1,1000,1000);
        const int first=SockCreateOwned(AF_INET,SOCK_DGRAM,0,2,1000,1000,41);
        const int other=SockCreateOwned(AF_INET,SOCK_DGRAM,0,3,1000,1000,42);
        const int sockets[]={initial,first,other};
        SockAddrIn address{};address.sin_family=AF_INET;address.sin_addr=Ipv4Addr(127,0,0,1);
        address.sin_port=htons(39123);
        for(int socket:sockets) {
            assert(socket>=0&&!SockBind(socket,&address));
            SockSetNonblock(socket,true);
        }
        uint8_t packet=0x47,got=0;
        SockDeliverUdp(address.sin_addr,39124,address.sin_addr,39123,&packet,1,41);
        assert(SockRecvFrom(initial,&got,1,nullptr)==-11);
        assert(SockRecvFrom(other,&got,1,nullptr)==-11);
        assert(SockRecvFrom(first,&got,1,nullptr)==1&&got==packet);
        SockDeliverUdp(address.sin_addr,39124,address.sin_addr,39123,&packet,1);
        assert(SockRecvFrom(initial,&got,1,nullptr)==1&&got==packet);
        assert(SockRecvFrom(first,&got,1,nullptr)==-11);
        assert(NetSnapshotSocket(first).networkScope==41&&SockNetworkScope(other)==42);
        address.sin_addr=Ipv4Addr(192,0,2,1);
        assert(SockBind(first,&address)==-99);
        assert(SockConnect(first,&address)==-101);
        assert(SockSendTo(first,&packet,1,&address)==-101);
        InterfaceView interfaces[5]{};
        assert(NetInterfaceViews(interfaces,5,41)==1&&!std::strcmp(interfaces[0].name,"lo"));
        for(int socket:sockets)SockClose(socket);
    }
    {
        const SocketBindActor desktop{1000, false};
        const SocketBindActor namespaceRoot{0, false};
        const SocketBindActor root{0, true};
        for (uint16_t port = 1234; port <= 1237; ++port) {
            for (int type : {SOCK_STREAM, SOCK_DGRAM}) {
                const int service = create(type), app = create(type);
                const int isolated = SockCreateOwned(AF_INET, type, 0, 3, 1000, 1000, 56);
                auto address = localAddress(port, Ipv4Addr(127, 0, 0, 1));
                assert(SockSetReuse(app, SocketReuse::Port, true) == 0);
                assert(SockBind(isolated, &address, namespaceRoot) == 0);
                if (type == SOCK_STREAM) {
                    assert(SockBind(app, &address, desktop) == -13);
                    assert(SockBind(service, &address, root) == 0);
                    assert(SockListen(service, 4, desktop) == -13);
                    assert(SockListen(service, 4, root) == 0);
                    assert(SockListen(isolated, 4, namespaceRoot) == 0);
                    assert(SockBind(app, &address, root) == -98);
                } else {
                    assert(SockBind(service, &address, desktop) == 0);
                    assert(SockBind(app, &address, root) == -98);
                }
                for (int socket : {service, app, isolated}) SockClose(socket);
            }
        }
        const auto wildcard = localAddress(44401);
        const auto address = localAddress(44401, Ipv4Addr(127, 0, 0, 1));
        const auto secondAddress = localAddress(44401, Ipv4Addr(127, 0, 0, 2));
        int a = create(), b = create(), c = create();
        assert(SockBind(a, &address, desktop) == 0);
        assert(SockBind(a, &address, desktop) == -22);
        assert(SockBind(b, &secondAddress, desktop) == 0);
        assert(SockBind(c, &wildcard, desktop) == -98);
        for (int socket : {a, b, c}) SockClose(socket);

        a = create(); b = create(); c = create();
        assert(SockSetReuse(a, SocketReuse::Address, true) == 0);
        assert(SockSetReuse(b, SocketReuse::Address, true) == 0);
        assert(SockSetReuse(c, SocketReuse::Address, true) == 0);
        assert(SockBind(a, &wildcard, desktop) == 0);
        assert(SockBind(b, &address, desktop) == 0);
        assert(SockListen(a, 4, desktop) == 0);
        assert(SockListen(b, 4, desktop) == -98);
        assert(SockBind(c, &secondAddress, desktop) == -98);
        for (int socket : {a, b, c}) SockClose(socket);

        for (int type : {SOCK_STREAM, SOCK_DGRAM}) {
            a = create(type); b = create(type); c = create(type);
            for (int socket : {a, b, c}) {
                assert(SockGetReuse(socket, SocketReuse::Port) == 0);
                assert(SockSetReuse(socket, SocketReuse::Port, true) == 0);
                assert(SockGetReuse(socket, SocketReuse::Port) == 1);
            }
            assert(SockBind(a, &address, desktop) == 0);
            assert(SockBind(b, &address, {1001, false}) == -98);
            assert(SockBind(b, &address, desktop) == 0);
            assert(SockBind(c, &wildcard, desktop) == 0);
            if (type == SOCK_STREAM)
                for (int socket : {a, b, c}) assert(SockListen(socket, 4, desktop) == 0);
            bool selectedA = false, selectedB = false;
            for (uint16_t sourcePort = 30000; sourcePort < 30100; ++sourcePort) {
                const auto socket = SelectInboundSocket(0, type == SOCK_STREAM, address.sin_addr,
                                                        address.sin_port, 2, htons(sourcePort)).index;
                selectedA |= socket == static_cast<unsigned>(a);
                selectedB |= socket == static_cast<unsigned>(b);
                assert(socket == static_cast<unsigned>(a) || socket == static_cast<unsigned>(b));
            }
            assert(selectedA && selectedB);
            for (int socket : {a, b, c}) SockClose(socket);
        }

        a = create(); b = create();
        const auto firstPort = localAddress(FirstEphemeralPort);
        const auto ephemeral = localAddress(0);
        assert(SockBind(a, &firstPort, desktop) == 0);
        g_nextEphemeralPort = FirstEphemeralPort;
        assert(SockBind(b, &ephemeral, desktop) == 0);
        assert(ntohs(g_sockets[b].localPort) == FirstEphemeralPort + 1);
        SockClose(a); SockClose(b);

        a = create(); b = create(); c = create();
        assert(SockSetReuse(a, SocketReuse::Address, true) == 0);
        assert(SockBind(a, &address, desktop) == 0);
        SockSetNonblock(a, true);
        const auto peer = localAddress(45127, Ipv4Addr(127, 0, 0, 7));
        assert(SockConnect(a, &peer) == -115);
        // Change state independently of packet handshaking to exercise final
        // close's TIME_WAIT lifetime, then verify the public bind/connect paths.
        g_sockets[a].tcpState = TcpState::TimeWait;
        SockClose(a);
        assert(SockBind(b, &wildcard, desktop) == -98);
        assert(SockSetReuse(c, SocketReuse::Address, true) == 0);
        assert(SockBind(c, &address, desktop) == 0);
        assert(SockConnect(c, &peer) == -99);
        ticks += TcpTimeWaitMs;
        assert(SockBind(b, &wildcard, desktop) == -98); // c still holds the port
        SockClose(c);
        assert(SockBind(b, &wildcard, desktop) == 0);
        SockClose(b);

        a = create(); b = create();
        std::atomic<bool> go{false};
        int first = 0, second = 0;
        std::thread one([&] { while (!go.load()) std::this_thread::yield();
                              first = SockBind(a, &wildcard, desktop); });
        std::thread two([&] { while (!go.load()) std::this_thread::yield();
                              second = SockBind(b, &address, desktop); });
        go = true;
        one.join(); two.join();
        assert((first == 0 && second == -98) || (first == -98 && second == 0));
        SockClose(a); SockClose(b);
    }
    {
        // The first route on a shared subnet would choose interface A.
        // Addresses assigned to either interface must still use local input.
        NetIf first{}, second{};
        first.ipAddr = Ipv4Addr(192, 0, 2, 1);
        second.ipAddr = Ipv4Addr(192, 0, 2, 2);
        first.netmask = second.netmask = Ipv4Addr(255, 255, 255, 0);
        assert(!g_netIf && !g_netIfCount);
        g_netIf = g_netIfs[0] = &first;
        g_netIfs[1] = &second;
        g_netIfCount = 2;
        assert(NetIfForDst(second.ipAddr) == &first && NetFindOwnInterface(second.ipAddr) == &second);

        const SocketBindActor desktop{1000, false};
        const int socket = create(SOCK_DGRAM);
        const auto custom = localAddress(44910, Ipv4Addr(192, 0, 2, 100));
        const auto broadcast = localAddress(44910, Ipv4Addr(192, 0, 2, 255));
        const auto ours = localAddress(44910, second.ipAddr);
        assert(SockBind(socket, &custom, desktop) == -99);
        assert(SockBind(socket, &broadcast, desktop) == -99);
        assert(SockBind(socket, &ours, desktop) == 0);
        SockSetNonblock(socket, true);

        uint8_t packet[sizeof(UdpHeader) + 1]{};
        auto& udp = *reinterpret_cast<UdpHeader*>(packet);
        udp.length = htons(sizeof(packet));
        udp.srcPort = htons(42000);
        udp.dstPort = ours.sin_port;
        packet[sizeof(UdpHeader)] = 0xa5;
        assert(NetSendIpv4From(0, second.ipAddr, IP_PROTO_UDP, packet, sizeof(packet)) == 0);
        uint8_t byte = 0;
        SockAddrIn source{};
        assert(SockRecvFrom(socket, &byte, sizeof(byte), &source) == 1 && byte == 0xa5);
        assert(source.sin_addr == second.ipAddr && source.sin_port == udp.srcPort);

        uint8_t wire[sizeof(EthHeader) + sizeof(Ipv4Header) + sizeof(packet)]{};
        auto& ip = *reinterpret_cast<Ipv4Header*>(wire + sizeof(EthHeader));
        ip.verIhl = 0x45;
        ip.totalLen = htons(sizeof(Ipv4Header) + sizeof(packet));
        ip.protocol = IP_PROTO_UDP;
        ip.dstIp = second.ipAddr;
        memcpy(wire + sizeof(EthHeader) + sizeof(Ipv4Header), packet, sizeof(packet));
        for (uint32_t badSource : {0u, 0xffffffffu, broadcast.sin_addr, first.ipAddr, second.ipAddr,
                                   Ipv4Addr(224, 0, 0, 1), Ipv4Addr(127, 0, 0, 1)}) {
            ip.srcIp = badSource;
            HandleIpv4(wire, sizeof(wire), false, 0);
            assert(SockRecvFrom(socket, &byte, sizeof(byte), nullptr) == -11);
        }
        ip.srcIp = custom.sin_addr;
        HandleIpv4(wire, sizeof(wire), false, 0);
        assert(SockRecvFrom(socket, &byte, sizeof(byte), &source) == 1 && source.sin_addr == custom.sin_addr);

        // An echo request to the second address is answered from that
        // address, so the reply leaves via the interface that owns it.
        struct EchoWire { EthHeader eth; Ipv4Header ip; IcmpHeader icmp; uint8_t data[4]; } echo{};
        echo.eth.etherType = htons(ETH_TYPE_IPV4);
        echo.ip.verIhl = 0x45;
        echo.ip.totalLen = htons(sizeof(EchoWire) - sizeof(EthHeader));
        echo.ip.protocol = IP_PROTO_ICMP;
        echo.ip.srcIp = custom.sin_addr;
        echo.icmp.type = ICMP_ECHO_REQUEST;
        for (uint32_t target : {second.ipAddr, first.ipAddr}) {
            echo.ip.dstIp = target;
            icmpSent = 0; icmpSource = 0; icmpType = 0xff;
            HandleIpv4(reinterpret_cast<const uint8_t*>(&echo), sizeof(echo), false, 0);
            assert(icmpSent == 1 && icmpType == ICMP_ECHO_REPLY);
            assert(icmpSource == target && icmpDestination == custom.sin_addr);
            assert(NetIfForSourceDst(icmpSource, custom.sin_addr) == NetFindOwnInterface(target));
        }
        echo.ip.dstIp = broadcast.sin_addr;
        icmpSent = 0;
        HandleIpv4(reinterpret_cast<const uint8_t*>(&echo), sizeof(echo), false, 0);
        assert(icmpSent == 1 && icmpSource == 0); // unbound: normal source selection
        SockClose(socket);
        g_netIf = g_netIfs[0] = g_netIfs[1] = nullptr;
        g_netIfCount = 0;
    }
    {
        // A pre-address DHCP response is a destination exception only on
        // the physical primary NIC; normal IPv4 source checks still apply.
        NetIf primary{}, secondary{};
        primary.transmit = captureFrame;
        primary.mac = {{0x52, 0x54, 0, 0x12, 0x34, 0x56}};
        secondary.ipAddr = Ipv4Addr(192, 0, 2, 2);
        secondary.netmask = Ipv4Addr(255, 255, 255, 0);
        assert(!g_netIf && !g_netIfCount);
        g_netIf = g_netIfs[0] = &primary;
        g_netIfs[1] = &secondary;
        g_netIfCount = 2;

        struct Wire {
            EthHeader eth;
            Ipv4Header ip;
            UdpHeader udp;
            DhcpPacket dhcp;
        };
        static_assert(sizeof(Wire) == sizeof(EthHeader) + sizeof(Ipv4Header) + sizeof(UdpHeader) + sizeof(DhcpPacket));
        const uint32_t server = Ipv4Addr(192, 0, 2, 1);
        const uint32_t lease = Ipv4Addr(192, 0, 2, 20);
        Wire offer{};
        offer.eth.etherType = htons(ETH_TYPE_IPV4);
        offer.eth.dst = primary.mac;
        offer.ip.verIhl = 0x45;
        offer.ip.totalLen = htons(sizeof(Wire) - sizeof(EthHeader));
        offer.ip.protocol = IP_PROTO_UDP;
        offer.ip.srcIp = server;
        offer.ip.dstIp = lease;
        offer.udp.srcPort = htons(DHCP_SERVER_PORT);
        offer.udp.dstPort = htons(DHCP_CLIENT_PORT);
        offer.udp.length = htons(sizeof(UdpHeader) + sizeof(DhcpPacket));
        offer.dhcp.op = 2;
        offer.dhcp.htype = 1;
        offer.dhcp.hlen = sizeof(primary.mac.b);
        offer.dhcp.xid = DHCP_XID_BASE; // interface index 0 (primary)
        offer.dhcp.yiaddr = lease;
        offer.dhcp.magic = DHCP_MAGIC;
        memcpy(offer.dhcp.chaddr, primary.mac.b, sizeof(primary.mac.b));
        const uint8_t options[] = {53,1,DHCP_OFFER,54,4,192,0,2,1,1,4,255,255,255,0,255};
        memcpy(offer.dhcp.options, options, sizeof(options));
        frameTransmitCalls = 0;
        g_dhcp[0].state = 1;
        g_dhcp[0].done = false;
        auto ignored = [&](NetIf& nic, const Wire& packet) {
            NetReceive(&nic, &packet, sizeof(packet));
            assert(g_dhcp[0].state == 1 && !g_dhcp[0].done && !primary.ipAddr && frameTransmitCalls == 0);
        };
        ignored(secondary, offer);
        auto bad = offer;
        bad.ip.dstIp = Ipv4Addr(192, 0, 2, 21);
        ignored(primary, bad);
        bad = offer;
        bad.udp.srcPort = htons(69);
        ignored(primary, bad);
        bad = offer;
        bad.udp.length = htons(sizeof(UdpHeader) + DHCP_FIXED_BYTES - 1);
        ignored(primary, bad);
        bad = offer;
        bad.dhcp.xid ^= 1;
        ignored(primary, bad);
        bad = offer;
        bad.dhcp.chaddr[0] ^= 1;
        ignored(primary, bad);
        bad = offer;
        bad.ip.flagsFrag = htons(0x2000);
        ignored(primary, bad);
        for (const auto invalid : {0u, 0xffffffffu, secondary.ipAddr, Ipv4Addr(192, 0, 2, 255),
                                  Ipv4Addr(224, 0, 0, 1), Ipv4Addr(127, 0, 0, 1)}) {
            bad = offer;
            bad.ip.srcIp = invalid;
            ignored(primary, bad);
        }
        HandleIpv4(reinterpret_cast<const uint8_t*>(&offer), sizeof(offer), true, 0);
        assert(g_dhcp[0].state == 1 && frameTransmitCalls == 0);

        for (const auto destination : {lease, 0xffffffffu}) {
            primary.ipAddr = 0;
            g_dhcp[0].state = 1;
            g_dhcp[0].done = false;
            frameTransmitCalls = 0;
            auto packet = offer;
            packet.ip.dstIp = destination;
            NetReceive(&primary, &packet, sizeof(packet));
            assert(g_dhcp[0].state == 2 && !g_dhcp[0].done && !primary.ipAddr && frameTransmitCalls == 1);
            packet.dhcp.options[2] = DHCP_ACK;
            NetReceive(&primary, &packet, sizeof(packet));
            assert(g_dhcp[0].state == 3 && g_dhcp[0].done && primary.ipAddr == lease);
            assert(primary.netmask == Ipv4Addr(255, 255, 255, 0));
            NetReceive(&primary, &offer, sizeof(offer));
            assert(g_dhcp[0].state == 3 && frameTransmitCalls == 1);
        }

        {   // A second interface runs its own client, keyed by xid base+1.
            const uint32_t savedIp = secondary.ipAddr;
            const MacAddr savedMac = secondary.mac;
            secondary.mac = {{0x52, 0x54, 0, 0x12, 0x34, 0x57}};
            secondary.transmit = captureFrame;
            secondary.ipAddr = 0;
            g_dhcp[1].state = 1; g_dhcp[1].done = false; frameTransmitCalls = 0;
            auto packet = offer;
            packet.eth.dst = secondary.mac;
            packet.ip.dstIp = 0xffffffffu;
            packet.dhcp.xid = DHCP_XID_BASE + 1;
            memcpy(packet.dhcp.chaddr, secondary.mac.b, sizeof(secondary.mac.b));
            auto wrong = packet; // primary's MAC under the secondary's xid is ignored
            memcpy(wrong.dhcp.chaddr, primary.mac.b, sizeof(primary.mac.b));
            NetReceive(&secondary, &wrong, sizeof(wrong));
            assert(g_dhcp[1].state == 1 && frameTransmitCalls == 0);
            NetReceive(&secondary, &packet, sizeof(packet));
            assert(g_dhcp[1].state == 2 && frameTransmitCalls == 1 && g_dhcp[0].state == 3);
            packet.dhcp.options[2] = DHCP_ACK;
            NetReceive(&secondary, &packet, sizeof(packet));
            assert(g_dhcp[1].state == 3 && g_dhcp[1].done && secondary.ipAddr == lease && primary.ipAddr == lease);
            secondary.ipAddr = savedIp; secondary.mac = savedMac; secondary.transmit = nullptr;
            g_dhcp[1].state = 0; g_dhcp[1].done = false;
        }

        primary.ipAddr = 0;
        g_dhcp[0].state = 0;
        g_dhcp[0].done = false;
        frameTransmitCalls = 0;
        NetReceive(&primary, &offer, sizeof(offer));
        assert(g_dhcp[0].state == 0 && !g_dhcp[0].done && frameTransmitCalls == 0);
        g_netIf = g_netIfs[0] = g_netIfs[1] = nullptr;
        g_netIfCount = 0;
    }
    {
        const int listener = create();
        listenPort(listener, 1234, 3);
        auto syn = [&](uint16_t sourcePort, bool local, uint8_t wirePeer=70) {
            Ipv4Header ip{};
            ip.dstIp = Ipv4Addr(127, 0, 0, 1);
            ip.srcIp = local ? Ipv4Addr(127, 0, 0, 2) : Ipv4Addr(192, 0, 2, wirePeer);
            TcpHeader packet{};
            packet.srcPort = htons(sourcePort);
            packet.dstPort = htons(1234);
            packet.seqNum = htonl(70);
            packet.flags = TCP_SYN;
            packet.dataOff = 5 << 4;
            packet.window = htons(1000);
            HandleTcpChecked(&ip, &packet, sizeof(packet), 0, local);
        };
        syn(44001, true);
        assert(g_sockets[listener].acceptQueueCount == 1);
        const int local = g_sockets[listener].acceptQueue[0];
        deliverControl(local, 71, g_sockets[local].tcpSndNxt, TCP_ACK, 1000);
        assert(TcpCanAccept(g_sockets[local]));
        syn(44002, true);
        assert(g_sockets[listener].acceptQueueCount == 1);
        syn(44003, false);
        assert(g_sockets[listener].acceptQueueCount == 2);
        const int remote = g_sockets[listener].acceptQueue[1];
        deliverControl(remote, 71, g_sockets[remote].tcpSndNxt, TCP_ACK, 1000);
        bool localIngress = true;
        assert(SockAccept(listener, nullptr, &localIngress) == remote && !localIngress);
        assert(SockAccept(listener, nullptr, &localIngress) == local && localIngress);
        SockClose(remote);
        SockClose(local);

        // A queued incomplete connection must leave room for two legitimate
        // requests from that address, even before the pending entry expires.
        syn(44011, false);
        const int incomplete = g_sockets[listener].acceptQueue[0];
        assert(!TcpCanAccept(g_sockets[incomplete]));
        syn(44012, false);
        assert(g_sockets[listener].acceptQueueCount == 2);
        const int first = g_sockets[listener].acceptQueue[1];
        deliverControl(first, 71, g_sockets[first].tcpSndNxt, TCP_ACK, 1000);
        syn(44013, false);
        assert(g_sockets[listener].acceptQueueCount == 3);
        const int second = g_sockets[listener].acceptQueue[2];
        deliverControl(second, 71, g_sockets[second].tcpSndNxt, TCP_ACK, 1000);
        assert(SockAccept(listener, nullptr, &localIngress) == first && !localIngress);
        assert(SockAccept(listener, nullptr, &localIngress) == second && !localIngress);
        assert(g_sockets[listener].acceptQueueCount == 1);
        assert(g_sockets[listener].acceptQueue[0] == incomplete);
        SockClose(first);
        SockClose(second);
        SockClose(listener);

        // Once two completed requests are waiting, a distinct remote peer
        // can use the remaining slot. The ordinary listener's stale eviction
        // is exercised separately below.
        const int nextListener = create();
        listenPort(nextListener, 1234, 3);
        auto& queue = g_sockets[nextListener];
        syn(44014, false);
        const int pending = queue.acceptQueue[0];
        deliverControl(pending, 71, g_sockets[pending].tcpSndNxt, TCP_ACK, 1000);
        syn(44015, false);
        const int another = queue.acceptQueue[1];
        deliverControl(another, 71, g_sockets[another].tcpSndNxt, TCP_ACK, 1000);
        assert(queue.acceptQueueCount == 2);
        syn(44016, false);
        assert(queue.acceptQueueCount == 2);
        syn(44017, true);
        assert(queue.acceptQueueCount == 2);
        syn(44018, false, 71);
        assert(queue.acceptQueueCount == 3);
        SockClose(nextListener);

        const int singleSlot = create();
        listenPort(singleSlot, 1234, 1);
        syn(44019, true);
        assert(g_sockets[singleSlot].acceptQueueCount == 0);
        syn(44020, false);
        assert(g_sockets[singleSlot].acceptQueueCount == 1);
        SockClose(singleSlot);
    }
    {
        // A stalled peer gets neither the global asynchronous send path nor
        // the ordinary 30-second send and 500-ms close budgets.
        auto* sender = new Process{};
        sender->pid = 41;
        sender->refCount = 1;
        currentProcess = sender;
        int local = create();
        setupTcp(local);
        g_sockets[local].localIp = Ipv4Addr(127, 0, 0, 1);
        g_sockets[local].remoteIp = Ipv4Addr(127, 0, 0, 2);
        const uint64_t deadline = ticks + 17;
        DebugChannelSetReplySock(local, deadline);
        assert(DebugReplySocket() == local);
        assert(DebugSendAll(local, "byte", 4) == -110 && ticks == deadline);
        DebugChannelClearReplySock();
        assert(!g_debugReplyDeadlines[local] && !DebugReplyOverride());
        SockUnrefUntil(local, deadline);
        assert(!published(local) && ticks == deadline);

        local = create();
        setupTcp(local);
        g_sockets[local].localIp = Ipv4Addr(127, 0, 0, 1);
        g_sockets[local].remoteIp = Ipv4Addr(127, 0, 0, 2);
        const uint64_t closeBy = ticks + 11;
        SockUnrefUntil(local, closeBy);
        assert(!published(local) && ticks == closeBy);
        currentProcess = nullptr;
        delete sender;
    }
    {
        NetIf primary{}, receiving{};
        primary.ipAddr = Ipv4Addr(192, 0, 2, 2);
        receiving.ipAddr = Ipv4Addr(198, 51, 100, 2);
        primary.netmask = receiving.netmask = Ipv4Addr(255, 255, 255, 0);
        primary.transmit = receiving.transmit = captureFrame;
        receiving.tryTransmit = tryCaptureFrame;
        const uint32_t peer = Ipv4Addr(198, 51, 100, 3);
        const MacAddr peerMac{{8, 9, 10, 11, 12, 13}};
        g_netIf = g_netIfs[0] = &primary;
        g_netIfs[1] = &receiving;
        g_netIfCount = 2;

        auto* sender = new Process{};
        sender->refCount = 1;
        currentProcess = sender;
        enum class SendCase { ResolvedAfterBusy, ResolveThenSend, ArpTimeout, AckTimeout, ZeroWindow, MissingCallback };
        for (auto scenario : {SendCase::ResolvedAfterBusy, SendCase::ResolveThenSend, SendCase::ArpTimeout,
                              SendCase::AckTimeout, SendCase::ZeroWindow, SendCase::MissingCallback}) {
            const int socket = create();
            setupTcp(socket);
            auto& stream = g_sockets[socket];
            stream.localIp = receiving.ipAddr;
            stream.remoteIp = peer;
            stream.tcpSndWnd = scenario == SendCase::ZeroWindow ? 0 : 65535;
            ticks = 100;
            g_arpTable.Flush();
            if (scenario != SendCase::ResolveThenSend && scenario != SendCase::ArpTimeout)
                ArpCacheInsert(peer, peerMac);
            const bool shouldSend = scenario == SendCase::ResolvedAfterBusy || scenario == SendCase::ResolveThenSend;
            injectTcpAck = shouldSend;
            acknowledgeDataCount = shouldSend ? 1 : 0;
            injectReplyDuringTransmit = scenario == SendCase::ResolveThenSend;
            tryTransmitBusy = scenario == SendCase::ResolvedAfterBusy ? 1 : 0;
            tryTransmitCalls = frameTransmitCalls = 0;
            if (scenario == SendCase::MissingCallback) receiving.tryTransmit = nullptr;

            const char banner[] = "test";
            const uint64_t deadline = ticks + 41;
            const int result = SockSendBefore(socket, banner, sizeof(banner), deadline);
            if (shouldSend) {
                assert(result == sizeof(banner) && ticks < deadline && tryTransmitCalls == 2);
                assert(frameTransmitCalls == (scenario == SendCase::ResolveThenSend ? 2u : 1u));
                assert(stream.tcpSndUna == stream.tcpSndNxt);
                const auto* ethernet = reinterpret_cast<const EthHeader*>(capturedFrame);
                const auto* packet = reinterpret_cast<const Ipv4Header*>(capturedFrame + sizeof(EthHeader));
                assert(!memcmp(ethernet->dst.b, peerMac.b, sizeof(peerMac.b)));
                assert(packet->srcIp == receiving.ipAddr && packet->dstIp == peer);
            } else if (scenario == SendCase::MissingCallback) {
                assert(result == -95 && !frameTransmitCalls && !tryTransmitCalls && ticks < deadline);
            } else {
                assert(result == -110 && ticks == deadline);
                const unsigned expected = scenario == SendCase::ZeroWindow ? 0 : 1;
                assert(tryTransmitCalls == expected && frameTransmitCalls == expected);
                if (scenario == SendCase::ZeroWindow)
                    assert(stream.tcpSndNxt == 10 && stream.tcpState == TcpState::Established);
                else
                    assert(stream.tcpState == TcpState::Closed);
            }
            assert(g_arpTable.QueuedFrames() == 0);
            SockUnrefUntil(socket, ticks);
        }
        injectTcpAck = false;
        receiving.tryTransmit = tryCaptureFrame;
        for (bool beforeDeadline : {true, false}) {
            const int socket = create();
            setupTcp(socket);
            auto& stream = g_sockets[socket];
            stream.localIp = receiving.ipAddr;
            stream.remoteIp = peer;
            g_arpTable.Flush();
            ArpCacheInsert(peer, peerMac);
            tryTransmitCalls = frameTransmitCalls = 0;
            const uint64_t closeBy = ticks + (beforeDeadline ? 11 : 0);
            SockUnrefBefore(socket, closeBy);
            assert(!published(socket) && ticks == closeBy);
            assert(tryTransmitCalls == (beforeDeadline ? 1u : 0u));
            if (beforeDeadline) {
                const auto* tcp = reinterpret_cast<const TcpHeader*>(
                    capturedFrame + sizeof(EthHeader) + sizeof(Ipv4Header));
                assert(frameTransmitCalls == 1 && tcp->flags == (TCP_FIN | TCP_ACK));
            }
        }
        g_arpTable.Flush();
        currentProcess = nullptr;
        delete sender;
        g_netIf = g_netIfs[0] = g_netIfs[1] = nullptr;
        g_netIfCount = 0;
    }
    assert(allocations == frees && g_socketRxBytes == 0);
    std::puts("socket lifetime: PASS");
}
