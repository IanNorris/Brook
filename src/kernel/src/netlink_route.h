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
    static constexpr uint32_t NetlinkAlignment = 4;
    static constexpr uint32_t AttributeHeaderBytes = 2 * sizeof(uint16_t);
    static constexpr uint16_t AttributeTypeMask = 0x3fff;
    static constexpr uint16_t ErrorMessage = 2, DoneMessage = 3, CappedError = 0x100;
    static constexpr uint16_t InterfaceNameAttribute = 3;
    static constexpr uint16_t RouteDestinationAttribute = 1, RouteOutputInterfaceAttribute = 4,
        RouteGatewayAttribute = 5, RoutePreferredSourceAttribute = 7, RouteTableAttribute = 15;
    static constexpr uint32_t LinkMessageBytes = 16, LinkIndexOffset = 4;
    static constexpr uint8_t UnspecifiedFamily = 0, Ipv4Family = 2, Ipv6Family = 10, PacketFamily = 17;
    static constexpr int InvalidRequest = -22, NoDevice = -19, UnsupportedRequest = -95,
        UnsupportedFamily = -97, NoBufferSpace = -105;

    struct RequestView {
        RouteMessage header;
        const uint8_t* payload;
        uint32_t payloadBytes;
    };
    struct LinkSelector {
        int32_t index;
        const uint8_t* name;
        uint32_t nameBytes;
    };

    uint8_t* bytes;uint32_t capacity,used=0;
    bool failed=false;
    uint32_t datagramLimit=RouteDatagramLimit;
    uint32_t boundaries[RouteMaxDatagrams]{}; // starts of completed datagrams
    uint32_t datagrams=0,datagramStart=0;
    static uint32_t alignNetlink(uint32_t size) {
        return (size + NetlinkAlignment - 1) & ~(NetlinkAlignment - 1);
    }
    void append(const void* source,uint32_t n) {
        if(failed || n>capacity-used){failed=true;return;}
        const auto* p=static_cast<const uint8_t*>(source);
        for(uint32_t i=0;i<n;++i)bytes[used++]=p[i];
    }
    void appendAttributeHeader(uint16_t type, uint16_t payloadBytes) {
        const uint16_t header[] = {static_cast<uint16_t>(payloadBytes + AttributeHeaderBytes), type};
        append(header, sizeof(header));
    }
    void appendAttributePadding(uint16_t payloadBytes) {
        const uint32_t padding = alignNetlink(payloadBytes) - payloadBytes;
        const uint32_t zero = 0;
        if (padding) append(&zero, padding);
    }
    void appendAttribute(uint16_t type, const void* source, uint16_t payloadBytes) {
        appendAttributeHeader(type, payloadBytes);
        append(source, payloadBytes);
        appendAttributePadding(payloadBytes);
    }
    void attribute8(uint16_t type, uint8_t value) { appendAttribute(type, &value, sizeof(value)); }
    void attribute32(uint16_t type, uint32_t value) { appendAttribute(type, &value, sizeof(value)); }

    uint32_t beginMessage(uint16_t type, uint16_t flags, uint32_t sequence, uint32_t port) {
        const uint32_t start = used;
        const RouteMessage header{0, type, flags, sequence, port};
        append(&header, sizeof(header));
        return start;
    }
    void finishMessage(uint32_t start) {
        if (failed) return;
        const uint32_t length = used - start;
        const auto* encoded = reinterpret_cast<const uint8_t*>(&length);
        for (unsigned i = 0; i < sizeof(length); ++i) bytes[start + i] = encoded[i];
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
        if(!permitted)return UnsupportedRequest;
        if(request.type==RouteNewLink) {
            // IFF_UP only, for the fixed namespace-local lo interface.
            if(request.flags!=5 || length!=16 || word(payload)!=0 ||
               word(payload+4)!=1 || word(payload+8)!=1 || word(payload+12)!=1)return InvalidRequest;
            return 0;
        }
        // Brook creates a private namespace with 127/8 already attached to
        // lo. Confirm that exact address setup; reject other changes.
        if((request.flags&~uint16_t{0x605}) || !(request.flags&4) ||
           length!=24 || payload[0]!=2 || payload[1]!=8 ||
           payload[2]!=128 || payload[3]!=254 || word(payload+4)!=1)return InvalidRequest;
        unsigned seen=0;
        for(unsigned i=8;i<24;i+=8) {
            if(payload[i]!=8 || payload[i+1] || payload[i+3] ||
               (payload[i+2]!=1 && payload[i+2]!=2))return InvalidRequest;
            const unsigned bit=1u<<payload[i+2];
            if((seen&bit) || payload[i+4]!=127 || payload[i+5] ||
               payload[i+6] || payload[i+7]!=1)return InvalidRequest;
            seen|=bit;
        }
        return 0;
    }
    void errorReply(const RouteMessage& request, int32_t code, uint32_t port) {
        // A short buffer can leave just the already-sized error header.
        constexpr uint32_t ErrorBytes = sizeof(RouteMessage) * 2 + sizeof(code);
        const RouteMessage header{ErrorBytes, ErrorMessage, CappedError, request.sequence, port};
        const uint32_t start = used;
        append(&header, sizeof(header));
        append(&code, sizeof(code));
        append(&request, sizeof(request));
        finishMessage(start);
    }
    void done(uint32_t sequence, uint32_t port) {
        const uint32_t start = beginMessage(DoneMessage, RouteFlagMulti, sequence, port);
        const int32_t status = 0;
        append(&status, sizeof(status));
        finishMessage(start);
    }
    // One IPv4 route. table 254 main / 255 local; kind 1 unicast / 2 local;
    // scope 0 universe / 253 link / 254 host; protocol 2 kernel / 4 static / 16 dhcp.
    void route(uint16_t type,uint16_t flags,uint32_t sequence,uint32_t port,const InterfaceView& v,
               uint32_t destination,uint8_t prefix,uint32_t gateway,uint8_t table,uint8_t kind,
               uint8_t scope,uint8_t protocol) {
        const uint32_t start = beginMessage(type, flags, sequence, port);
        struct Rt {uint8_t family,dst,src,tos,table,protocol,scope,type;uint32_t flags;};
        const Rt rt{Ipv4Family, prefix, 0, 0, table, protocol, scope, kind, 0};
        append(&rt, sizeof(rt));
        attribute32(RouteTableAttribute, table);
        if (prefix) appendAttribute(RouteDestinationAttribute, &destination, sizeof(destination));
        if (gateway) appendAttribute(RouteGatewayAttribute, &gateway, sizeof(gateway));
        appendAttribute(RoutePreferredSourceAttribute, &v.address, sizeof(v.address));
        attribute32(RouteOutputInterfaceAttribute, v.index);
        finishMessage(start);
    }

    static bool readRequest(const uint8_t* input, uint32_t remaining, RequestView& request) {
        if (remaining < sizeof(RouteMessage)) return false;
        auto* encoded = reinterpret_cast<uint8_t*>(&request.header);
        for (unsigned i = 0; i < sizeof(request.header); ++i) encoded[i] = input[i];
        const uint32_t messageBytes = request.header.length;
        if (messageBytes < sizeof(request.header) || messageBytes > remaining ||
            !(request.header.flags & RouteFlagRequest)) return false;
        request.payload = input + sizeof(request.header);
        request.payloadBytes = messageBytes - sizeof(request.header);
        return true;
    }

    static int queryStatus(const RequestView& request, bool dump, uint8_t family) {
        const uint16_t type = request.header.type;
        if (type != RouteGetLink && type != RouteGetAddress && type != RouteGetRoute)
            return UnsupportedRequest;
        if (!request.payloadBytes) return InvalidRequest;
        if (!dump && type != RouteGetLink) return UnsupportedRequest;
        if (type != RouteGetLink && family != UnspecifiedFamily && family != Ipv4Family &&
            family != Ipv6Family && family != PacketFamily) return UnsupportedFamily;
        return 0;
    }

    static LinkSelector readLinkSelector(const uint8_t* payload, uint32_t payloadBytes) {
        LinkSelector selector{};
        if (payloadBytes < LinkMessageBytes) return selector;
        auto* index = reinterpret_cast<uint8_t*>(&selector.index);
        for (unsigned i = 0; i < sizeof(selector.index); ++i) index[i] = payload[LinkIndexOffset + i];
        for (uint32_t at = LinkMessageBytes; at + AttributeHeaderBytes <= payloadBytes;) {
            const auto* attribute = payload + at;
            const uint16_t size = static_cast<uint16_t>(attribute[0] | (attribute[1] << 8));
            const uint16_t type = static_cast<uint16_t>((attribute[2] | (attribute[3] << 8)) & AttributeTypeMask);
            if (size < AttributeHeaderBytes || size > payloadBytes - at) break;
            if (type == InterfaceNameAttribute) {
                selector.name = attribute + AttributeHeaderBytes;
                selector.nameBytes = size - AttributeHeaderBytes;
            }
            at += alignNetlink(size);
        }
        return selector;
    }

    void replyToLinkQuery(const RequestView& request, uint32_t port,
                          const InterfaceView* interfaces, uint32_t count) {
        // iproute2 can select by index or by IFLA_IFNAME.
        const LinkSelector selector = readLinkSelector(request.payload, request.payloadBytes);
        for (uint32_t i = 0; i < count; ++i) {
            const auto& view = interfaces[i];
            const bool matches = selector.index > 0 ? view.index == static_cast<uint32_t>(selector.index) :
                (selector.name && sameName(selector.name, selector.nameBytes, view.name));
            if (matches) {
                link(RouteNewLink, 0, request.header.sequence, port, view);
                return;
            }
        }
        errorReply(request.header, selector.index > 0 || selector.name ? NoDevice : InvalidRequest, port);
    }

    void replyToDump(const RouteMessage& request, uint32_t port, uint8_t family,
                     const InterfaceView* interfaces, uint32_t count) {
        const bool ipv4Routes = family != Ipv6Family && family != PacketFamily;
        for (uint32_t i = 0; i < count; ++i) {
            const auto& view = interfaces[i];
            if (request.type == RouteGetLink) link(RouteNewLink, RouteFlagMulti, request.sequence, port, view);
            else if (request.type == RouteGetAddress) {
                if (view.address && family != Ipv6Family)
                    address(RouteNewAddress, RouteFlagMulti, request.sequence, port, view);
            } else if (ipv4Routes) routes(RouteNewRoute, RouteFlagMulti, request.sequence, port, view, true, false);
        }
        // Local-table routes follow every main-table route.
        if (request.type == RouteGetRoute && ipv4Routes)
            for (uint32_t i = 0; i < count; ++i)
                routes(RouteNewRoute, RouteFlagMulti, request.sequence, port, interfaces[i], false, true);
        done(request.sequence, port);
    }

    void replyToRequest(const RequestView& request, uint32_t port,
                        const InterfaceView* interfaces, uint32_t count, bool privateSetup) {
        const RouteMessage& header = request.header;
        if (header.type == RouteNewLink || header.type == RouteNewAddress) {
            errorReply(header, setupLoopback(header, request.payload, request.payloadBytes, privateSetup), port);
            return;
        }
        const bool dump = (header.flags & RouteFlagDump) == RouteFlagDump;
        const uint8_t family = request.payloadBytes ? request.payload[0] : UnspecifiedFamily;
        const int status = queryStatus(request, dump, family);
        if (status) errorReply(header, status, port);
        else if (!dump) replyToLinkQuery(request, port, interfaces, count);
        else replyToDump(header, port, family, interfaces, count);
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
        const uint32_t start=beginMessage(type,flags,sequence,port);
        struct Link {uint8_t family,pad;uint16_t type;int32_t index;uint32_t flags,change;};
        const Link link{0,0,v.hardwareType,static_cast<int32_t>(v.index),v.flags,change};
        append(&link,sizeof(link));appendAttribute(InterfaceNameAttribute,v.name,nameLength(v.name));
        attribute32(13,1000);                                   // IFLA_TXQLEN
        attribute8(16,v.operState);attribute8(17,0);                 // IFLA_OPERSTATE, IFLA_LINKMODE
        attribute32(4,v.mtu);attribute32(27,0);                      // IFLA_MTU, IFLA_GROUP
        attribute32(30,0);attribute32(31,1);attribute32(32,1);            // PROMISCUITY, NUM_TX/RX_QUEUES
        attribute8(33,(v.flags&0x10000)?1:0);                   // IFLA_CARRIER
        const char* qdisc=v.hardwareType==772?"noqueue":"pfifo_fast";
        appendAttribute(6,qdisc,nameLength(qdisc));                   // IFLA_QDISC
        appendAttribute(1,v.mac,6);                                   // IFLA_ADDRESS
        uint8_t broadcast[6]={};
        if(v.flags&2)for(auto& b:broadcast)b=255;
        appendAttribute(2,broadcast,6);                               // IFLA_BROADCAST
        finishMessage(start);
    }
    void address(uint16_t type,uint16_t flags,uint32_t sequence,uint32_t port,const InterfaceView& v) {
        const uint32_t start=beginMessage(type,flags,sequence,port);
        const uint8_t addressFlags=v.dynamic?0:0x80;       // IFA_F_PERMANENT
        struct Address {uint8_t family,prefix,flags,scope;uint32_t index;};
        const Address value{Ipv4Family,prefixLength(v.netmask),addressFlags,static_cast<uint8_t>(v.hardwareType==772?254:0),v.index};
        append(&value,sizeof(value));appendAttribute(1,&v.address,4);appendAttribute(2,&v.address,4); // IFA_ADDRESS, IFA_LOCAL
        appendAttribute(3,v.name,nameLength(v.name));                 // IFA_LABEL
        if(v.flags&2){uint32_t broadcast=v.address|~v.netmask;appendAttribute(4,&broadcast,4);}
        attribute32(8,addressFlags);                            // IFA_FLAGS
        struct CacheInfo {uint32_t preferred,valid,created,updated;} info{~0u,~0u,0,0};
        appendAttribute(6,&info,sizeof(info));                        // IFA_CACHEINFO: forever
        finishMessage(start);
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
        const auto* requestBytes = static_cast<const uint8_t*>(input);
        for (uint32_t pos = 0; pos < length;) {
            const uint32_t remaining = length - pos;
            RequestView request{};
            if (!readRequest(requestBytes + pos, remaining, request)) return InvalidRequest;
            replyToRequest(request, port, interfaces, count, privateSetup);
            if (failed) return NoBufferSpace; // Never report a truncated or missing DONE as success.
            if (request.header.length == remaining) return 0;
            const uint32_t step = alignNetlink(request.header.length);
            if (step > remaining) return InvalidRequest;
            pos += step;
        }
        return 0;
    }
};
}
