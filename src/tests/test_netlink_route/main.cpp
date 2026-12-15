#include <cassert>
#include <sys/socket.h>
#include <initializer_list>
#include <cstdint>
#include <cstring>
#include <cstdio>
#include <type_traits>
#include <linux/netlink.h>
#include <linux/rtnetlink.h>
#include <linux/if_link.h>
#include <linux/if_addr.h>
#include <linux/if.h>
#include <cerrno>
#include "../../kernel/src/netlink_route.h"
using brook::InterfaceView;
struct Buffer {uint64_t before=0xabcdeffedcba1234;alignas(8) uint8_t bytes[8192]{};uint64_t after=0xabcdeffedcba1234;};
using brook::RouteReply;
static_assert(std::is_same_v<decltype(&RouteReply::build),
              int (RouteReply::*)(const void*, uint32_t, uint32_t, const InterfaceView*, uint32_t, bool)>);
static_assert(std::is_same_v<decltype(&RouteReply::link),
              void (RouteReply::*)(uint16_t, uint16_t, uint32_t, uint32_t, const InterfaceView&, uint32_t)>);
static_assert(std::is_same_v<decltype(&RouteReply::address),
              void (RouteReply::*)(uint16_t, uint16_t, uint32_t, uint32_t, const InterfaceView&)>);
static_assert(std::is_same_v<decltype(&RouteReply::routes),
              void (RouteReply::*)(uint16_t, uint16_t, uint32_t, uint32_t, const InterfaceView&, bool, bool)>);

static void CheckReplyErrorsAndPadding()
{
    const InterfaceView view{2, IFF_UP, 1500, 0x0f02000a, 0x00ffffff, 1, {1,2,3,4,5,6}, "eth0"};
    Buffer output;
    std::memset(output.bytes, 0xa5, sizeof(output.bytes));

    // A malformed trailing fragment invalidates the request after the first
    // reply is built. ENOBUFS takes precedence if that reply could not fit.
    const nlmsghdr get{NLMSG_LENGTH(sizeof(rtgenmsg)), RTM_GETLINK, NLM_F_REQUEST | NLM_F_DUMP, 5, 0};
    uint8_t fragmented[sizeof(nlmsghdr) + 2]{};
    std::memcpy(fragmented, &get, sizeof(get));
    RouteReply trailing(output.bytes, sizeof(output.bytes));
    assert(trailing.build(fragmented, sizeof(fragmented), 24, &view, 1) == -EINVAL);
    assert(trailing.ok() && trailing.size() > sizeof(nlmsghdr));
    RouteReply tooShort(output.bytes, sizeof(nlmsghdr));
    assert(tooShort.build(fragmented, sizeof(fragmented), 24, &view, 1) == -ENOBUFS);
    assert(!tooShort.ok() && !tooShort.size() && !tooShort.datagramCount());

    // The pre-sized NLMSG_ERROR header is visible in the internal buffer
    // even when only the header fits. No bytes are published in that case.
    const nlmsghdr unsupported{sizeof(nlmsghdr), RTM_NEWROUTE, NLM_F_REQUEST, 6, 0};
    RouteReply shortError(output.bytes, sizeof(nlmsghdr));
    assert(shortError.build(&unsupported, sizeof(unsupported), 24, &view, 1) == -ENOBUFS);
    const auto* header = reinterpret_cast<const nlmsghdr*>(output.bytes);
    assert(!shortError.size() && header->nlmsg_len == NLMSG_LENGTH(sizeof(nlmsgerr)) &&
           header->nlmsg_type == NLMSG_ERROR && header->nlmsg_flags == NLM_F_CAPPED);

    const struct { nlmsghdr header; ifinfomsg link; } setup{
        {NLMSG_LENGTH(sizeof(ifinfomsg)), RTM_NEWLINK, NLM_F_REQUEST | NLM_F_ACK, 7, 0},
        {AF_UNSPEC, 0, 0, 1, IFF_UP, IFF_UP},
    };
    for (bool permitted : {false, true}) {
        RouteReply ack(output.bytes, sizeof(output.bytes));
        assert(ack.build(&setup, sizeof(setup), 24, &view, 1, permitted) == 0);
        const auto* error = static_cast<const nlmsgerr*>(NLMSG_DATA(header));
        assert(ack.size() == NLMSG_LENGTH(sizeof(nlmsgerr)) && header->nlmsg_type == NLMSG_ERROR);
        assert(error->error == (permitted ? 0 : -EOPNOTSUPP) && error->msg.nlmsg_seq == 7);
    }

    std::memset(output.bytes, 0xa5, sizeof(output.bytes));
    RouteReply notification(output.bytes, sizeof(output.bytes));
    notification.link(RTM_NEWLINK, 0, 0, 0, view);
    const auto* link = static_cast<const ifinfomsg*>(NLMSG_DATA(header));
    const auto* name = IFLA_RTA(link);
    assert(name->rta_type == IFLA_IFNAME && name->rta_len == RTA_LENGTH(5));
    const auto* serialized = reinterpret_cast<const uint8_t*>(name);
    for (unsigned i = name->rta_len; i < RTA_ALIGN(name->rta_len); ++i)
        assert(serialized[i] == 0);
}

int main(){
 CheckReplyErrorsAndPadding();
 InterfaceView views[2]={{1,0x49,65536,0x0100007f,0xff,772,{},"lo"},{2,3,1500,0x0f02000a,0x00ffffff,1,{1,2,3,4,5,6},"eth0"}};
 struct Request {nlmsghdr h;rtgenmsg g;} req{{NLMSG_LENGTH(sizeof(rtgenmsg)),RTM_GETLINK,NLM_F_REQUEST|NLM_F_DUMP,900,0},{AF_UNSPEC}};
 Buffer buffer;
 auto run=[&](uint32_t size=8192){brook::RouteReply reply(buffer.bytes,size);assert(reply.build(&req,req.h.nlmsg_len,123,views,2)==0);return reply.size();};
 uint32_t length=run();uint32_t remaining=length;unsigned links=0,done=0;
 for(auto* h=reinterpret_cast<nlmsghdr*>(buffer.bytes);NLMSG_OK(h,remaining);h=NLMSG_NEXT(h,remaining)){
  assert(h->nlmsg_seq==900 && h->nlmsg_pid==123 && (h->nlmsg_flags&NLM_F_MULTI));
  if(h->nlmsg_type==NLMSG_DONE){assert(*reinterpret_cast<int*>(NLMSG_DATA(h))==0);++done;continue;}
  assert(h->nlmsg_type==RTM_NEWLINK && h->nlmsg_len>=NLMSG_LENGTH(sizeof(ifinfomsg)));
  auto* link=static_cast<ifinfomsg*>(NLMSG_DATA(h));assert(link->ifi_index==static_cast<int>(++links));
  int n=IFLA_PAYLOAD(h);bool name=false,mac=false,mtu=false;
  for(auto* a=IFLA_RTA(link);RTA_OK(a,n);a=RTA_NEXT(a,n)){
   if(a->rta_type==IFLA_IFNAME){assert(!strcmp(static_cast<char*>(RTA_DATA(a)),views[links-1].name));name=true;}
   if(a->rta_type==IFLA_ADDRESS){assert(RTA_PAYLOAD(a)==6 && !memcmp(RTA_DATA(a),views[links-1].mac,6));mac=true;}
   if(a->rta_type==IFLA_MTU){assert(*static_cast<uint32_t*>(RTA_DATA(a))==views[links-1].mtu);mtu=true;}
  }assert(n==0 && name && mac && mtu);
 }assert(remaining==0 && links==2 && done==1);
 req.h.nlmsg_type=RTM_GETADDR;length=run();remaining=length;unsigned addresses=0;
 for(auto* h=reinterpret_cast<nlmsghdr*>(buffer.bytes);NLMSG_OK(h,remaining);h=NLMSG_NEXT(h,remaining)){
  if (h->nlmsg_type == NLMSG_DONE) continue;
  assert(h->nlmsg_type == RTM_NEWADDR);
  auto* a=static_cast<ifaddrmsg*>(NLMSG_DATA(h));assert(a->ifa_index==++addresses && a->ifa_family==AF_INET);
  assert(a->ifa_prefixlen==(addresses==1?8:24));assert(a->ifa_scope==(addresses==1?254:0));
 }assert(addresses==2 && !remaining);
 for(unsigned type: {RTM_NEWADDR,RTM_NEWROUTE}){req.h.nlmsg_type=type;length=run();auto* h=reinterpret_cast<nlmsghdr*>(buffer.bytes);assert(length==36 && h->nlmsg_type==NLMSG_ERROR);assert(static_cast<nlmsgerr*>(NLMSG_DATA(h))->error==-95);}
 // Route dump: main table (default via gateway, connected subnet), then the
 // local table (127/8, 127.0.0.1, the NIC address). Every route names its
 // table, output interface and preferred source.
 views[1].gateway=0x0202000a;views[1].dynamic=true;
 req.h.nlmsg_type=RTM_GETROUTE;length=run();remaining=length;
 struct Seen {unsigned table,type,scope,protocol,dstLen,dst,gateway,oif,src;} seen[8]{};unsigned routes=0;done=0;
 for(auto* h=reinterpret_cast<nlmsghdr*>(buffer.bytes);NLMSG_OK(h,remaining);h=NLMSG_NEXT(h,remaining)){
  assert(h->nlmsg_seq==900 && h->nlmsg_pid==123 && (h->nlmsg_flags&NLM_F_MULTI));
  if(h->nlmsg_type==NLMSG_DONE){++done;continue;}
  assert(h->nlmsg_type==RTM_NEWROUTE && routes<8);
  auto* r=static_cast<rtmsg*>(NLMSG_DATA(h));auto& s=seen[routes++];
  s={r->rtm_table,r->rtm_type,r->rtm_scope,r->rtm_protocol,r->rtm_dst_len,0,0,0,0};
  int n=RTM_PAYLOAD(h);unsigned table=0;
  for(auto* a=RTM_RTA(r);RTA_OK(a,n);a=RTA_NEXT(a,n)){
   const uint32_t value=*static_cast<uint32_t*>(RTA_DATA(a));
   if(a->rta_type==RTA_TABLE)table=value;
   if(a->rta_type==RTA_DST)s.dst=value;
   if(a->rta_type==RTA_GATEWAY)s.gateway=value;
   if(a->rta_type==RTA_OIF)s.oif=value;
   if(a->rta_type==RTA_PREFSRC)s.src=value;
  }assert(!n && table==s.table && s.oif && s.src);
 }assert(!remaining && done==1 && routes==5);
 assert(seen[0].table==RT_TABLE_MAIN && !seen[0].dstLen && seen[0].gateway==0x0202000a && seen[0].oif==2 && seen[0].protocol==RTPROT_DHCP && seen[0].scope==RT_SCOPE_UNIVERSE);
 assert(seen[1].table==RT_TABLE_MAIN && seen[1].dstLen==24 && seen[1].dst==0x0002000a && seen[1].scope==RT_SCOPE_LINK && seen[1].protocol==RTPROT_KERNEL && seen[1].src==0x0f02000a);
 assert(seen[2].table==RT_TABLE_LOCAL && seen[2].type==RTN_LOCAL && seen[2].dstLen==8 && seen[2].dst==0x0000007f && seen[2].oif==1);
 assert(seen[3].table==RT_TABLE_LOCAL && seen[3].dstLen==32 && seen[3].dst==0x0100007f && seen[3].scope==RT_SCOPE_HOST);
 assert(seen[4].table==RT_TABLE_LOCAL && seen[4].dstLen==32 && seen[4].dst==0x0f02000a && seen[4].oif==2);
 // IPv6 dumps are empty but well formed; unknown families are refused.
 for(unsigned type: {RTM_GETADDR,RTM_GETROUTE}){
  req.h.nlmsg_type=type;req.g.rtgen_family=AF_INET6;length=run();auto* h=reinterpret_cast<nlmsghdr*>(buffer.bytes);
  assert(length==20 && h->nlmsg_type==NLMSG_DONE);
  req.g.rtgen_family=99;length=run();assert(length==36 && h->nlmsg_type==NLMSG_ERROR && static_cast<nlmsgerr*>(NLMSG_DATA(h))->error==-EAFNOSUPPORT);
  req.g.rtgen_family=AF_UNSPEC;
 }
 // Single RTM_GETLINK by index and by IFLA_IFNAME (iproute2 "dev NAME").
 {struct Get {nlmsghdr h;ifinfomsg i;rtattr a;char name[8];} get{};
  get.h={sizeof(get),RTM_GETLINK,NLM_F_REQUEST,7,0};get.i.ifi_index=2;
  get.h.nlmsg_len=NLMSG_LENGTH(sizeof(ifinfomsg));
  brook::RouteReply reply(buffer.bytes,8192);assert(reply.build(&get,get.h.nlmsg_len,123,views,2)==0);
  auto* h=reinterpret_cast<nlmsghdr*>(buffer.bytes);assert(h->nlmsg_type==RTM_NEWLINK && !(h->nlmsg_flags&NLM_F_MULTI) && reply.size()==h->nlmsg_len);
  assert(static_cast<ifinfomsg*>(NLMSG_DATA(h))->ifi_index==2);
  get.i.ifi_index=0;get.a.rta_type=IFLA_IFNAME;get.a.rta_len=RTA_LENGTH(3);memcpy(get.name,"lo",3);get.h.nlmsg_len=sizeof(get);
  brook::RouteReply byName(buffer.bytes,8192);assert(byName.build(&get,get.h.nlmsg_len,123,views,2)==0);
  assert(h->nlmsg_type==RTM_NEWLINK && static_cast<ifinfomsg*>(NLMSG_DATA(h))->ifi_index==1);
  get.i.ifi_index=9;brook::RouteReply missing(buffer.bytes,8192);assert(missing.build(&get,get.h.nlmsg_len,123,views,2)==0);
  assert(h->nlmsg_type==NLMSG_ERROR && static_cast<nlmsgerr*>(NLMSG_DATA(h))->error==-ENODEV);
 }
 // Link attributes Chromium's AddressTrackerLinux and ip(8) read.
 views[1].flags=IFF_UP|IFF_BROADCAST|IFF_MULTICAST|IFF_RUNNING|IFF_LOWER_UP;views[1].operState=IF_OPER_UP;
 req.h.nlmsg_type=RTM_GETLINK;length=run();remaining=length;
 {auto* h=reinterpret_cast<nlmsghdr*>(buffer.bytes);h=NLMSG_NEXT(h,remaining);
  auto* link=static_cast<ifinfomsg*>(NLMSG_DATA(h));assert(link->ifi_index==2 && (link->ifi_flags&IFF_LOWER_UP) && (link->ifi_flags&IFF_RUNNING));
  int n=IFLA_PAYLOAD(h);unsigned operstate=0,carrier=9;
  for(auto* a=IFLA_RTA(link);RTA_OK(a,n);a=RTA_NEXT(a,n)){
   if(a->rta_type==IFLA_OPERSTATE)operstate=*static_cast<uint8_t*>(RTA_DATA(a));
   if(a->rta_type==IFLA_CARRIER)carrier=*static_cast<uint8_t*>(RTA_DATA(a));
  }assert(operstate==IF_OPER_UP && carrier==1);
 }
 // Large dumps split into whole-message datagrams no larger than the limit.
 {brook::RouteReply reply(buffer.bytes,8192,256);assert(reply.build(&req,req.h.nlmsg_len,123,views,2)==0);
  assert(reply.datagramCount()>=2);unsigned messages=0,doneSeen=0;
  for(uint32_t i=0;i<reply.datagramCount();++i){
   const uint32_t start=reply.datagramOffset(i),end=reply.datagramOffset(i+1);assert(end>start && end<=reply.size());
   uint32_t left=end-start;
   for(auto* h=reinterpret_cast<nlmsghdr*>(buffer.bytes+start);NLMSG_OK(h,left);h=NLMSG_NEXT(h,left)){++messages;if(h->nlmsg_type==NLMSG_DONE)++doneSeen;}
   assert(!left);
  }assert(messages==3 && doneSeen==1 && reply.datagramOffset(reply.datagramCount())==reply.size());
 }
 // Notification encoding used by the kernel monitor (pid 0, seq 0).
 {brook::RouteReply reply(buffer.bytes,8192);reply.address(RTM_NEWADDR,0,0,0,views[1]);
  auto* h=reinterpret_cast<nlmsghdr*>(buffer.bytes);assert(reply.size()==h->nlmsg_len && h->nlmsg_type==RTM_NEWADDR && !h->nlmsg_pid && !h->nlmsg_seq);
  auto* a=static_cast<ifaddrmsg*>(NLMSG_DATA(h));assert(a->ifa_index==2 && a->ifa_prefixlen==24 && !(a->ifa_flags&IFA_F_PERMANENT));
  int n=IFA_PAYLOAD(h);bool local=false,label=false;
  for(auto* r=IFA_RTA(a);RTA_OK(r,n);r=RTA_NEXT(r,n)){
   if(r->rta_type==IFA_LOCAL)local=*static_cast<uint32_t*>(RTA_DATA(r))==0x0f02000a;
   if(r->rta_type==IFA_LABEL)label=!strcmp(static_cast<char*>(RTA_DATA(r)),"eth0");
  }assert(local && label);
 }
 req.g.rtgen_family=AF_UNSPEC;
 req.h.nlmsg_type=RTM_GETLINK;req.h.nlmsg_len=15;{brook::RouteReply reply(buffer.bytes,8192);assert(reply.build(&req,17,123,views,2)==-22);}
 req.h.nlmsg_len=17;{brook::RouteReply reply(buffer.bytes,16);assert(reply.build(&req,17,123,views,2)==-105 && !reply.size());}
 // Bounded random framing and unaligned input exercise validation without
 // trusting any length from a sender. Guard words must survive every case.
 uint32_t state=90210;uint8_t input[128];
 for(unsigned trial=0;trial<20000;++trial){for(auto& b:input){state^=state<<13;state^=state>>17;state^=state<<5;b=state;}
  uint32_t n=state%sizeof(input);brook::RouteReply reply(buffer.bytes,8192);reply.build(input,n,123,views,2);
  assert(buffer.before==0xabcdeffedcba1234 && buffer.after==0xabcdeffedcba1234);
 }
 puts("netlink route wire checks passed");
}
