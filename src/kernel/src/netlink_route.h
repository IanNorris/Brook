#pragma once
#include <stdint.h>
#include <stddef.h>

namespace brook {
// Native-endian Linux headers; IPv4 values contain network-order bytes.
struct InterfaceView {
    uint32_t index, flags, mtu, address, netmask;
    uint16_t hardwareType;
    uint8_t mac[6];
    char name[16];
    // Default gateway (network order) on this interface, or 0.
    uint32_t gateway = 0;
    // RFC 2863 operational state (IF_OPER_*): 0 unknown, 2 down, 6 up.
    uint8_t operState = 0;
    // Address came from DHCP (route protocol 16) rather than static setup.
    bool dynamic = false;
};
struct RouteMessage { uint32_t length;uint16_t type,flags;uint32_t sequence,port; };
static_assert(sizeof(RouteMessage)==16);
struct RouteAddress { uint16_t family,pad;uint32_t port,groups; };
static_assert(sizeof(RouteAddress)==12);

// Linux rtnetlink multicast group bits (bind nl_groups). Brook publishes
// LINK, IPV4_IFADDR and IPV4_ROUTE; other subscriptions stay silent.
static constexpr uint32_t RouteGroupLink=0x1,RouteGroupIpv4Address=0x10,RouteGroupIpv4Route=0x40;
// Linux message types and flags used by the builder.
static constexpr uint16_t RouteNewLink=16,RouteDelLink=17,RouteGetLink=18,
    RouteNewAddress=20,RouteDelAddress=21,RouteGetAddress=22,
    RouteNewRoute=24,RouteDelRoute=25,RouteGetRoute=26;
static constexpr uint16_t RouteFlagRequest=1,RouteFlagMulti=2,RouteFlagDump=0x300;
// Datagram size for multi-part dumps, matching Linux NLMSG_GOODSIZE on 4 KiB
// pages. glibc getifaddrs and Chromium receive with 4096-byte buffers and
// treat MSG_TRUNC as failure, so no datagram may exceed this.
static constexpr uint32_t RouteDatagramLimit=3776;
static constexpr uint32_t RouteMaxDatagrams=32;

// Pure wire builder, also compiled into the host protocol test. No allocation,
// user access, locks, or kernel-specific headers. Failure publishes no bytes.
class RouteReply {
    uint8_t* bytes;uint32_t capacity,used=0;
    bool failed=false;
    uint32_t datagramLimit=RouteDatagramLimit;
    uint32_t boundaries[RouteMaxDatagrams]{}; // starts of completed datagrams
    uint32_t datagrams=0,datagramStart=0;
    static uint32_t align(uint32_t n){return (n+3)&~3u;}
    void append(const void* source,uint32_t n) {
        if(failed || n>capacity-used){failed=true;return;}
        const auto* p=static_cast<const uint8_t*>(source);
        for(uint32_t i=0;i<n;++i)bytes[used++]=p[i];
    }
    void zeros(uint32_t n){uint32_t z=0;while(n){uint32_t part=n<4?n:4;append(&z,part);n-=part;}}
    void attr(uint16_t type,const void* p,uint16_t n) {
        uint16_t header[2]={static_cast<uint16_t>(n+4),type};append(header,4);append(p,n);zeros(align(n)-n);
    }
    void attr8(uint16_t type,uint8_t value){attr(type,&value,1);}
    void attr32(uint16_t type,uint32_t value){attr(type,&value,4);}
    uint32_t begin(uint16_t type,uint16_t flags,uint32_t sequence,uint32_t port) {
        const uint32_t start=used;
        RouteMessage header{0,type,flags,sequence,port};append(&header,16);
        return start;
    }
    void finish(uint32_t start) {
        if(failed)return;
        uint32_t n=used-start;
        for(unsigned i=0;i<4;++i)bytes[start+i]=reinterpret_cast<uint8_t*>(&n)[i];
        // A message that pushed its datagram past the limit opens the next.
        if(start>datagramStart && used-datagramStart>datagramLimit) {
            if(datagrams>=RouteMaxDatagrams){failed=true;return;}
            boundaries[datagrams++]=datagramStart;datagramStart=start;
        }
    }
    static unsigned nameLength(const char* name){unsigned n=0;while(n<15 && name[n])++n;return n+1;}
    static uint32_t word(const uint8_t* input) {
        uint32_t result=0;
        auto* out=reinterpret_cast<uint8_t*>(&result);
        for(unsigned i=0;i<4;++i)out[i]=input[i];
        return result;
    }
    static bool sameName(const uint8_t* attribute,uint32_t length,const char* name) {
        uint32_t i=0;
        for(;i<length && i<16 && attribute[i];++i)if(static_cast<uint8_t>(name[i])!=attribute[i])return false;
        return i<16 && !name[i];
    }
    static int setupLoopback(const RouteMessage& request,const uint8_t* payload,
                             uint32_t length,bool permitted) {
        if(!permitted)return -95;
        if(request.type==RouteNewLink) {
            // IFF_UP only, for the fixed namespace-local lo interface.
            if(request.flags!=5 || length!=16 || word(payload)!=0 ||
               word(payload+4)!=1 || word(payload+8)!=1 || word(payload+12)!=1)return -22;
            return 0;
        }
        // Brook creates a private namespace with 127/8 already attached to
        // lo. Confirm that exact address setup; reject other changes.
        if((request.flags&~uint16_t{0x605}) || !(request.flags&4) ||
           length!=24 || payload[0]!=2 || payload[1]!=8 ||
           payload[2]!=128 || payload[3]!=254 || word(payload+4)!=1)return -22;
        unsigned seen=0;
        for(unsigned i=8;i<24;i+=8) {
            if(payload[i]!=8 || payload[i+1] || payload[i+3] ||
               (payload[i+2]!=1 && payload[i+2]!=2))return -22;
            const unsigned bit=1u<<payload[i+2];
            if((seen&bit) || payload[i+4]!=127 || payload[i+5] ||
               payload[i+6] || payload[i+7]!=1)return -22;
            seen|=bit;
        }
        return 0;
    }
    void errorReply(const RouteMessage& request,int32_t code,uint32_t port) {
        RouteMessage header{36,2,0x100,request.sequence,port}; // NLMSG_ERROR, capped
        const uint32_t start=used;append(&header,16);append(&code,4);append(&request,16);finish(start);
    }
    void done(uint32_t sequence,uint32_t port) {
        const uint32_t start=begin(3,RouteFlagMulti,sequence,port);int32_t status=0;append(&status,4);finish(start);
    }
    // One IPv4 route. table 254 main / 255 local; kind 1 unicast / 2 local;
    // scope 0 universe / 253 link / 254 host; protocol 2 kernel / 4 static / 16 dhcp.
    void route(uint16_t type,uint16_t flags,uint32_t sequence,uint32_t port,const InterfaceView& v,
               uint32_t destination,uint8_t prefix,uint32_t gateway,uint8_t table,uint8_t kind,
               uint8_t scope,uint8_t protocol) {
        const uint32_t start=begin(type,flags,sequence,port);
        struct Rt {uint8_t family,dst,src,tos,table,protocol,scope,type;uint32_t flags;};
        const Rt rt{2,prefix,0,0,table,protocol,scope,kind,0};
        append(&rt,sizeof(rt));attr32(15,table);           // RTA_TABLE
        if(prefix)attr(1,&destination,4);                  // RTA_DST
        if(gateway)attr(5,&gateway,4);                     // RTA_GATEWAY
        attr(7,&v.address,4);attr32(4,v.index);            // RTA_PREFSRC, RTA_OIF
        finish(start);
    }

public:
    RouteReply(void* p,uint32_t n,uint32_t limit=RouteDatagramLimit)
        :bytes(static_cast<uint8_t*>(p)),capacity(n),datagramLimit(limit?limit:RouteDatagramLimit){}
    uint32_t size()const{return failed?0:used;}
    bool ok()const{return !failed;}
    // Datagram framing of the built bytes: [offset(i), offset(i+1)) is one
    // datagram for i < datagramCount(). Every datagram holds whole messages.
    uint32_t datagramCount()const{return failed||!used?0:datagrams+1;}
    uint32_t datagramOffset(uint32_t i)const{return i<datagrams?boundaries[i]:i==datagrams?datagramStart:used;}
    static uint8_t prefixLength(uint32_t mask) {
        // Masks are stored as bytes in network order, not a host-order
        // integer. Do not count low-order bit runs.
        uint8_t prefix=0;
        for(unsigned octet=0;octet<4;++octet)
            for(int bit=7;bit>=0;--bit)if((mask>>(octet*8))&(1u<<bit))++prefix;
        return prefix;
    }

    void link(uint16_t type,uint16_t flags,uint32_t sequence,uint32_t port,const InterfaceView& v,uint32_t change=0) {
        const uint32_t start=begin(type,flags,sequence,port);
        struct Link {uint8_t family,pad;uint16_t type;int32_t index;uint32_t flags,change;};
        const Link link{0,0,v.hardwareType,static_cast<int32_t>(v.index),v.flags,change};
        append(&link,sizeof(link));attr(3,v.name,nameLength(v.name)); // IFLA_IFNAME
        attr32(13,1000);                                   // IFLA_TXQLEN
        attr8(16,v.operState);attr8(17,0);                 // IFLA_OPERSTATE, IFLA_LINKMODE
        attr32(4,v.mtu);attr32(27,0);                      // IFLA_MTU, IFLA_GROUP
        attr32(30,0);attr32(31,1);attr32(32,1);            // PROMISCUITY, NUM_TX/RX_QUEUES
        attr8(33,(v.flags&0x10000)?1:0);                   // IFLA_CARRIER
        const char* qdisc=v.hardwareType==772?"noqueue":"pfifo_fast";
        attr(6,qdisc,nameLength(qdisc));                   // IFLA_QDISC
        attr(1,v.mac,6);                                   // IFLA_ADDRESS
        uint8_t broadcast[6]={};
        if(v.flags&2)for(auto& b:broadcast)b=255;
        attr(2,broadcast,6);                               // IFLA_BROADCAST
        finish(start);
    }
    void address(uint16_t type,uint16_t flags,uint32_t sequence,uint32_t port,const InterfaceView& v) {
        const uint32_t start=begin(type,flags,sequence,port);
        const uint8_t addressFlags=v.dynamic?0:0x80;       // IFA_F_PERMANENT
        struct Address {uint8_t family,prefix,flags,scope;uint32_t index;};
        const Address value{2,prefixLength(v.netmask),addressFlags,static_cast<uint8_t>(v.hardwareType==772?254:0),v.index};
        append(&value,sizeof(value));attr(1,&v.address,4);attr(2,&v.address,4); // IFA_ADDRESS, IFA_LOCAL
        attr(3,v.name,nameLength(v.name));                 // IFA_LABEL
        if(v.flags&2){uint32_t broadcast=v.address|~v.netmask;attr(4,&broadcast,4);}
        attr32(8,addressFlags);                            // IFA_FLAGS
        struct CacheInfo {uint32_t preferred,valid,created,updated;} info{~0u,~0u,0,0};
        attr(6,&info,sizeof(info));                        // IFA_CACHEINFO: forever
        finish(start);
    }
    // Main-table routes (default, connected subnet) and/or local-table
    // routes. type is RTM_NEWROUTE or RTM_DELROUTE.
    void routes(uint16_t type,uint16_t flags,uint32_t sequence,uint32_t port,const InterfaceView& v,bool mainTable,bool localTable) {
        if(!v.address)return;
        const uint8_t prefix=prefixLength(v.netmask);
        const bool loopback=v.hardwareType==772;
        if(mainTable && !loopback) {
            if(v.gateway)route(type,flags,sequence,port,v,0,0,v.gateway,254,1,0,v.dynamic?16:4);
            if(prefix)route(type,flags,sequence,port,v,v.address&v.netmask,prefix,0,254,1,253,2);
        }
        if(localTable) {
            if(loopback && prefix<32)route(type,flags,sequence,port,v,v.address&v.netmask,prefix,0,255,2,254,2);
            route(type,flags,sequence,port,v,v.address,32,0,255,2,254,2);
        }
    }
    // Complete framing must validate before any socket queue publication.
    int build(const void* input,uint32_t length,uint32_t port,const InterfaceView* interfaces,uint32_t count,bool privateSetup=false) {
        const auto* in=static_cast<const uint8_t*>(input);
        for(uint32_t pos=0;pos<length;) {
            if(length-pos<sizeof(RouteMessage))return -22;
            RouteMessage request{};
            auto* copy=reinterpret_cast<uint8_t*>(&request);
            for(unsigned i=0;i<sizeof(request);++i)copy[i]=in[pos+i];
            if(request.length<sizeof(request) || request.length>length-pos)return -22;
            if(!(request.flags&RouteFlagRequest))return -22;
            const uint8_t* payload=in+pos+sizeof(request);
            const uint32_t payloadLength=request.length-sizeof(request);
            const bool dump=(request.flags&RouteFlagDump)==RouteFlagDump;
            const bool get=request.type==RouteGetLink || request.type==RouteGetAddress || request.type==RouteGetRoute;
            const uint8_t family=payloadLength?payload[0]:0;
            int status=0;
            const bool setup=request.type==RouteNewLink || request.type==RouteNewAddress;
            if(setup)status=setupLoopback(request,payload,payloadLength,privateSetup);
            else if(!get)status=-95;
            else if(!payloadLength)status=-22;
            else if(!dump && request.type!=RouteGetLink)status=-95; // single address/route lookups
            else if(request.type!=RouteGetLink && family!=0 && family!=2 && family!=10 && family!=17)status=-97;
            if(status || setup) {
                errorReply(request,status,port);
            } else if(!dump) {
                // RTM_GETLINK by ifi_index, else by IFLA_IFNAME (iproute2 "dev NAME").
                int32_t index=0;const uint8_t* name=nullptr;uint32_t nameBytes=0;
                if(payloadLength>=16) {
                    auto* p=reinterpret_cast<uint8_t*>(&index);for(unsigned i=0;i<4;++i)p[i]=payload[4+i];
                    for(uint32_t at=16;at+4<=payloadLength;) {
                        const uint16_t size=static_cast<uint16_t>(payload[at]|(payload[at+1]<<8));
                        const uint16_t kind=static_cast<uint16_t>((payload[at+2]|(payload[at+3]<<8))&0x3fff);
                        if(size<4 || size>payloadLength-at)break;
                        if(kind==3){name=payload+at+4;nameBytes=size-4u;}
                        at+=align(size);
                    }
                }
                const InterfaceView* found=nullptr;
                for(uint32_t i=0;i<count && !found;++i)
                    if(index>0?interfaces[i].index==static_cast<uint32_t>(index):
                       (name && sameName(name,nameBytes,interfaces[i].name)))found=&interfaces[i];
                if(!found)errorReply(request,index>0 || name?-19:-22,port);
                else link(RouteNewLink,0,request.sequence,port,*found);
            } else {
                const bool v4=family!=10 && family!=17;
                for(uint32_t i=0;i<count;++i) {
                    const auto& v=interfaces[i];
                    if(request.type==RouteGetLink)link(RouteNewLink,RouteFlagMulti,request.sequence,port,v);
                    else if(request.type==RouteGetAddress) {
                        if(v.address && family!=10)address(RouteNewAddress,RouteFlagMulti,request.sequence,port,v);
                    } else if(v4)routes(RouteNewRoute,RouteFlagMulti,request.sequence,port,v,true,false);
                }
                // Local-table routes follow every main-table route.
                if(request.type==RouteGetRoute && v4)
                    for(uint32_t i=0;i<count;++i)routes(RouteNewRoute,RouteFlagMulti,request.sequence,port,interfaces[i],false,true);
                done(request.sequence,port);
            }
            if(failed)return -105; // ENOBUFS, no truncated/missing DONE success
            const uint32_t remaining=length-pos;
            if(request.length==remaining)pos=length;
            else {const uint32_t step=align(request.length);if(step>remaining)return -22;pos+=step;}
        }
        return 0;
    }
};
}
