#pragma once
#include "payload.h"

/* Two independently preallocated ROUTE files journal the latest requested
 * selection and the pinned pair. Digests bind to the complete selector;
 * publishing a newer selector supersedes the active override, not the pin. */
#define BROOK_DELL_ROUTE_BYTES 128u
static inline int BrookDellHasDigest(const uint8_t* p) {
    unsigned bits=0;for(unsigned i=0;i<32;++i)bits|=p[i];return bits!=0;
}
static inline int BrookDellRouteBlank(const uint8_t* p) {
    unsigned bits=0;for(unsigned i=0;i<BROOK_DELL_ROUTE_BYTES;++i)bits|=p[i];return bits==0;
}
static inline int BrookDellRouteValid(const uint8_t* p) {
    static const uint8_t magic[8]={'B','R','K','D','L','R','0','1'};
    if(!BrookUpdateEqual(p,magic,8)||!BrookUpdateGet64(p+8)||
       (!!BrookUpdateGet64(p+16)!=BrookDellHasDigest(p+24)))return 0;
    for(unsigned i=88;i<124;++i)if(p[i])return 0;
    return BrookUpdateGet32(p+124)==BrookUpdateCrc(p,124);
}
/* -1: both blank. -2: corrupt or ambiguous. */
static inline int BrookDellRouteNewest(const uint8_t a[128],const uint8_t b[128]) {
    int av=BrookDellRouteValid(a),bv=BrookDellRouteValid(b);
    if(!av&&!bv)return BrookDellRouteBlank(a)&&BrookDellRouteBlank(b)?-1:-2;
    if(!av)return 1;
    if(!bv)return 0;
    const uint64_t ag=BrookUpdateGet64(a+8),bg=BrookUpdateGet64(b+8);
    if(ag==bg)return BrookUpdateEqual(a,b,128)?0:-2;
    return ag>bg?0:1;
}
static inline int BrookDellRouteIndex(const uint8_t records[][128], const unsigned* order,
                                     unsigned used,const uint8_t* digest) {
    if(!BrookDellHasDigest(digest))return -1;
    for(unsigned i=0;i<used;++i) {
        uint8_t hash[32];BrookUpdateHash(records[order[i]],128,hash);
        if(BrookUpdateEqual(hash,digest,32))return (int)i;
    }
    return -1;
}
static inline int BrookDellRoutePreference(const uint8_t records[][128],const unsigned* order,
                                          unsigned used,const uint8_t* route) {
    if(!used || !route || BrookUpdateGet64(records[order[0]]+8)>BrookUpdateGet64(route+16))return 0;
    const int rank=BrookDellRouteIndex(records,order,used,route+24);
    return rank<0?0:rank;
}
