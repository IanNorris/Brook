#include "memory/pte_owner_sidecars.h"
#include <cassert>
#include <initializer_list>
using namespace brook;
static void occupancy() {
    PteOwnerSidecars::Page first{},second{};
    PteOwnerSidecars::MixedIndex index;
    PteOwnerSidecars dir(index);
    const auto check=[&](unsigned live,unsigned empty,unsigned peak,unsigned installs,unsigned removals){
        const auto s=dir.UserOccupancy();
        assert(s.live==live && s.empty==empty && s.peak==peak);
        assert(s.installs==installs && s.removals==removals);
    };
    assert(!dir.Install(0,&first) && !dir.Install(1,&first) && !dir.Install(4096,nullptr));
    check(0,0,0,0,0);
    assert(dir.Install(4096,&first) && !dir.Install(4096,&second));
    assert(!dir.Set(4096,0,1022) && !dir.Set(4096,512,1023));
    check(1,1,1,1,0);
    assert(dir.Set(4096,1,1023) && dir.Set(4096,1,4096) && dir.Set(4096,2,1024));
    assert(dir.SetMixed(true) && dir.Install(8192,&second));
    dir.Clear(4096,1);
    dir.Clear(4096,1);
    assert(!dir.RemoveEmpty(4096));
    check(2,1,2,2,0);
    dir.Clear(4096,2);
    check(2,2,2,2,0);
    assert(dir.RemoveEmpty(8192)==&second && !dir.Remove(8192));
    assert(dir.Set(4096,2,1024) && dir.SetMixed(false));
    check(1,0,2,2,1);
    assert(dir.Remove(4096)==&first);
    check(0,0,2,2,2);
}
static void dualIndex() {
    // Every PFN's low byte cancels the two bytes above it in the legacy
    // hash. The multiply-high distribution is independently enumerated.
    constexpr unsigned count=512;
    const auto table=[](uint64_t i){return ((i<<8)|((i^(i>>8))&255))<<12;};
    static PteOwnerSidecars::Page pages[count];
    PteOwnerSidecars::MixedIndex index;
    PteOwnerSidecars dir(index);
    assert(!dir.Mixed());
    for(unsigned i=1;i<=count;++i){
        assert(dir.SetMixed(i&1));
        assert(dir.Install(table(i),&pages[i-1]));
        assert(dir.Set(table(i),511,uint16_t(1023+i)));
    }
    PteOwnerSidecars::Page spare{};
    spare.used=7;
    for(bool mixed: {false,true,false}){
        assert(dir.SetMixed(mixed) && dir.Mixed()==mixed);
        unsigned total=0,maxDepth=0;
        for(unsigned i=1;i<=count;++i){
            unsigned probes=0;uint16_t owner=0;
            assert(dir.Read(table(i),511,owner,&probes) && owner==1023+i);
            assert(mixed || probes==count+1-i);
            assert(dir.Find(table(i))==&pages[i-1]);
            assert(!dir.Install(table(i),&spare) && spare.used==7);
            total+=probes;
            if(maxDepth<probes)maxDepth=probes;
        }
        assert(total==(mixed?833:131328) && maxDepth==(mixed?4:512));
    }
    // Remove in a permutation, alternating the selected chain. Reuse each
    // physical frame and sidecar, and search both lists after every recycle.
    for(unsigned k=0;k<count;++k){
        const unsigned i=1+(k*157)%count;
        const uint64_t key=table(i);
        assert(dir.SetMixed(k&1) && !dir.RemoveEmpty(key));
        auto* p=dir.Remove(key);
        assert(p==&pages[i-1] && !p->next && !p->mixedNext && !p->tablePhysical);
        assert(!dir.Find(key) && dir.SetMixed(!dir.Mixed()) && !dir.Find(key));
        assert(dir.Install(key,p) && !p->used);
        uint16_t owner=99;
        assert(!dir.Read(key,511,owner) && owner==99);
        assert(dir.Set(key,0,65534) && dir.SetMixed(!dir.Mixed()));
        assert(dir.Read(key,0,owner) && owner==65534);
        dir.Clear(key,0);
        assert(dir.RemoveEmpty(key)==p && !dir.Remove(key));
    }
    for(bool mixed: {true,false}){
        assert(dir.SetMixed(mixed));
        for(unsigned i=1;i<=count;++i){
            unsigned probes=1;
            assert(!dir.Find(table(i),&probes) && probes==0);
        }
    }
}
int main(){
    PteOwnerSidecars store;PteOwnerSidecars::Page a{},b{},spare{};uint16_t value=42;
    assert(!store.SetMixed(true) && !store.Mixed() && store.SetMixed(false));
    occupancy();
    dualIndex();
    assert(!store.Install(0,&a) && !store.Install(1,&a) && !store.Set(0x1000,0,1023));
    assert(store.Install(0x1000,&a) && !store.Install(0x1000,&spare));
    assert(!store.Read(0x1000,0,value) && value==42);
    const uint16_t owners[]={1023,1024,2047,4096,5119,65534};
    for(unsigned i=0;i<6;++i){assert(store.Set(0x1000,i,owners[i]));assert(store.Read(0x1000,i,value) && value==owners[i]);}
    assert(!store.Set(0x1000,0,1022) && !store.Set(0x1000,0,65535) && !store.Set(0x1000,512,1023));
    assert(store.Read(0x1000,0,value) && value==1023);
    store.Clear(0x1000,0);assert(!store.Read(0x1000,0,value));
    // Both frame keys hash to the same bucket. Removing either must not affect
    // the other's owner; the detached record may be recycled for a new frame.
    assert(store.Install(0x100000ull,&b));assert(store.Set(0x100000ull,0,5119));
    unsigned probes=99;
    assert(store.Read(0x100000ull,0,value,&probes) && value==5119 && probes==1);
    assert(store.Read(0x1000,1,value,&probes) && value==1024 && probes==2);
    assert(!store.Find(0x10000000ull,&probes) && probes==2);
    assert(!store.Find(0,&probes) && probes==0);
    assert(store.Remove(0x1000)==&a && !store.Find(0x1000));
    assert(store.Read(0x100000ull,0,value) && value==5119);
    assert(store.Install(0x2000,&a) && !store.Read(0x2000,1,value));
    assert(store.Remove(0x2000)==&a && store.Remove(0x100000ull)==&b);
}
