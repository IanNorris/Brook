// Route-query and notification sockets. Included inside namespace brook after the
// syscall lifetime/user-copy helpers. Queue locks never cover user memory.
#include "syscall_netlink_types.inc"
static SpinLock g_netlinkRegistryLock{};
static NetlinkSocket* g_netlinkSockets=nullptr;
bool NetlinkGetIdentity(void* handle,SocketIdentity* out) {
    if(!handle || !out)return false;
    *out=static_cast<NetlinkSocket*>(handle)->identity;return true;
}
void NetlinkRef(NetlinkSocket* s){__atomic_fetch_add(&s->refs,1,__ATOMIC_RELAXED);}
void NetlinkUnref(NetlinkSocket* s) {
    if(__atomic_fetch_sub(&s->refs,1,__ATOMIC_ACQ_REL)!=1)return;
    SpinLockAcquire(&g_netlinkRegistryLock);
    auto** link=&g_netlinkSockets;while(*link && *link!=s)link=&(*link)->next;
    if(*link)*link=s->next;
    SpinLockRelease(&g_netlinkRegistryLock);
    while(s->head){auto* p=s->head;s->head=p->next;kfree(p);}
    kfree(s->filter);kfree(s);
}
uint32_t NetlinkReady(NetlinkSocket* s,uint32_t events) {
    SpinLockAcquire(&s->lock);const uint32_t ready=(events&4)|((s->head && (events&1))?1u:0u);SpinLockRelease(&s->lock);return ready;
}
uint32_t NetlinkAvailable(NetlinkSocket* s) {
    SpinLockAcquire(&s->lock);uint32_t n=s->head?s->head->length:0;SpinLockRelease(&s->lock);return n;
}
static int NetlinkBind(NetlinkSocket* s,uint32_t requested,bool automatic=false,uint32_t groups=0) {
    SpinLockAcquire(&g_netlinkRegistryLock);
    uint32_t port=__atomic_load_n(&s->port,__ATOMIC_ACQUIRE);
    if (port) {
        const bool same = automatic || port == requested;
        if (same && !automatic) __atomic_store_n(&s->groups, groups, __ATOMIC_RELEASE);
        SpinLockRelease(&g_netlinkRegistryLock);
        return same ? 0 : -EINVAL;
    }
    uint32_t candidate=requested?requested:ProcessCurrent()->tgid;
    if(!candidate)candidate=1;
    for(;;) {
        bool occupied=false;for(auto* n=g_netlinkSockets;n;n=n->next)if(n!=s && n->networkScope==s->networkScope && n->protocol==s->protocol && n->port==candidate){occupied=true;break;}
        if(!occupied)break;
        if(requested){SpinLockRelease(&g_netlinkRegistryLock);return -98;}
        // Stable full-width local port IDs; never confuse them with task IDs.
        candidate=candidate>=0xfffffffeu?1:candidate+1;
    }
    __atomic_store_n(&s->groups, groups, __ATOMIC_RELEASE);
    __atomic_store_n(&s->port,candidate,__ATOMIC_RELEASE);SpinLockRelease(&g_netlinkRegistryLock);return 0;
}
static int NetlinkDestination(uint64_t address,uint64_t length,bool optional) {
    if(!address)return optional?0:-EFAULT;
    if(length<sizeof(RouteAddress))return -EINVAL;
    RouteAddress dest{};if(!CopyFromUser(&dest,address,sizeof(dest)))return -EFAULT;
    if(dest.family!=16)return -EINVAL;
    return dest.port || dest.groups?-95:0; // kernel requests only; no fake subscriptions
}
static int NetlinkCopyName(uint32_t port,uint64_t address,uint64_t lengthAddress,uint32_t groups=0) {
    uint32_t length=0;if(!CopyFromUser(&length,lengthAddress,4))return -EFAULT;
    if(length>0x7fffffffu)return -EINVAL;
    RouteAddress name{16,0,port,groups};uint32_t n=length<sizeof(name)?length:sizeof(name),actual=sizeof(name);
    if((n && !CopyToUser(address,&name,n)) || !CopyToUser(lengthAddress,&actual,4))return -EFAULT;
    return 0;
}
// Queue whole packets on one socket, or none. Caller owns the chain on failure.
static bool NetlinkQueueLocked(NetlinkSocket* s,NetlinkPacket* first,uint32_t count)
{
    const uint64_t need=uint64_t{count}*sizeof(NetlinkPacket);
    if(s->queued>s->receiveLimit || need>s->receiveLimit-s->queued)return false;
    NetlinkPacket* last=first;while(last->next)last=last->next;
    if(s->tail)s->tail->next=first;else s->head=first;
    s->tail=last;s->queued+=static_cast<uint32_t>(need);
    __atomic_fetch_add(&s->inGeneration,1,__ATOMIC_ACQ_REL); // EPOLLET edge
    for(auto* n=s->waiters;n;n=n->nextSocket)WakeProcess(n->process);
    return true;
}
static void NetlinkFreeChain(NetlinkPacket* p){while(p){auto* next=p->next;kfree(p);p=next;}}
// Split a built reply into datagrams at the builder's message boundaries.
static NetlinkPacket* NetlinkPackets(const RouteReply& reply,const uint8_t* bytes,uint32_t groups,uint32_t* count)
{
    NetlinkPacket* first=nullptr;NetlinkPacket** link=&first;*count=0;
    for(uint32_t i=0;i<reply.datagramCount();++i) {
        const uint32_t start=reply.datagramOffset(i),end=reply.datagramOffset(i+1);
        auto* p=static_cast<NetlinkPacket*>(kmalloc(sizeof(NetlinkPacket)));
        if(!p || end-start>sizeof(p->bytes)){kfree(p);NetlinkFreeChain(first);*count=0;return nullptr;}
        p->next=nullptr;p->length=end-start;p->groups=groups;memcpy(p->bytes,bytes+start,end-start);
        *link=p;link=&p->next;++*count;
    }
    return first;
}
static constexpr uint32_t NetlinkReplyCapacity=32768;
int64_t NetlinkSend(NetlinkSocket* s,uint64_t address,uint64_t length,uint64_t flags,
                    uint64_t destination=0,uint64_t destinationLength=0,bool user=true) {
    if(s->protocol == UdevProtocol) return -95;
    if(flags&~uint64_t(0x40|0x4000))return -95;
    if(int e=NetlinkDestination(destination,destinationLength,true))return e;
    if(length>65536)return -90;
    if(!length)return -61;
    if(int e=NetlinkBind(s,0,true))return e;
    struct Storage {void* request;uint8_t* reply;~Storage(){kfree(request);kfree(reply);}} stage{
        kmalloc(length),static_cast<uint8_t*>(kmalloc(NetlinkReplyCapacity))};
    if(!stage.request || !stage.reply)return -ENOMEM;
    if(user){if(!CopyFromUser(stage.request,address,length))return -EFAULT;}
    else memcpy(stage.request,reinterpret_cast<void*>(address),length);
    InterfaceView views[5]{};uint32_t count=NetInterfaceViews(views,5,s->networkScope);
    bool privateSetup=false;
    if(s->networkScope) {
        auto* process=ProcessCurrent();
        if(ProcessNetworkScope(process)==s->networkScope) {
            auto* owner=ProcessUserNamespaceAcquire(process);
            privateSetup=ProcessCapable(process,owner,12); // CAP_NET_ADMIN
            UserNamespaceRelease(owner);
        }
    }
    RouteReply reply(stage.reply,NetlinkReplyCapacity);
    if(int e=reply.build(stage.request,static_cast<uint32_t>(length),__atomic_load_n(&s->port,__ATOMIC_ACQUIRE),views,count,privateSetup))return e;
    uint32_t packets=0;NetlinkPacket* chain=NetlinkPackets(reply,stage.reply,0,&packets);
    if(!chain)return -ENOMEM;
    SpinLockAcquire(&s->lock);const bool queued=NetlinkQueueLocked(s,chain,packets);SpinLockRelease(&s->lock);
    if(!queued){NetlinkFreeChain(chain);return -105;}
    return static_cast<int64_t>(length);
}
// Multicast one built notification to initial-network route sockets
// subscribed to any of groups. A full receiver loses it and sees ENOBUFS.
void NetlinkPublishRoute(uint32_t groups,const RouteReply& reply,const uint8_t* bytes)
{
    if(!groups || !reply.datagramCount())return;
    NetlinkSocket* listeners[64];unsigned count=0;
    SpinLockAcquire(&g_netlinkRegistryLock);
    for(auto* socket=g_netlinkSockets;socket && count<64;socket=socket->next) {
        if(socket->protocol!=0 || socket->networkScope ||
           !(__atomic_load_n(&socket->groups,__ATOMIC_ACQUIRE)&groups))continue;
        uint32_t refs=__atomic_load_n(&socket->refs,__ATOMIC_RELAXED);
        while(refs && !__atomic_compare_exchange_n(&socket->refs,&refs,refs+1,true,
                                                    __ATOMIC_ACQUIRE,__ATOMIC_RELAXED)) {}
        if(refs)listeners[count++]=socket;
    }
    SpinLockRelease(&g_netlinkRegistryLock);
    for(unsigned i=0;i<count;++i) {
        auto* socket=listeners[i];
        const uint32_t delivered=__atomic_load_n(&socket->groups,__ATOMIC_ACQUIRE)&groups;
        uint32_t packets=0;NetlinkPacket* chain=NetlinkPackets(reply,bytes,delivered,&packets);
        SpinLockAcquire(&socket->lock);
        const bool queued=chain && NetlinkQueueLocked(socket,chain,packets);
        if(!queued && !socket->noEnobufs)socket->overrun=true;
        SpinLockRelease(&socket->lock);
        if(!queued)NetlinkFreeChain(chain);
        NetlinkUnref(socket);
    }
}
uint32_t NetlinkRouteListeners()
{
    uint32_t count=0;
    SpinLockAcquire(&g_netlinkRegistryLock);
    for(auto* socket=g_netlinkSockets;socket;socket=socket->next)
        if(socket->protocol==0 && !socket->networkScope && __atomic_load_n(&socket->groups,__ATOMIC_ACQUIRE))++count;
    SpinLockRelease(&g_netlinkRegistryLock);
    return count;
}
void NetlinkPublishUdev(const void* bytes, uint32_t length)
{
    if (!length || length > sizeof(NetlinkPacket::bytes)) return;
    NetlinkSocket* listeners[64];
    unsigned count = 0;
    SpinLockAcquire(&g_netlinkRegistryLock);
    for (auto* socket = g_netlinkSockets; socket && count < 64; socket = socket->next) {
        if (socket->protocol != UdevProtocol || socket->networkScope ||
            !(__atomic_load_n(&socket->groups, __ATOMIC_ACQUIRE) & UdevGroup))
            continue;
        uint32_t refs = __atomic_load_n(&socket->refs, __ATOMIC_RELAXED);
        while (refs && !__atomic_compare_exchange_n(&socket->refs, &refs, refs + 1, true,
                                                     __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) {}
        if (refs) listeners[count++] = socket;
    }
    SpinLockRelease(&g_netlinkRegistryLock);
    for (unsigned i = 0; i < count; ++i) {
        auto* socket = listeners[i];
        auto* packet = static_cast<NetlinkPacket*>(kmalloc(sizeof(NetlinkPacket)));
        if (packet) {
            packet->next = nullptr;
            packet->length = length;
            packet->groups = UdevGroup;
            memcpy(packet->bytes, bytes, length);
            SpinLockAcquire(&socket->lock);
            if (socket->queued <= socket->receiveLimit &&
                sizeof(NetlinkPacket) <= socket->receiveLimit - socket->queued &&
                UdevFilterAccepts(socket->filter, socket->filterCount, packet->bytes, length)) {
                if (socket->tail) socket->tail->next = packet;
                else socket->head = packet;
                socket->tail = packet;
                socket->queued += sizeof(NetlinkPacket);
                packet = nullptr;
                __atomic_fetch_add(&socket->inGeneration, 1, __ATOMIC_ACQ_REL);
                for (auto* waiter = socket->waiters; waiter; waiter = waiter->nextSocket)
                    WakeProcess(waiter->process);
            }
            SpinLockRelease(&socket->lock);
            kfree(packet);
        }
        NetlinkUnref(socket);
    }
}

static int64_t NetlinkReceive(NetlinkSocket* s,void* kernelBytes,uint32_t capacity,uint64_t flags,uint32_t& fullSize,uint32_t* sourceGroups=nullptr) {
    if(flags&~uint64_t(2|0x20|0x40|0x4000|0x40000000))return -95;
    NetlinkWaitGroup wait;
    for(;;) {
        SpinLockAcquire(&s->lock);
        if(s->overrun && !(flags&2)){s->overrun=false;SpinLockRelease(&s->lock);return -105;}
        auto* p=s->head;
        if(p){fullSize=p->length;if(sourceGroups)*sourceGroups=p->groups;uint32_t n=capacity<fullSize?capacity:fullSize;
            if(n)memcpy(kernelBytes,p->bytes,n);
            if(!(flags&2)){s->head=p->next;if(!s->head)s->tail=nullptr;s->queued-=sizeof(NetlinkPacket);}
            SpinLockRelease(&s->lock);if(!(flags&2))kfree(p);return n;
        }
        bool nonblock=__atomic_load_n(&s->nonblock,__ATOMIC_ACQUIRE);SpinLockRelease(&s->lock);
        if((flags&0x40)||nonblock)return -EAGAIN;
        if(HasPendingSignals())return -EINTR;
        if(!wait.nodes){if(!wait.add(s,ProcessCurrent()))return -ENOMEM;continue;}
        ProcessCurrent()->wakeupTick=ApicTickCount()+100;
        SchedulerBlockInterruptible(ProcessCurrent());
    }
}
int64_t NetlinkVectorIo(NetlinkSocket* s,uint64_t address,uint64_t count,bool writing) {
    KernelOperationGuard operation(ProcessCurrent());
    NetlinkVector stage;if(int e=stage.init(address,count,writing))return e;if(!stage.total)return 0;
    if(writing)return NetlinkSend(s,reinterpret_cast<uint64_t>(stage.bytes),stage.total,0,0,0,false);
    uint32_t size=0;auto n=NetlinkReceive(s,stage.bytes,stage.capacity,0,size);if(n<0)return n;
    if(int e=stage.scatter(n))return e;return n;
}
int64_t NetlinkReadUser(NetlinkSocket* s,uint64_t address,uint64_t length,uint64_t flags,
                       uint64_t source,uint64_t sourceLength) {
    uint32_t capacity=static_cast<uint32_t>(length<8192?length:8192);
    if(capacity && !UserBufferWritable(address,capacity))return -EFAULT;
    uint32_t nameLength=0;
    if(source && (!CopyFromUser(&nameLength,sourceLength,4) || !UserBufferWritable(sourceLength,4)))return -EFAULT;
    if(source && (nameLength>0x7fffffffu || !UserBufferWritable(source,nameLength<12?nameLength:12)))return -EFAULT;
    auto* bytes=static_cast<uint8_t*>(kmalloc(capacity?capacity:1));if(!bytes)return -ENOMEM;
    uint32_t size=0,groups=0;auto n=NetlinkReceive(s,bytes,capacity,flags,size,&groups);
    if(n>=0 && n && !CopyToUser(address,bytes,n))n=-EFAULT;
    kfree(bytes);if(n<0)return n;
    if(source){if(int e=NetlinkCopyName(0,source,sourceLength,groups))return e;}
    return (flags&0x20)?size:n;
}
int NetlinkInterfaceIoctl(uint64_t command,uint64_t address,uint64_t scope) {
    KernelOperationGuard operation(ProcessCurrent());
    // Native x86-64 struct ifreq: 16-byte name + 24-byte union.
    uint8_t request[40]{};if(!CopyFromUser(request,address,sizeof(request)))return -EFAULT;
    InterfaceView views[5]{};uint32_t count=NetInterfaceViews(views,5,scope);const InterfaceView* found=nullptr;
    uint32_t index=0;memcpy(&index,request+16,4);
    for(uint32_t i=0;i<count;++i) {
        bool match=command==0x8910?index==views[i].index:!memcmp(request,views[i].name,16);
        if(match){found=&views[i];break;}
    }
    // ifreq names need not have zero padding after their terminator.
    if(!found && command!=0x8910)for(uint32_t i=0;i<count;++i) {
        unsigned j=0;for(;j<16 && request[j] && request[j]==static_cast<uint8_t>(views[i].name[j]);++j){}
        if(j<16 && !request[j] && !views[i].name[j]){found=&views[i];break;}
    }
    if(!found)return -19;
    switch(command){
    case 0x8910:memcpy(request,found->name,16);break; // SIOCGIFNAME
    case 0x8933:memcpy(request+16,&found->index,4);break;
    case 0x8913:{uint16_t flags=found->flags;memcpy(request+16,&flags,2);break;}
    case 0x8921:memcpy(request+16,&found->mtu,4);break;
    case 0x8927:memset(request+16,0,16);memcpy(request+16,&found->hardwareType,2);memcpy(request+18,found->mac,6);break;
    case 0x8915:case 0x8919:case 0x891b: { // address, broadcast, netmask
        if(!found->address)return -99;
        uint16_t family=2;memset(request+16,0,16);memcpy(request+16,&family,2);
        uint32_t ip=command==0x891b?found->netmask:command==0x8919?(found->address|~found->netmask):found->address;
        memcpy(request+20,&ip,4);break;
    }
    default:return -25;
    }return CopyToUser(address,request,sizeof(request))?0:-EFAULT;
}
