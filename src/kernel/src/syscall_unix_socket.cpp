// syscall_unix_socket.cpp -- AF_UNIX socket objects: registry, queues, stream I/O and readiness.
//
// Split from syscall.cpp.
// Adapted from Enkel OS (IanNorris/Enkel, MIT license).

#include "tsc_clock.h"
#include "user_copy.h"
#include "syscall_internal.h"
#include "syscall_pipe.h"
#include "syscall_unix_socket.h"
#include "syscall_socket.h"
#include "unix_stream_queue.h"

namespace brook {

// ---------------------------------------------------------------------------
// AF_UNIX path sockets — structs and helpers defined here so
// sys_read/sys_write/sys_close can use them
// ---------------------------------------------------------------------------

static constexpr int UNIX_MAX_SERVERS   = 32;

void UnixFdSnapRelease(const UnixFdSnap* snap);

UnixSenderCredentials UnixCaptureCredentials(Process* process, uint32_t uid, uint32_t gid)
{
    const auto identity = ProcessPidGroupIdentity(process);
    return {{static_cast<int32_t>(identity.global), uid, gid}, identity, UnixCurrentIncarnation(process)};
}

UnixSenderCredentials UnixCurrentCredentials(Process* process)
{
    return UnixCaptureCredentials(process, process->euid, process->egid);
}
uint64_t UnixCurrentIncarnation(Process* process)
{
    return process->isThread?process->leaderIncarnation:process->incarnation;
}

static inline int UnixFdQueueCount(const UnixFdQueue* q)
{
    return (q->head - q->tail + UNIX_FD_QUEUE_CAP) % UNIX_FD_QUEUE_CAP;
}
[[maybe_unused]] static inline bool UnixFdQueueFull(const UnixFdQueue* q)
{
    return UnixFdQueueCount(q) >= UNIX_FD_QUEUE_CAP - 1;
}

SpinLock g_unixRegistryLock;
// Explicitly armed with "unixlife on" after workload gates. No UART traffic.
extern "C" { UnixLifeCore g_unixLifeTrace{}; }
static IrqSpinLock g_unixLifeLock;
void UnixLifeControl(bool enabled)
{
    uint64_t flags = IrqSpinLockAcquire(&g_unixLifeLock);
    // Re-arm clears bounded state; readers should extract only while stopped.
    if (enabled) memset(&g_unixLifeTrace, 0, sizeof(g_unixLifeTrace));
    __atomic_store_n(&g_unixLifeTrace.enabled, enabled ? 1u : 0u, __ATOMIC_RELEASE);
    IrqSpinLockRelease(&g_unixLifeLock, flags);
}
void UnixLife(UnixLifeEvent event, void* handle, uint32_t previous,
              uint32_t next, int fd, uint64_t caller, uint64_t size)
{
    if (!__atomic_load_n(&g_unixLifeTrace.enabled, __ATOMIC_RELAXED)) return;
    Process* current = ProcessCurrent();
    UnixLifeRecord record{0, reinterpret_cast<uint64_t>(handle), caller, 0, size,
        previous, next, current ? current->pid : uint16_t{0},
        current ? (current->tgid ? current->tgid : current->pid) : uint16_t{0},
        fd, event, 0};
    uint64_t flags = IrqSpinLockAcquire(&g_unixLifeLock);
    if (g_unixLifeTrace.enabled) {
        if (event == UnixLifeEvent::Allocate) g_unixLifeTrace.Watch(record);
        else g_unixLifeTrace.Event(record);
    }
    IrqSpinLockRelease(&g_unixLifeLock, flags);
}
void UnixLifeHeap(void* address, uint64_t size, UnixLifeEvent event, uint64_t caller)
{
    if (!__atomic_load_n(&g_unixLifeTrace.enabled, __ATOMIC_RELAXED)) return;
    Process* current = ProcessCurrent();
    UnixLifeRecord record{0, 0, caller, reinterpret_cast<uint64_t>(address), size,
        0, 0, current ? current->pid : uint16_t{0},
        current ? (current->tgid ? current->tgid : current->pid) : uint16_t{0},
        -1, event, 0};
    uint64_t flags = IrqSpinLockAcquire(&g_unixLifeLock);
    if (g_unixLifeTrace.enabled) g_unixLifeTrace.Heap(record, event == UnixLifeEvent::HeapFree || event == UnixLifeEvent::HeapWriteFree);
    IrqSpinLockRelease(&g_unixLifeLock, flags);
}

void UnixLifeClaim(int fd, const FdClaimResult& claim)
{
    if (claim.type == FdType::UnixSocket)
        UNIX_LIFE(Claim, claim.handle, 0, 0, fd);
}

void UnixLifePublished(int fd, const FdEntry& entry)
{
    if (entry.type == FdType::UnixSocket)
        UNIX_LIFE(Publish, entry.handle, 0, 0, fd);
}

static UnixSocketData* g_unixServers[UNIX_MAX_SERVERS];
// Name operations can perform filesystem I/O. Serialize them with a sleeping
// lock; never retain the registry spinlock across lookup or inode creation.
KMutex g_unixNameLock;

static bool UnixAbstractMatch(const UnixSocketData* candidate, const uint8_t* address, uint32_t length)
{
    return !candidate->boundNode && candidate->localAddressLength == length &&
           UnixAddressIsAbstract(candidate->localAddress, candidate->localAddressLength) &&
           memcmp(candidate->localAddress, address, length) == 0;
}

UnixSocketData* UnixFindServer(const char* path, const VnodeStat* node,
                               const uint8_t* abstractAddress, uint32_t abstractLength,uint64_t scope)
{
    SpinLockAcquire(&g_unixRegistryLock);
    UnixSocketData* found = nullptr;
    for (int i = 0; i < UNIX_MAX_SERVERS; i++) {
        auto* candidate = g_unixServers[i];
        if (!candidate || candidate->state != UnixSocketData::State::Listening) continue;
        // An empty path names nothing; it must not match an unnamed listener.
        const bool match = node ? candidate->boundNode &&
            candidate->boundDev == node->dev && candidate->boundIno == node->ino :
            abstractAddress ? candidate->networkScope==scope && UnixAbstractMatch(candidate, abstractAddress, abstractLength) :
            path && path[0] && !candidate->boundNode && candidate->networkScope==scope && strcmp(candidate->path, path) == 0;
        if (match) {
            uint32_t previous = __atomic_fetch_add(&candidate->refCount, 1, __ATOMIC_RELAXED);
            UNIX_LIFE(RegistryPin, candidate, previous, previous + 1, -1);
            found = candidate;
            break;
        }
    }
    SpinLockRelease(&g_unixRegistryLock);

    return found;
}

bool UnixAbstractNameInUse(const uint8_t* address, uint32_t length, const UnixSocketData* except)
{
    if (!UnixAddressIsAbstract(address, length)) return false;
    SpinLockAcquire(&g_unixRegistryLock);
    bool used = false;
    for (int i = 0; i < UNIX_MAX_SERVERS && !used; i++) {
        auto* candidate = g_unixServers[i];
        used = candidate && candidate != except && candidate->networkScope==(except ? except->networkScope : 0) &&
               candidate->state == UnixSocketData::State::Listening &&
               UnixAbstractMatch(candidate, address, length);
    }
    SpinLockRelease(&g_unixRegistryLock);
    return used;
}

bool UnixRegisterServer(UnixSocketData* usd)
{
    SpinLockAcquire(&g_unixRegistryLock);
    int available = -1;
    for (int i = 0; i < UNIX_MAX_SERVERS; i++) {
        if (g_unixServers[i] == usd) { SpinLockRelease(&g_unixRegistryLock); return true; }
        if (!g_unixServers[i]) available = i;
    }
    if (available >= 0) g_unixServers[available] = usd;
    SpinLockRelease(&g_unixRegistryLock);
    return available >= 0;
}

void UnixSocketHandleRef(void* handle)
{
    if (!handle) return;
    auto* usd = static_cast<UnixSocketData*>(handle);
    uint32_t previous = __atomic_fetch_add(&usd->refCount, 1, __ATOMIC_RELEASE);
    UNIX_LIFE(Retain, usd, previous, previous + 1, -1);
}

static void UnixFdQueueUnref(UnixFdQueue* q)
{
    if (!q) return;
    uint32_t prev = __atomic_fetch_sub(&q->refCount, 1, __ATOMIC_ACQ_REL);
    if (prev > 1) return;
    while (q->head != q->tail) {
        UnixFdSnap& m = q->msgs[q->tail];
        q->tail = (q->tail + 1) % UNIX_FD_QUEUE_CAP;
        UnixFdSnapRelease(&m);
    }
    kfree(q);
}

// The receiver owns delivery, even while the sender still references the
// queue. Stop new writes and detach all queued capabilities under the stream
// lock; releasing them can recursively close sockets, so do that unlocked.
static void UnixDiscardIncoming(PipeBuffer* pipe, UnixFdQueue* queue)
{
    if (!pipe || !queue) return;
    UnixFdSnap discarded[UNIX_FD_QUEUE_CAP];
    int count = 0;
    SpinLockAcquire(&pipe->lock);
    pipe->unixReadShutdown = true;
    while (queue->tail != queue->head) {
        discarded[count++] = queue->msgs[queue->tail];
        queue->tail = (queue->tail + 1) % UNIX_FD_QUEUE_CAP;
    }
    // Queued bytes can never be read now; return their memory and budget.
    PipeChunk* chunks = pipe->chunked ? UnixQueueDiscard(pipe) : nullptr;
    SpinLockRelease(&pipe->lock);
    UnixQueueFree(chunks);
    for (int i = 0; i < count; ++i) UnixFdSnapRelease(&discarded[i]);
}

static void UnixPendingRelease(const UnixPendingConn& pending)
{
    UnixDiscardIncoming(pending.serverRx, pending.serverRxFds);
    PipeReleaseEnd(pending.serverRx, false);
    PipeReleaseEnd(pending.serverTx, true);
    UnixFdQueueUnref(pending.serverRxFds);
    UnixFdQueueUnref(pending.serverTxFds);
}

void UnixSocketHandleUnref(void* handle)
{
    if (!handle) return;
    auto* usd = static_cast<UnixSocketData*>(handle);
    UnixPendingConn abandoned[UNIX_ACCEPT_QUEUE]{};
    SpinLockAcquire(&g_unixRegistryLock);
    uint32_t prev = __atomic_fetch_sub(&usd->refCount, 1, __ATOMIC_ACQ_REL);
    // Trace before unlocking: another release could free the object afterward.
    UNIX_LIFE(Release, usd, prev, prev - 1, -1);
    if (prev == 1) {
        for (int i = 0; i < UNIX_MAX_SERVERS; ++i)
            if (g_unixServers[i] == usd) g_unixServers[i] = nullptr;
        for (int i = 0; i < UNIX_ACCEPT_QUEUE; ++i) {
            abandoned[i] = usd->pending[i];
            usd->pending[i] = {};
        }
        usd->pendingCount = 0;
    }
    SpinLockRelease(&g_unixRegistryLock);
    if (prev > 1) return;
    for (const auto& pending : abandoned)
        if (pending.used) UnixPendingRelease(pending);
    UnixDiscardIncoming(usd->rxPipe, usd->incomingFds);
    PipeReleaseEnd(usd->rxPipe, false);
    PipeReleaseEnd(usd->txPipe, true);

    UnixFdQueueUnref(usd->incomingFds);
    UnixFdQueueUnref(usd->peerIncomingFds);
    if (usd->boundNode) VfsClose(usd->boundNode);
    UNIX_LIFE(DirectFree, usd, 0, 0, -1);
    kfree(usd);
}

static FdEntry UnixSocketEntry(UnixSocketData* socket, uint32_t flags)
{
    FdEntry owned{};
    owned.type = FdType::UnixSocket;
    owned.handle = socket;
    owned.fdFlags = (flags & 0x80000) ? 1 : 0;
    return owned;
}

int UnixInstallSocketPair(Process* process, UnixSocketData* first, UnixSocketData* second,
                          uint32_t flags, int out[2])
{
    return FdPublishNewPair(process, UnixSocketEntry(first, flags), flags & 0x800,
                            UnixSocketEntry(second, flags), flags & 0x800, out, UnixLifePublished);
}

int UnixInstallSocketPrepared(Process* process, UnixSocketData* socket, uint32_t flags, OpenFile* file)
{
    return FdPublishPrepared(process, UnixSocketEntry(socket, flags), file, UnixLifePublished);
}

int UnixInstallSocket(Process* process, UnixSocketData* socket, uint32_t flags,
                      const char* site)
{
    FdEntry owned{};
    owned.type = FdType::UnixSocket;
    owned.handle = socket;
    owned.fdFlags = (flags & 0x80000) ? 1 : 0;
    (void)site;
    int fd = FdPublishNew(process,owned,flags & 0x800,false,UnixLifePublished);
    return fd;
}

PipeBuffer* UnixCreateDirection(const UnixSocketData* writer)
{
    const uint32_t limit = writer && writer->sendBuffer ? writer->sendBuffer : UnixSendBufferDefault;
    auto* pipe = PipeBufferCreateUnix(limit);
    if (pipe) pipe->limitLocked = writer && writer->sendBuffer;
    return pipe;
}

// SO_SNDBUF on a connected socket: the new limit applies to queued bytes at
// once; a larger one can release a blocked writer.
void UnixSetSendLimit(PipeBuffer* pipe, uint32_t limit)
{
    SpinLockAcquire(&pipe->lock);
    __atomic_store_n(&pipe->streamLimit, limit, __ATOMIC_RELAXED);
    pipe->limitLocked = true;
    Process* writer = pipe->unixWritable() ? pipe->writerWaiter : nullptr;
    if (writer) pipe->writerWaiter = nullptr;
    SpinLockRelease(&pipe->lock);
    if (writer) WakeProcess(writer);
    PipeWakeEpoll(pipe, 4);
}

void UnixShutdownDirection(PipeBuffer* pipe, bool writer)
{
    SpinLockAcquire(&pipe->lock);
    if (writer) __atomic_store_n(&pipe->unixWriteShutdown,true,__ATOMIC_RELEASE);
    else __atomic_store_n(&pipe->unixReadShutdown,true,__ATOMIC_RELEASE);
    // Wake both local and peer operations, including the thread which is
    // cancelling a blocked receive. References remain until actual close.
    auto* reader=pipe->readerWaiter;pipe->readerWaiter=nullptr;
    auto* waitingWriter=pipe->writerWaiter;pipe->writerWaiter=nullptr;
    if(reader) WakeProcess(reader);
    if(waitingWriter) WakeProcess(waitingWriter);
    PipeWakeEpollRaw(pipe);
    SpinLockRelease(&pipe->lock);
    PipePollNotify(pipe, 1 | 4);
}

// Linux poll/epoll bits share these values. Closed directions remain ready:
// reads return EOF after queued bytes; writes fail immediately with EPIPE.
uint32_t UnixSocketReady(UnixSocketData* socket,uint32_t events)
{
    if(socket->state==UnixSocketData::State::Listening)
        return (events&1) && socket->pendingCount ? 1 : 0;
    if(socket->state!=UnixSocketData::State::Connected || !socket->rxPipe || !socket->txPipe)return 0;
    auto* rx=socket->rxPipe;auto* tx=socket->txPipe;
    SpinLockAcquire(&rx->lock);
    bool readClosed=rx->unixReadShutdown || rx->unixWriteShutdown || !rx->writers;
    bool readable=rx->count() || readClosed || (socket->socketType==5 && socket->incomingFds &&
        socket->incomingFds->credentialHead!=socket->incomingFds->credentialTail);
    SpinLockRelease(&rx->lock);
    SpinLockAcquire(&tx->lock);
    bool writeClosed=tx->unixReadShutdown || tx->unixWriteShutdown || !tx->readers;
    bool room=socket->socketType!=5 || (socket->peerIncomingFds &&
        (socket->peerIncomingFds->credentialHead+1)%UNIX_FD_QUEUE_CAP!=socket->peerIncomingFds->credentialTail);
    bool writable=(tx->unixWritable() && room) || writeClosed;
    SpinLockRelease(&tx->lock);
    return ((events&1)&&readable?1u:0u) | ((events&4)&&writable?4u:0u) |
        ((events&0x2000)&&readClosed?0x2000u:0u) | (readClosed&&writeClosed?0x10u:0u);
}

// The direction's pipe lock protects BOTH bytes and descriptor ownership:
// rights and sender credentials are published in the same critical section
// as the bytes they belong to. Publishing descriptors separately lets a
// receiver steal them before their bytes arrive; unsynchronized receivers
// can also install the same ref twice. Byte copies run outside that lock
// (unix_stream_queue.h): user memory may fault and sleep.

static bool UnixUserPointer(const void* bytes)
{
    return reinterpret_cast<uint64_t>(bytes)<0x0000800000000000ULL;
}

uint64_t UnixSendSource::Copy(char* target,uint64_t length)
{
    uint64_t done=0;
    while(done<length && index<count) {
        uint64_t part=vectors[index].length-offset;
        if(part>length-done)part=length-done;
        if(part) {
            uint64_t got=part;
            if(user) got=CopyFromUserBytes(target+done,vectors[index].base+offset,part);
            else memcpy(target+done,reinterpret_cast<const char*>(vectors[index].base)+offset,part);
            done+=got;offset+=got;
            if(got!=part)return done;
        }
        if(offset==vectors[index].length) {++index;offset=0;}
    }
    return done;
}

// Record the bytes just published: rights at the first byte of this write,
// and the sender's credentials (a new span unless the last one is the same
// sender, which a stream extends). Caller holds the pipe lock.
static void UnixPublishMetadata(UnixFdQueue* queue,uint64_t bytes,const UnixFdSnap* descriptors,int count,
                                const UnixSenderCredentials& sender,bool record)
{
    if(!queue)return;
    for(int i=0;i<count;++i) {
        queue->msgs[queue->head]=descriptors[i];
        queue->offsets[queue->head]=queue->written;
        queue->records[queue->head]=queue->credentialHead;
        queue->head=(queue->head+1)%UNIX_FD_QUEUE_CAP;
    }
    bool merge=false;
    if(!record && queue->credentialHead!=queue->credentialTail) {
        auto& previous=queue->credentials[(queue->credentialHead+UNIX_FD_QUEUE_CAP-1)%UNIX_FD_QUEUE_CAP];
        merge=previous.sender.incarnation==sender.incarnation && previous.sender.raw.pid==sender.raw.pid &&
            previous.sender.raw.uid==sender.raw.uid && previous.sender.raw.gid==sender.raw.gid;
    }
    queue->written+=bytes;
    if(merge)queue->credentials[(queue->credentialHead+UNIX_FD_QUEUE_CAP-1)%UNIX_FD_QUEUE_CAP].end=queue->written;
    else {
        queue->credentials[queue->credentialHead]={queue->written,sender};
        queue->credentialHead=(queue->credentialHead+1)%UNIX_FD_QUEUE_CAP;
    }
}

// Linux stream semantics: a blocking send waits until every byte is queued
// (a signal ends it early with the count so far); a nonblocking one queues
// what fits and fails with EAGAIN only when nothing does. A record is queued
// whole or not at all.
int64_t UnixSocketSend(UnixSocketData* socket,bool nonblock,UnixSendSource& source,uint64_t length,
                       const UnixFdSnap* descriptors,int count,bool noSignal,
                       const UnixSenderCredentials* explicitCredentials)
{
    if(socket->state!=UnixSocketData::State::Connected || !socket->txPipe)return -ENOTCONN;
    auto* pipe=socket->txPipe;
    auto* queue=socket->peerIncomingFds;
    const bool record=socket->socketType==5;
    if(record && length>=PIPE_BUF_UNIX_SIZE)return -90; // EMSGSIZE
    auto* process=ProcessCurrent();
    const auto sender=explicitCredentials ? *explicitCredentials :
        UnixCaptureCredentials(process,ProcessReadIds(process,false).real,ProcessReadIds(process,true).real);
    uint64_t done=0;
    bool rightsPending=count>0;
    auto pipeError=[&]()->int64_t {
        if(done)return static_cast<int64_t>(done);
        if(!noSignal)ProcessSendSignal(process,13);
        return -EPIPE;
    };
    for(;;) {
        KMutexLock(&pipe->writeGate);
        UnixWriteSlot slot;
        int64_t refusal=0;
        bool published=false;
        Process* reader=nullptr;
        SpinLockAcquire(&pipe->lock);
        if(!pipe->readers || pipe->unixReadShutdown || pipe->unixWriteShutdown) refusal=-EPIPE;
        else if(!length && !record) refusal=1;
        else {
            const uint64_t want=length-done;
            if(!record)UnixQueueAutotune(pipe,want);
            const uint64_t room=UnixQueueRoom(pipe);
            const bool credentialRoom=!queue ||
                (queue->credentialHead+1)%UNIX_FD_QUEUE_CAP!=queue->credentialTail ||
                (!record && queue->credentialHead!=queue->credentialTail); // may extend the last span
            const bool rightsRoom=!rightsPending || (queue &&
                (queue->head-queue->tail+UNIX_FD_QUEUE_CAP)%UNIX_FD_QUEUE_CAP+count<UNIX_FD_QUEUE_CAP);
            if(record && length>pipe->streamLimit) refusal=-90;
            else if((record ? want<=room : room!=0) && credentialRoom && rightsRoom) {
                if(!want) {
                    // An empty record: rights and credentials only.
                    UnixPublishMetadata(queue,0,descriptors,count,sender,true);
                    rightsPending=false;published=true;
                    reader=pipe->readerWaiter;pipe->readerWaiter=nullptr;
                    PipeWakeEpollRaw(pipe);
                } else UnixQueuePlanWrite(pipe,want<room?want:room,record,slot);
            } else {
                refusal=-EAGAIN;
                if(!nonblock && !socket->nonblock)pipe->writerWaiter=process;
            }
        }
        SpinLockRelease(&pipe->lock);
        if(refusal || published) {
            KMutexUnlock(&pipe->writeGate);
            if(reader)WakeProcess(reader);
            if(published) {PipePollNotifyEdges(pipe,1|4,1);return 0;}
            if(refusal==1)return 0;
            if(refusal==-90)return -90;
            if(refusal==-EPIPE)return pipeError();
            if(nonblock || socket->nonblock)return done?static_cast<int64_t>(done):-EAGAIN;
            __atomic_fetch_add(&pipe->fullWriteWaits,1,__ATOMIC_RELAXED);
            process->wakeupTick=ApicTickCount()+10;SchedulerBlock(process);
            if(HasPendingSignals()) {
                SpinLockAcquire(&pipe->lock);
                if(pipe->writerWaiter==process)pipe->writerWaiter=nullptr;
                SpinLockRelease(&pipe->lock);
                return done?static_cast<int64_t>(done):-EINTR;
            }
            continue;
        }
        // Fill the slot with the lock dropped: a private chunk, or the tail's
        // free space which no reader touches until it is published.
        uint64_t got=0;
        if(UnixQueueAllocate(slot)) {
            got=source.Copy(slot.target,slot.length);
            if(record && got!=slot.length)got=0; // never publish part of a record
        }
        const bool fault=got!=slot.length;
        bool closed=false;
        SpinLockAcquire(&pipe->lock);
        closed=!pipe->readers || pipe->unixReadShutdown || pipe->unixWriteShutdown;
        if(closed)got=0;
        PipeChunk* unused=UnixQueuePublish(pipe,slot,static_cast<uint32_t>(got));
        if(got) {
            UnixPublishMetadata(queue,got,descriptors,rightsPending?count:0,sender,record);
            rightsPending=false;
            reader=pipe->readerWaiter;pipe->readerWaiter=nullptr;
            PipeWakeEpollRaw(pipe);
        }
        SpinLockRelease(&pipe->lock);
        KMutexUnlock(&pipe->writeGate);
        if(unused)kfree(unused);
        if(got) {
            if(reader)WakeProcess(reader);
            PipePollNotifyEdges(pipe,1|4,1);
        }
        done+=got;
        if(closed)return pipeError();
        if(fault) {
            if(done)return static_cast<int64_t>(done);
            return slot.target ? -EFAULT : -ENOMEM;
        }
        if(record || done==length)return static_cast<int64_t>(done);
    }
}

int64_t UnixSocketWriteSome(UnixSocketData* socket,bool nonblock,
                            const char* bytes,uint64_t length,
                            const UnixFdSnap* descriptors,int count,bool noSignal,
                            const UnixSenderCredentials* explicitCredentials) {
    const UnixIoSegment segment{reinterpret_cast<uint64_t>(bytes),length};
    UnixSendSource source{&segment,1,length && UnixUserPointer(bytes)};
    return UnixSocketSend(socket,nonblock,source,length,descriptors,count,noSignal,explicitCredentials);
}

int64_t UnixSocketWriteVector(UnixSocketData* socket,bool nonblock,const UnixIoSegment* vectors,uint64_t count,
                              uint64_t length,const UnixFdSnap* descriptors,int descriptorCount,bool noSignal,
                              const UnixSenderCredentials* explicitCredentials)
{
    UnixSendSource source{vectors,count,true};
    return UnixSocketSend(socket,nonblock,source,length,descriptors,descriptorCount,noSignal,explicitCredentials);
}

// A stream read returns what is queued up to `length`, stopping before the
// next group of rights (a one-byte receive must never collect rights
// attached to a later byte) and, when credentials are requested, at the end
// of the sender's span. A record read consumes one whole record.
int64_t UnixSocketReadSome(UnixSocketData* socket,bool nonblock,
                           char* bytes,uint64_t length,UnixFdSnap* descriptors,int& count,
                           UnixSenderCredentials* sender,uint64_t* recordLength,bool* consumed,bool peek) {
    count=0;
    if(consumed)*consumed=false;
    if(recordLength)*recordLength=0;
    if(socket->state!=UnixSocketData::State::Connected || !socket->rxPipe)return -ENOTCONN;
    const bool record=socket->socketType==5;
    if(!length && !record)return 0;
    auto* pipe=socket->rxPipe;
    auto* queue=socket->incomingFds;
    const bool user=length && UnixUserPointer(bytes);
    auto copy=[&](uint64_t at,const char* source,uint64_t part)->uint64_t {
        if(user)return CopyToUserBytes(reinterpret_cast<uint64_t>(bytes)+at,source,part);
        memcpy(bytes+at,source,part);return part;
    };
    auto* self=ProcessCurrent();
    for(;;) {
        KMutexLock(&pipe->readGate);
        SpinLockAcquire(&pipe->lock);
        uint64_t n=0,size=0;
        bool have=false;
        uint32_t slot=0;
        if(record) {
            if(queue && queue->credentialTail!=queue->credentialHead) {
                slot=queue->credentialTail;
                const auto& span=queue->credentials[slot];
                size=span.end-queue->read;
                n=size<length?size:length;
                if(sender)*sender=span.sender;
                have=true;
            }
        } else {
            n=pipe->streamQueued;if(length<n)n=length;
            if(queue && n) {
                if(sender && queue->credentialTail!=queue->credentialHead) {
                    const auto& span=queue->credentials[queue->credentialTail];
                    *sender=span.sender;
                    if(span.end-queue->read<n)n=span.end-queue->read;
                }
                if(!peek) {
                    bool first=true;uint64_t offset=0;
                    for(int i=queue->tail;i!=queue->head;i=(i+1)%UNIX_FD_QUEUE_CAP) {
                        const uint64_t at=queue->offsets[i];
                        if(first) {offset=at;first=false;}
                        else if(at!=offset) {
                            if(at<queue->read+n)n=at-queue->read;
                            break;
                        }
                    }
                }
            }
            have=n!=0;
        }
        if(!have) {
            const bool closed=!pipe->writers || pipe->unixReadShutdown || pipe->unixWriteShutdown;
            const bool wait=!closed && !nonblock && !socket->nonblock;
            if(wait)pipe->readerWaiter=self;
            SpinLockRelease(&pipe->lock);
            KMutexUnlock(&pipe->readGate);
            if(closed)return 0;
            if(!wait)return -EAGAIN;
            self->wakeupTick=ApicTickCount()+10;SchedulerBlock(self);
            if(HasReadInterruptSignal()) {
                SpinLockAcquire(&pipe->lock);
                if(pipe->readerWaiter==self)pipe->readerWaiter=nullptr;
                SpinLockRelease(&pipe->lock);
                return -EINTR;
            }
            continue;
        }
        const UnixReadCursor cursor=UnixQueueCursor(pipe);
        SpinLockRelease(&pipe->lock);
        const uint64_t copied=UnixQueueCopyOut(cursor,n,copy);
        if(copied!=n) {
            // Nothing is consumed by a faulting record read or a stream read
            // that copied nothing; a stream read keeps the prefix it copied.
            if(record || !copied) {KMutexUnlock(&pipe->readGate);return -EFAULT;}
            n=copied;
        }
        if(peek) {
            // MSG_PEEK leaves bytes, rights and credentials queued. .NET waits
            // for readability with a one-byte peek, so consuming here
            // silently drops the first byte of the next message.
            KMutexUnlock(&pipe->readGate);
            if(record) {
                if(consumed)*consumed=true;
                if(recordLength)*recordLength=size;
            }
            return static_cast<int64_t>(n);
        }
        PipeChunk* release=nullptr;
        Process* writer=nullptr;
        SpinLockAcquire(&pipe->lock);
        const bool wasWritable=pipe->unixWritable();
        if(record) {
            while(queue->tail!=queue->head && queue->records[queue->tail]==slot) {
                descriptors[count++]=queue->msgs[queue->tail];
                queue->tail=(queue->tail+1)%UNIX_FD_QUEUE_CAP;
            }
            // A short receive discards the rest of this record, including
            // bytes beyond the supplied buffer. Later records stay queued.
            UnixQueueConsume(pipe,size,release);
            queue->read=queue->credentials[slot].end;
            queue->credentialTail=(slot+1)%UNIX_FD_QUEUE_CAP;
        } else {
            if(queue) {
                while(queue->tail!=queue->head && queue->offsets[queue->tail]<queue->read+n) {
                    descriptors[count++]=queue->msgs[queue->tail];
                    queue->tail=(queue->tail+1)%UNIX_FD_QUEUE_CAP;
                }
                queue->read+=n;
                while(queue->credentialTail!=queue->credentialHead &&
                      queue->credentials[queue->credentialTail].end<=queue->read)
                    queue->credentialTail=(queue->credentialTail+1)%UNIX_FD_QUEUE_CAP;
            }
            UnixQueueConsume(pipe,n,release);
        }
        // Wake writers once the queue has drained to half its limit (and on
        // every read after that while one is still waiting), not per read.
        const bool notify=pipe->unixWritable() &&
            (!wasWritable || count || record || pipe->writerWaiter);
        if(notify) {
            writer=pipe->writerWaiter;pipe->writerWaiter=nullptr;
            PipeWakeEpollRaw(pipe);
        }
        SpinLockRelease(&pipe->lock);
        KMutexUnlock(&pipe->readGate);
        UnixQueueFree(release);
        if(writer)WakeProcess(writer);
        if(notify)PipePollNotifyEdges(pipe,1|4,4);
        if(consumed)*consumed=record;
        if(recordLength)*recordLength=size;
        return static_cast<int64_t>(n);
    }
}

// /proc/<pid>/fdinfo: bytes waiting to be read on this end, and bytes this end wrote that the
// peer has not read. The caller holds the owning fd's lock; the counts are racy by nature.
void UnixSocketQueuedBytes(const void* handle, uint32_t* rx, uint32_t* tx)
{
    const auto* socket = static_cast<const UnixSocketData*>(handle);
    const auto queued = [](const PipeBuffer* pipe) {
        return pipe && pipe->magic == PipeBufferLive ? pipe->count() : ~0u;
    };
    *rx = queued(socket->rxPipe);
    *tx = queued(socket->txPipe);
}

} // namespace brook
