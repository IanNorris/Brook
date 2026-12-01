#include <cassert>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <cstdlib>
#include <atomic>
#include <thread>
#include <mutex>
#include <condition_variable>
#include <unordered_set>
#include "../../kernel/src/spinlock.h"
#include "../../kernel/src/socket_identity.h"
#include "../../kernel/src/netlink_route.h"
#include "../../kernel/src/udev_event.h"
namespace brook {
struct Process {uint32_t tgid=101,refs=1;uint64_t network=0;bool netAdmin=false;uint64_t wakeupTick=0;std::mutex mutex;std::condition_variable changed;bool wake=false;std::atomic<bool> signal{false};};
thread_local Process* current;
Process* ProcessCurrent(){assert(current);return current;}
struct UserNamespace {};
uint64_t ProcessNetworkScope(Process* p){return p->network;}
UserNamespace* ProcessUserNamespaceAcquire(Process*){return nullptr;}
void UserNamespaceRelease(UserNamespace*){}
bool ProcessCapable(Process* p,UserNamespace*,unsigned capability){return p->netAdmin && capability==12;}
void ProcessRef(Process* p){__atomic_add_fetch(&p->refs,1,__ATOMIC_RELAXED);}
void ProcessUnref(Process* p){assert(__atomic_fetch_sub(&p->refs,1,__ATOMIC_RELAXED)>1);}
void WakeProcess(Process* p){std::lock_guard<std::mutex> held(p->mutex);p->wake=true;p->changed.notify_all();}
void SchedulerBlockInterruptible(Process* p){std::unique_lock<std::mutex> held(p->mutex);assert(p->changed.wait_for(held,std::chrono::seconds(2),[&]{return p->wake;}));p->wake=false;}
bool HasPendingSignals(){return current->signal.load();}
uint64_t ApicTickCount(){return 0;}
struct KernelOperationGuard {explicit KernelOperationGuard(Process*){}};
std::mutex heapLock;std::unordered_set<void*> allocated;std::atomic<bool> failAllocation{false};
void* kmalloc(uint64_t n){if(failAllocation.exchange(false))return nullptr;void* p=malloc(n);assert(p);std::lock_guard<std::mutex> held(heapLock);assert(allocated.insert(p).second);return p;}
void kfree(void* p){if(!p)return;{std::lock_guard<std::mutex> held(heapLock);assert(allocated.erase(p)==1);}free(p);}
SpinLock* watchedLock=nullptr;
void checkUserCopy(){if(watchedLock){assert(SpinLockTryAcquire(watchedLock));SpinLockRelease(watchedLock);}}
bool CopyFromUser(void* dst,uint64_t src,uint64_t n){checkUserCopy();if(n && !src)return false;memcpy(dst,reinterpret_cast<void*>(src),n);return true;}
bool CopyToUser(uint64_t dst,const void* src,uint64_t n){checkUserCopy();if(n && !dst)return false;memcpy(reinterpret_cast<void*>(dst),src,n);return true;}
bool UserBufferWritable(uint64_t p,uint64_t n){checkUserCopy();return !n || p;}
uint32_t NetInterfaceViews(InterfaceView* out,uint32_t capacity,uint64_t){assert(capacity);out[0]={1,0x49,65536,0x0100007f,0xff,772,{},"lo"};return 1;}
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-function"
#include "../../kernel/src/syscall_netlink.inc"
#pragma GCC diagnostic pop
NetlinkSocket* make(){auto* s=static_cast<NetlinkSocket*>(kmalloc(sizeof(NetlinkSocket)));*s=NetlinkSocket{};SpinLockAcquire(&g_netlinkRegistryLock);s->next=g_netlinkSockets;g_netlinkSockets=s;SpinLockRelease(&g_netlinkRegistryLock);return s;}
}
int main(){using namespace brook;Process process;current=&process;
 auto* socket=make();auto* other=make();assert(!NetlinkBind(socket,500));assert(NetlinkBind(other,500)==-98);assert(!NetlinkBind(other,0));assert(other->port!=socket->port);
 struct Request {RouteMessage h;uint8_t family;} request{{17,18,0x301,88,0},0};
 auto send=[&]{return NetlinkSend(socket,reinterpret_cast<uint64_t>(&request),17,0);};
 uint8_t bytes[8192];uint32_t full=0;
 assert(NetlinkReceive(socket,bytes,sizeof(bytes),0x40,full)==-EAGAIN);
 watchedLock=&socket->lock;assert(send()==17);assert(NetlinkReady(socket,1|4)==5);
 uint32_t firstSize=NetlinkAvailable(socket);assert(firstSize>7);
 assert(NetlinkReceive(socket,bytes,7,2,full)==7 && full==firstSize && NetlinkAvailable(socket)==firstSize);
 assert(NetlinkReceive(socket,bytes,7,0,full)==7 && !NetlinkAvailable(socket));watchedLock=nullptr;
 assert(NetlinkReady(socket,1|4)==4);
 // Account actual allocation size, including short error replies. Failed
 // admission leaves the prior queue intact and frees both staging buffers.
 request.h.type=24;unsigned accepted=0;
 while(send()==17)++accepted;
 assert(accepted==65536/sizeof(NetlinkPacket) && socket->queued==accepted*sizeof(NetlinkPacket));
 const size_t live=allocated.size();assert(send()==-105 && allocated.size()==live);
 socket->receiveLimit=1;assert(send()==-105);socket->receiveLimit=65536;
 while(NetlinkReceive(socket,bytes,sizeof(bytes),0x40,full)>=0){}assert(!socket->queued);
 failAllocation=true;assert(send()==-ENOMEM && !socket->head);
 request.h.type=18;
 // A poll registration owns both task and endpoint refs; dropping a descriptor
 // alias cannot free it. Notification before the blocking call stays pending.
 {NetlinkWaitGroup wait;assert(wait.add(socket,&process));assert(wait.add(socket,&process));assert(socket->refs==2 && process.refs==2);
  assert(send()==17);SchedulerBlockInterruptible(&process);assert(NetlinkReceive(socket,bytes,sizeof(bytes),0,full)>0);
 }assert(socket->refs==1 && process.refs==1 && !socket->waiters);
 // Receive's own registration closes arrival-before-block and unwinds on a
 // signal. Hold one explicit alias while a reader is blocked.
 NetlinkRef(socket);std::thread writer([&]{current=&process;std::this_thread::sleep_for(std::chrono::milliseconds(20));assert(send()==17);});
 assert(NetlinkReceive(socket,bytes,sizeof(bytes),0,full)>0);writer.join();NetlinkUnref(socket);assert(socket->refs==1 && process.refs==1 && !socket->waiters);
 std::thread interrupt([&]{std::this_thread::sleep_for(std::chrono::milliseconds(20));process.signal=true;WakeProcess(&process);});
 assert(NetlinkReceive(socket,bytes,sizeof(bytes),0,full)==-EINTR);interrupt.join();process.signal=false;assert(!socket->waiters && process.refs==1);
 assert(NetlinkSend(socket,reinterpret_cast<uint64_t>(&request),16,0)==-EINVAL);
 // Only the same private network's administrator can confirm lo setup.
 auto* scoped=make();scoped->networkScope=17;assert(!NetlinkBind(scoped,500));
 struct LoopbackLink {RouteMessage h;uint32_t family,index,flags,change;};
 LoopbackLink up{{32,16,5,99,500},0,1,1,1};
 auto setup=[&](NetlinkSocket* endpoint,int expected) {
     assert(NetlinkSend(endpoint,reinterpret_cast<uint64_t>(&up),sizeof(up),0)==sizeof(up));
     assert(NetlinkReceive(endpoint,bytes,sizeof(bytes),0,full)==36);
     int error;memcpy(&error,bytes+16,sizeof(error));assert(error==expected);
 };
 setup(socket,-95);
 process.network=17;setup(scoped,-95);
 process.netAdmin=true;setup(scoped,0);
 up.index=2;setup(scoped,-22);
 process.network=18;setup(scoped,-95);
 NetlinkUnref(scoped);
 // The udev multicast path is kernel-only and limited to the initial netns.
 auto* monitor = make();
 monitor->protocol = UdevProtocol;
 assert(!NetlinkBind(monitor, 500, false, UdevGroup));
 auto* privateMonitor = make();
 privateMonitor->protocol = UdevProtocol;
 privateMonitor->networkScope = 1;
 assert(!NetlinkBind(privateMonitor, 500, false, UdevGroup));
 UdevEventHeader event;
 event.subsystemHash = __builtin_bswap32(UdevStringHash("hidraw"));
 assert(UdevStringHash("hidraw") != UdevStringHash("drm"));
 UdevFilterInsn filter[] = {
     {0x20, 0, 0, 24},
     {0x15, 0, 1, UdevStringHash("hidraw")},
     {0x06, 0, 0, 0xffffffff},
     {0x06, 0, 0, 0},
 };
 assert(UdevValidateFilter(filter, 4));
 filter[1].no = 3;
 assert(!UdevValidateFilter(filter, 4));
 filter[1].no = 1;
 monitor->filter = static_cast<UdevFilterInsn*>(kmalloc(sizeof(filter)));
 memcpy(monitor->filter, filter, sizeof(filter));
 monitor->filterCount = 4;
 assert(NetlinkSend(monitor, reinterpret_cast<uint64_t>(&event), sizeof(event), 0) == -95);
 NetlinkPublishUdev(&event, sizeof(event));
 assert(NetlinkReceive(monitor, bytes, sizeof(bytes), 0x40, full) == sizeof(event));
 assert(!memcmp(bytes, &event, sizeof(event)));
 assert(!NetlinkAvailable(privateMonitor));
 event.subsystemHash = __builtin_bswap32(UdevStringHash("drm"));
 NetlinkPublishUdev(&event, sizeof(event));
 assert(!NetlinkAvailable(monitor));
 NetlinkUnref(monitor);
 NetlinkUnref(privateMonitor);
 // Route notifications reach only initial-network sockets subscribed to a
 // matching group, record the group as the source, and a full receiver
 // reports ENOBUFS once before its queued data.
 {
  auto* listener=make();assert(!NetlinkBind(listener,0,false,RouteGroupLink|RouteGroupIpv4Address));
  auto* silent=make();assert(!NetlinkBind(silent,0,false,RouteGroupIpv4Route));
  auto* scopedListener=make();scopedListener->networkScope=3;assert(!NetlinkBind(scopedListener,0,false,RouteGroupIpv4Address));
  assert(NetlinkRouteListeners()==2);
  InterfaceView eth{2,0x11043,1500,0x0f02000a,0x00ffffff,1,{1,2,3,4,5,6},"eth0"};
  uint8_t built[4096];RouteReply note(built,sizeof(built));note.address(RouteNewAddress,0,0,0,eth);
  NetlinkPublishRoute(RouteGroupIpv4Address,note,built);
  uint32_t groups=0;
  assert(NetlinkReceive(listener,bytes,sizeof(bytes),0x40,full,&groups)==static_cast<int64_t>(note.size()) && groups==RouteGroupIpv4Address);
  assert(!memcmp(bytes,built,note.size()));
  assert(!NetlinkAvailable(silent) && !NetlinkAvailable(scopedListener));
  listener->receiveLimit=sizeof(NetlinkPacket);
  NetlinkPublishRoute(RouteGroupLink,note,built);NetlinkPublishRoute(RouteGroupLink,note,built);
  assert(NetlinkReceive(listener,bytes,sizeof(bytes),0x40,full)==-105);
  assert(NetlinkReceive(listener,bytes,sizeof(bytes),0x40,full,&groups)>0 && groups==RouteGroupLink);
  assert(NetlinkReceive(listener,bytes,sizeof(bytes),0x40,full)==-EAGAIN);
  NetlinkUnref(listener);NetlinkUnref(silent);NetlinkUnref(scopedListener);
 }
 NetlinkUnref(socket);auto* replacement=make();assert(!NetlinkBind(replacement,500) && replacement->port==500);NetlinkUnref(replacement);NetlinkUnref(other);assert(!g_netlinkSockets && allocated.empty());
 puts("netlink endpoint ownership, queue pressure, readiness, signal and alias checks passed");
}
