// H-14: inet socket paths stage every address and payload in kernel memory.
#include "harness.h"
#include <initializer_list>
#include "syscall_socket.cpp"

using namespace harness;
namespace {
constexpr int SocketFd=3;
void OpenInetSocket() {
    auto* proc=CurrentProcess();
    proc->fds[SocketFd].type=brook::FdType::Socket;
    proc->fds[SocketFd].handle=reinterpret_cast<void*>(uintptr_t{1});
}
brook::SockAddrIn Address(uint32_t ip,uint16_t port) {
    brook::SockAddrIn address{};address.sin_family=2;address.sin_addr=ip;address.sin_port=port;return address;
}
void Begin() { Reset();ResetProcess();g_net=FakeNet{};OpenInetSocket(); }
template<class T> void Put(uint64_t address,const T& value) { __builtin_memcpy(reinterpret_cast<void*>(address),&value,sizeof(value)); }
template<class T> T Get(uint64_t address) { T value;__builtin_memcpy(&value,reinterpret_cast<const void*>(address),sizeof(value));return value; }
}

static void Bind() {
    Begin();
    CHECK(brook::sys_bind(SocketFd,g_kernel.Address(),sizeof(brook::SockAddrIn),0,0,0)==-brook::EFAULT);
    CHECK(g_net.binds==0);
    const uint64_t user=UserAddress(0);
    Put(user,Address(0x0100007f,0x3500));
    CHECK(brook::sys_bind(SocketFd,user,sizeof(brook::SockAddrIn),0,0,0)==0);
    CHECK(g_net.binds==1 && g_net.bound.sin_port==0x3500);
}

static void SendTo() {
    Begin();
    const uint64_t payload=UserAddress(0),destination=UserAddress(PageSize);
    __builtin_memcpy(reinterpret_cast<void*>(payload),"query",5);
    Put(destination,Address(0x08080808,0x3500));
    CHECK(brook::sys_sendto(SocketFd,g_kernel.Address(),5,0,destination,sizeof(brook::SockAddrIn))==-brook::EFAULT);
    CHECK(brook::sys_sendto(SocketFd,payload,5,0,g_kernel.Address(),sizeof(brook::SockAddrIn))==-brook::EFAULT);
    CHECK(g_net.sends==0);
    CHECK(brook::sys_sendto(SocketFd,payload,5,0,destination,sizeof(brook::SockAddrIn))==5);
    CHECK(g_net.sends==1 && g_net.sentWithDestination && g_net.sentDestination.sin_addr==0x08080808);
    CHECK(__builtin_memcmp(g_net.sent,"query",5)==0);
}

static void RecvFrom() {
    Begin();
    g_net.datagramReady=true;g_net.datagramLength=6;__builtin_memcpy(g_net.datagram,"answer",6);
    g_net.source=Address(0x08080808,0x3500);
    const uint64_t buffer=UserAddress(0),source=UserAddress(PageSize),length=UserAddress(PageSize+64);
    Put<uint32_t>(length,sizeof(brook::SockAddrIn));
    // Kernel payload buffer: refused before the datagram is consumed.
    CHECK(brook::sys_recvfrom(SocketFd,g_kernel.Address(),64,0,source,length)==-brook::EFAULT);
    CHECK(g_kernel.Intact());
    CHECK(g_net.datagramReady);
    // Kernel source address: nothing lands in kernel memory.
    CHECK(brook::sys_recvfrom(SocketFd,buffer,64,0,g_kernel.Address(),length)==-brook::EFAULT);
    CHECK(g_kernel.Intact());
    // addrlen is honoured: a 4-byte buffer receives 4 bytes, length reports 16.
    g_net.datagramReady=true;
    Put<uint32_t>(length,4);
    Put<uint64_t>(source+4,0x1111111111111111ULL);
    CHECK(brook::sys_recvfrom(SocketFd,buffer,64,0,source,length)==6);
    CHECK(__builtin_memcmp(reinterpret_cast<const void*>(buffer),"answer",6)==0);
    CHECK(Get<uint32_t>(length)==sizeof(brook::SockAddrIn));
    CHECK(Get<uint64_t>(source+4)==0x1111111111111111ULL);
}

static void RecvMsg() {
    Begin();
    g_net.datagramReady=true;g_net.datagramLength=3;__builtin_memcpy(g_net.datagram,"abc",3);
    struct Vector { uint64_t base,length; };
    const uint64_t header=UserAddress(0),vectors=UserAddress(256),name=UserAddress(512);
    brook::LinuxMsgHdr message{};
    message.msg_iov=reinterpret_cast<decltype(message.msg_iov)>(vectors);message.msg_iovlen=1;
    Put(header,message);
    Put(vectors,Vector{g_kernel.Address(),64});
    CHECK(brook::sys_recvmsg(SocketFd,header,0,0,0,0)==-brook::EFAULT);
    CHECK(g_kernel.Intact());
    CHECK(g_net.datagramReady);
    Put(vectors,Vector{UserAddress(1024),64});
    message.msg_name=reinterpret_cast<void*>(g_kernel.Address());message.msg_namelen=sizeof(brook::SockAddrIn);
    Put(header,message);
    CHECK(brook::sys_recvmsg(SocketFd,header,0,0,0,0)==-brook::EFAULT);
    CHECK(g_kernel.Intact());
    g_net.datagramReady=true;
    message.msg_name=reinterpret_cast<void*>(name);
    Put(header,message);
    CHECK(brook::sys_recvmsg(SocketFd,header,0,0,0,0)==3);
    CHECK(__builtin_memcmp(reinterpret_cast<const void*>(UserAddress(1024)),"abc",3)==0);
}

// recvmsg on a stream used to read each iovec twice: once to check it and once
// to receive. A second thread could change the address in between, and AF_UNIX
// took any address in the kernel half for a trusted kernel buffer.
static uint64_t g_racedVector,g_racedBuffer,g_racedTarget;
// Only the check of the buffer itself opens the window. sys_recvmsg checks the
// message header first; a change made then is an ordinary, valid new address.
static void RetargetVector(uint64_t checkedAddress) {
    if(checkedAddress==g_racedBuffer)*reinterpret_cast<uint64_t*>(g_racedVector)=g_racedTarget;
}
static void RecvMsgUsesTheCheckedVector() {
    Begin();
    auto* proc=CurrentProcess();
    auto* sender=static_cast<brook::UnixSocketData*>(brook::kmalloc(sizeof(brook::UnixSocketData)));
    auto* receiver=static_cast<brook::UnixSocketData*>(brook::kmalloc(sizeof(brook::UnixSocketData)));
    __builtin_memset(sender,0,sizeof(*sender));__builtin_memset(receiver,0,sizeof(*receiver));
    auto* pipe=brook::PipeBufferCreateUnix(262144);pipe->readers=pipe->writers=1;
    sender->state=receiver->state=brook::UnixSocketData::State::Connected;
    sender->socketType=receiver->socketType=1;sender->refCount=receiver->refCount=1;
    sender->txPipe=receiver->rxPipe=pipe;
    proc->fds[5].type=brook::FdType::UnixSocket;proc->fds[5].handle=receiver;Describe(proc->fds[5],2|0x800);
    const uint64_t header=UserAddress(0),vectors=UserAddress(256);
    const uint64_t checked=UserAddress(PageSize),other=UserAddress(2*PageSize);
    __builtin_memcpy(reinterpret_cast<void*>(UserAddress(512)),"payload",8);
    CHECK(brook::UnixSocketWriteSome(sender,true,brook::BufferOwner::User,reinterpret_cast<const char*>(UserAddress(512)),8)==8);
    struct Vector { uint64_t base,length; };
    Put(vectors,Vector{checked,64});
    brook::LinuxMsgHdr message{};
    message.msg_iov=reinterpret_cast<decltype(message.msg_iov)>(vectors);message.msg_iovlen=1;
    Put(header,message);
    g_racedVector=vectors;g_racedBuffer=checked;g_racedTarget=other;g_afterWritableCheckHook=RetargetVector;
    CHECK(brook::sys_recvmsg(5,header,0,0,0,0)==8);
    g_afterWritableCheckHook=nullptr;
    CHECK(Get<Vector>(vectors).base==other); // the race did happen
    CHECK(Get<uint64_t>(other)==0);
    CHECK(__builtin_memcmp(reinterpret_cast<const void*>(checked),"payload",8)==0);
}

// A connected stream pair: fd 4 sends, fd 5 receives.
struct StreamPair {
    static constexpr int SendFd=4,ReceiveFd=5;
    brook::UnixSocketData *sender,*receiver;
    StreamPair() {
        auto* proc=CurrentProcess();
        sender=static_cast<brook::UnixSocketData*>(brook::kmalloc(sizeof(brook::UnixSocketData)));
        receiver=static_cast<brook::UnixSocketData*>(brook::kmalloc(sizeof(brook::UnixSocketData)));
        __builtin_memset(sender,0,sizeof(*sender));__builtin_memset(receiver,0,sizeof(*receiver));
        auto* pipe=brook::PipeBufferCreateUnix(262144);pipe->readers=pipe->writers=1;
        sender->state=receiver->state=brook::UnixSocketData::State::Connected;
        sender->socketType=receiver->socketType=1;sender->refCount=receiver->refCount=1;
        sender->txPipe=receiver->rxPipe=pipe;
        auto* rights=static_cast<brook::UnixFdQueue*>(brook::kmalloc(sizeof(brook::UnixFdQueue)));
        __builtin_memset(rights,0,sizeof(*rights));
        sender->peerIncomingFds=receiver->incomingFds=rights;
        auto open=[&](int fd,brook::UnixSocketData* socket) {
            proc->fds[fd].type=brook::FdType::UnixSocket;proc->fds[fd].handle=socket;Describe(proc->fds[fd],2|0x800);
        };
        open(SendFd,sender);open(ReceiveFd,receiver);
    }
};

// Control data was written straight into the program's buffer after a receive
// that can block. The buffer is checked before that wait.
static uint64_t g_unmapWhenChecked,g_unmapOffset;
static void UnmapWhenChecked(uint64_t checkedAddress) {
    if(checkedAddress==g_unmapWhenChecked)Protect(g_unmapOffset,PageSize,Access::None);
}
static void RecvMsgControlData() {
    constexpr uint64_t ControlOffset=3*PageSize,ControlBytes=128;
    for(bool unmap:{false,true}) {
        Begin();
        StreamPair pair;
        brook::FdEntry source{};source.type=brook::FdType::DevNull;Describe(source,2);
        brook::UnixFdSnap rights{};
        CHECK(brook::UnixFdSnapFrom(&source,&rights));
        pair.receiver->passCredentials=1;
        CHECK(brook::UnixSocketWriteSome(pair.sender,true,brook::BufferOwner::Kernel,"payload",8,&rights,1)==8);
        struct Vector { uint64_t base,length; };
        const uint64_t header=UserAddress(0),vectors=UserAddress(256),control=UserAddress(ControlOffset);
        Put(vectors,Vector{UserAddress(PageSize),64});
        __builtin_memset(reinterpret_cast<void*>(control),0x5a,ControlBytes+8);
        brook::LinuxMsgHdr message{};
        message.msg_iov=reinterpret_cast<decltype(message.msg_iov)>(vectors);message.msg_iovlen=1;
        message.msg_control=reinterpret_cast<void*>(control);message.msg_controllen=ControlBytes;
        Put(header,message);
        if(unmap) { g_unmapWhenChecked=control;g_unmapOffset=ControlOffset;g_afterWritableCheckHook=UnmapWhenChecked; }
        const int64_t result=brook::sys_recvmsg(StreamPair::ReceiveFd,header,0,0,0,0);
        if(unmap) {
            CHECK(result==-brook::EFAULT);
            CHECK(!InArena(control,1,Access::Read)); // the race did happen
            for(uint64_t i=0;i<ControlBytes;++i)CHECK(Get<uint8_t>(control+i)==0x5a);
            continue;
        }
        // Credentials (32 bytes with padding), then one descriptor (24).
        CHECK(result==8);
        const auto returned=Get<brook::LinuxMsgHdr>(header);
        CHECK(returned.msg_controllen==56 && returned.msg_flags==0);
        const auto credentials=Get<brook::CmsgHdr>(control);
        CHECK(credentials.cmsg_len==28 && credentials.cmsg_level==1 && credentials.cmsg_type==2);
        const auto descriptor=Get<brook::CmsgHdr>(control+32);
        CHECK(descriptor.cmsg_len==20 && descriptor.cmsg_level==1 && descriptor.cmsg_type==1);
        const int installed=Get<int>(control+48);
        CHECK(installed>=0 && installed<static_cast<int>(brook::MAX_FDS) &&
              CurrentProcess()->fds[installed].type==brook::FdType::DevNull);
        CHECK(Get<uint64_t>(control+56)==0x5a5a5a5a5a5a5a5aULL); // nothing beyond msg_controllen
    }
}

// A datagram of several parts is joined in kernel memory. That buffer was then
// sent through the path for program addresses, which refused it every time.
static void SendMsgJoinsParts() {
    Begin();
    struct Vector { uint64_t base,length; };
    const uint64_t header=UserAddress(0),vectors=UserAddress(256),name=UserAddress(512),payload=UserAddress(PageSize);
    __builtin_memcpy(reinterpret_cast<void*>(payload),"onetwo",6);
    Put(vectors,Vector{payload,3});Put(vectors+sizeof(Vector),Vector{payload+3,3});
    Put(name,Address(0x08080808,0x3500));
    brook::LinuxMsgHdr message{};
    message.msg_iov=reinterpret_cast<decltype(message.msg_iov)>(vectors);message.msg_iovlen=2;
    Put(header,message);
    CHECK(brook::sys_sendmsg(SocketFd,header,0,0,0,0)==6); // connected peer
    CHECK(g_net.sends==1 && !g_net.sentWithDestination && g_net.sentLength==6);
    message.msg_name=reinterpret_cast<void*>(name);message.msg_namelen=sizeof(brook::SockAddrIn);
    Put(header,message);
    CHECK(brook::sys_sendmsg(SocketFd,header,0,0,0,0)==6);
    CHECK(g_net.sends==2 && g_net.sentWithDestination && g_net.sentDestination.sin_addr==0x08080808);
    CHECK(__builtin_memcmp(g_net.sent,"onetwo",6)==0);
    // The program's addresses are still checked, before anything is sent.
    message.msg_namelen=sizeof(brook::SockAddrIn)-1;Put(header,message);
    CHECK(brook::sys_sendmsg(SocketFd,header,0,0,0,0)==-brook::EINVAL);
    message.msg_namelen=sizeof(brook::SockAddrIn);message.msg_name=reinterpret_cast<void*>(g_kernel.Address());Put(header,message);
    CHECK(brook::sys_sendmsg(SocketFd,header,0,0,0,0)==-brook::EFAULT);
    message.msg_name=nullptr;Put(header,message);
    Put(vectors+sizeof(Vector),Vector{g_kernel.Address(),3});
    CHECK(brook::sys_sendmsg(SocketFd,header,0,0,0,0)==-brook::EFAULT);
    // 65507 bytes is the largest datagram.
    Put(vectors,Vector{payload,32768});Put(vectors+sizeof(Vector),Vector{payload,32740});
    CHECK(brook::sys_sendmsg(SocketFd,header,0,0,0,0)==-brook::EMSGSIZE);
    CHECK(g_net.sends==2);
    Put(vectors+sizeof(Vector),Vector{payload,32739});
    CHECK(brook::sys_sendmsg(SocketFd,header,0,0,0,0)==65507 && g_net.sentLength==65507);
}

// sendmmsg and recvmmsg store each length after a call that can block. The
// entry straddles two pages so that only its msg_len can vanish.
static void MessageLengths() {
    constexpr uint64_t LengthOffset=PageSize;
    for(bool sending:{false,true})for(bool unmap:{false,true}) {
        Begin();
        const uint64_t entry=UserAddress(LengthOffset)-offsetof(brook::LinuxMMsgHdr,msg_len);
        const uint64_t vectors=UserAddress(2*PageSize),buffer=UserAddress(3*PageSize);
        struct Vector { uint64_t base,length; };
        Put(vectors,Vector{buffer,5});
        brook::LinuxMsgHdr message{};
        message.msg_iov=reinterpret_cast<decltype(message.msg_iov)>(vectors);message.msg_iovlen=1;
        Put(entry,message);
        g_net.datagramReady=true;g_net.datagramLength=5;
        if(unmap) { g_unmapWhenChecked=entry;g_unmapOffset=LengthOffset;g_afterWritableCheckHook=UnmapWhenChecked; }
        const int64_t result=sending?brook::sys_sendmmsg(SocketFd,entry,1,0,0,0):brook::sys_recvmmsg(SocketFd,entry,1,0,0,0);
        CHECK(result==(unmap?-brook::EFAULT:1));
        CHECK(Get<uint32_t>(UserAddress(LengthOffset))==(unmap?0u:5u));
    }
}

// send and write on AF_UNIX must say that the bytes belong to the program.
// The page vanishes after the check, so only a checked copy can notice.
static void SendersNameTheProgramsBuffer() {
    for(bool write:{false,true}) {
        Begin();
        StreamPair pair;
        const uint64_t payload=UserAddress(0);
        __builtin_memcpy(reinterpret_cast<void*>(payload),"payload",8);
        auto send=[&] {
            return write?brook::sys_write(StreamPair::SendFd,payload,8,0,0,0)
                        :brook::sys_sendto(StreamPair::SendFd,payload,8,0,0,0);
        };
        CHECK(send()==8);
        CHECK(!pair.sender->txPipe->empty());
        char received[8];brook::UnixFdSnap descriptors[brook::UNIX_FD_QUEUE_CAP];int count=0;
        CHECK(brook::UnixSocketReadSome(pair.receiver,true,brook::BufferOwner::Kernel,received,8,descriptors,count)==8);
        g_raceUnmapAfterCheck=true;
        CHECK(send()==-brook::EFAULT);
        CHECK(g_racedUnmaps==1 && pair.sender->txPipe->empty());
    }
}

// Option values, lengths and socketpair's two numbers go through the checked
// copies: the buffer can vanish after its check.
static void OptionAndPairResults() {
    Begin();
    StreamPair pair;
    const uint64_t value=UserAddress(0),length=UserAddress(PageSize);
    const auto pattern=[&](uint64_t address) { __builtin_memset(reinterpret_cast<void*>(address),0x5a,8); };
    Put<int32_t>(value,1);
    g_raceUnmapAfterCheck=true;
    // SO_PASSCRED has one user access now, so no check precedes the copy.
    CHECK(brook::sys_setsockopt(StreamPair::ReceiveFd,1,16,value,4,0)==0 && g_racedUnmaps==0);
    CHECK(pair.receiver->passCredentials);
    g_raceUnmapAfterCheck=false;
    CHECK(brook::sys_setsockopt(StreamPair::ReceiveFd,1,16,g_kernel.Address(),4,0)==-brook::EFAULT);

    pattern(value);Put<uint32_t>(length,4);
    g_unmapWhenChecked=value;g_unmapOffset=0;g_afterWritableCheckHook=UnmapWhenChecked;
    CHECK(brook::sys_getsockopt(StreamPair::ReceiveFd,1,16,value,length,0)==-brook::EFAULT);
    CHECK(Get<uint32_t>(value)==0x5a5a5a5a);
    Protect(0,PageSize,Access::ReadWrite);
    g_unmapWhenChecked=length;g_unmapOffset=PageSize;
    CHECK(brook::sys_getsockopt(StreamPair::ReceiveFd,1,16,value,length,0)==-brook::EFAULT);
    CHECK(Get<uint32_t>(value)==0x5a5a5a5a);
    Protect(PageSize,PageSize,Access::ReadWrite);g_afterWritableCheckHook=nullptr;
    CHECK(brook::sys_getsockopt(StreamPair::ReceiveFd,1,16,value,length,0)==0);
    CHECK(Get<uint32_t>(value)==1 && Get<uint32_t>(length)==4);

    pattern(value);
    g_raceUnmapAfterCheck=true;
    CHECK(brook::sys_socketpair(1,1,0,value,0,0)==-brook::EFAULT);
    CHECK(g_racedUnmaps==1 && Get<uint64_t>(value)==0x5a5a5a5a5a5a5a5aULL);
}

static void Names() {
    Begin();
    g_net.localIp=0x0100007f;g_net.localPort=0x5000;g_net.remoteIp=0x08080808;g_net.remotePort=0x3500;
    const uint64_t address=UserAddress(0),length=UserAddress(64);
    Put<uint32_t>(length,sizeof(brook::SockAddrIn));
    CHECK(brook::sys_getsockname(SocketFd,g_kernel.Address(),length,0,0,0)==-brook::EFAULT);
    CHECK(brook::sys_getsockname(SocketFd,address,g_kernel.Address(),0,0,0)==-brook::EFAULT);
    CHECK(brook::sys_getpeername(SocketFd,g_kernel.Address(),length,0,0,0)==-brook::EFAULT);
    CHECK(g_kernel.Intact());
    CHECK(brook::sys_getsockname(SocketFd,address,length,0,0,0)==0);
    CHECK(Get<brook::SockAddrIn>(address).sin_port==0x5000);
    Put<uint32_t>(length,2);Put<uint64_t>(address,0);
    CHECK(brook::sys_getpeername(SocketFd,address,length,0,0,0)==0);
    CHECK(Get<uint16_t>(address)==2 && Get<uint32_t>(address+4)==0);
    CHECK(Get<uint32_t>(length)==sizeof(brook::SockAddrIn));
}

static void Accept() {
    Begin();
    g_net.acceptReady=true;g_net.peer=Address(0x0a000002,0x1234);
    const uint64_t address=UserAddress(0),length=UserAddress(64);
    // addrlen 8 < 16: the old code wrote the whole address past the buffer.
    Put<uint32_t>(length,8);
    CHECK(brook::sys_accept(SocketFd,g_kernel.Address(),length,0,0,0)==-brook::EFAULT);
    CHECK(g_kernel.Intact());
    CHECK(g_net.accepts==0);
    Put<uint64_t>(address+8,0x2222222222222222ULL);
    const int64_t fd=brook::sys_accept(SocketFd,address,length,0,0,0);
    CHECK(fd>=0);
    CHECK(Get<uint32_t>(address+4)==0x0a000002);
    CHECK(Get<uint64_t>(address+8)==0x2222222222222222ULL);
    CHECK(Get<uint32_t>(length)==sizeof(brook::SockAddrIn));
}

// H-20 / L-34: SCM_RIGHTS passes the description itself. The receiver shares
// the sender's offset and status flags; FD_CLOEXEC comes from the receive call.
static void RightsShareDescription() {
    Reset();ResetProcess();auto* proc=CurrentProcess();
    auto& source=proc->fds[5];
    source.type=brook::FdType::DevNull;source.fdFlags=1;
    auto* description=Describe(source,2|0x800);
    brook::OpenFileSetOffset(description,42);
    brook::UnixFdSnap snap{};
    CHECK(brook::UnixFdSnapFrom(&source,&snap));
    CHECK(snap.file==description && description->refs==2);
    snap.fdFlags=0; // recvmsg without MSG_CMSG_CLOEXEC
    const int installed=brook::UnixFdSnapInstall(proc,&snap);
    CHECK(installed>=0 && installed!=5);
    if(installed>=0) {
        auto& received=proc->fds[installed];
        CHECK(received.file==description && received.fdFlags==0 && source.fdFlags==1);
        CHECK(brook::OpenFileOffset(received.file)==42);
        brook::OpenFileUpdateStatus(received.file,brook::OPEN_FILE_SETFL_MASK,0);
        CHECK(brook::FdStatus(&source)==2); // receiver's F_SETFL reaches the sender
    }
}

// getsockopt(IPPROTO_TCP, TCP_INFO): Linux struct tcp_info, truncated to the
// caller's length, which is written back as min(len, sizeof).
static void TcpInfo() {
    Begin();
    const uint64_t value=UserAddress(0),length=UserAddress(PageSize);
    Put<int32_t>(length,sizeof(brook::LinuxTcpInfo));
    CHECK(brook::sys_getsockopt(SocketFd,6,11,value,length,0)==-95); // UDP: EOPNOTSUPP, as ip_getsockopt
    g_net.tcp=true;
    CHECK(brook::sys_getsockopt(SocketFd,6,11,value,g_kernel.Address(),0)==-brook::EFAULT);
    CHECK(brook::sys_getsockopt(SocketFd,6,11,g_kernel.Address(),length,0)==-brook::EFAULT);
    CHECK(g_kernel.Intact());
    Put<int32_t>(length,-1);
    CHECK(brook::sys_getsockopt(SocketFd,6,11,value,length,0)==-brook::EINVAL);
    Put<int32_t>(length,1024);
    CHECK(brook::sys_getsockopt(SocketFd,6,11,value,length,0)==0);
    CHECK(Get<uint32_t>(length)==248);
    const auto info=Get<brook::LinuxTcpInfo>(value);
    CHECK(info.state==1 && info.sndMss==1400 && info.rcvMss==1460 && info.pmtu==1500);
    CHECK(info.unacked==2 && info.sndWnd==65535 && info.rcvWnd==4096 && info.bytesAcked==5000);
    CHECK(info.segsIn==7 && info.segsOut==9 && info.lastDataRecv==250 && info.ato==40000);
    CHECK((info.options&4) && (info.wscale&15)==7 && info.rtt==0);
    // A short buffer (older struct layouts) receives a prefix.
    Put<uint64_t>(value+104,0x3333333333333333ULL);
    Put<int32_t>(length,104);
    CHECK(brook::sys_getsockopt(SocketFd,6,11,value,length,0)==0);
    CHECK(Get<uint32_t>(length)==104 && Get<uint64_t>(value+104)==0x3333333333333333ULL);
    g_net.tcpState=1; // Listen
    Put<int32_t>(length,8);
    CHECK(brook::sys_getsockopt(SocketFd,6,11,value,length,0)==0 && Get<uint8_t>(value)==10);
    // Other TCP-level options remain ENOPROTOOPT.
    CHECK(brook::sys_getsockopt(SocketFd,6,1,value,length,0)==-92);
}

static void ReceiveBufferOption()
{
    Begin();
    const uint64_t value=UserAddress(0),length=UserAddress(PageSize);
    Put<int32_t>(value,1048576);
    CHECK(brook::sys_setsockopt(SocketFd,1,8,value,3,0)==-brook::EINVAL);
    CHECK(brook::sys_setsockopt(SocketFd,1,8,g_kernel.Address(),4,0)==-brook::EFAULT);
    CHECK(g_net.receiveBufferRequest==0);
    CHECK(brook::sys_setsockopt(SocketFd,1,8,value,4,0)==0);
    CHECK(g_net.receiveBufferRequest==1048576);
    Put<int32_t>(length,16);
    CHECK(brook::sys_getsockopt(SocketFd,1,8,value,length,0)==0);
    CHECK(Get<uint32_t>(length)==4 && Get<int32_t>(value)==g_net.receiveBuffer);
    Put<int32_t>(length,2);
    Put<uint32_t>(value,0xffffffff);
    CHECK(brook::sys_getsockopt(SocketFd,1,8,value,length,0)==0);
    CHECK(Get<uint32_t>(length)==2 && Get<uint32_t>(value)==0xffff0000);
}

// socketpair() with one free slot publishes neither end (no rollback that
// closes a possibly reused number) and releases both endpoints.
static void SocketpairAtFullTable() {
    Reset();ResetProcess();auto* proc=CurrentProcess();
    for(unsigned fd=0;fd<brook::MAX_FDS;++fd)proc->fds[fd].type=brook::FdType::DevNull;
    proc->fds[10].type=brook::FdType::None;
    const uint64_t out=UserAddress(0);
    CHECK(brook::sys_socketpair(1,1,0,out,0,0)==-brook::EMFILE);
    CHECK(proc->fds[10].type==brook::FdType::None);
    proc->fds[20].type=brook::FdType::None;
    CHECK(brook::sys_socketpair(1,1|0x80000,0,out,0,0)==0);
    const auto* fds=reinterpret_cast<const int32_t*>(out);
    CHECK(fds[0]==10 && fds[1]==20);
    CHECK(proc->fds[10].type==brook::FdType::UnixSocket && proc->fds[20].type==brook::FdType::UnixSocket);
    CHECK(proc->fds[10].fdFlags==1 && proc->fds[10].file && proc->fds[10].file!=proc->fds[20].file);
}

void RunSocketTests() {
    TcpInfo();
    ReceiveBufferOption();
    SocketpairAtFullTable();
    RightsShareDescription();
    Bind();
    SendTo();
    RecvFrom();
    RecvMsg();
    RecvMsgUsesTheCheckedVector();
    RecvMsgControlData();
    MessageLengths();
    SendMsgJoinsParts();
    SendersNameTheProgramsBuffer();
    OptionAndPairResults();
    Names();
    Accept();
}
