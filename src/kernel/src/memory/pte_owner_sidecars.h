#pragma once
#include <stdint.h>

namespace brook {
// Software owner storage for leaf page tables. All operations require the
// caller's page-table domain lock;
// no pointer returned from Find may outlive that lock or table retirement.
// Pages are supplied by the caller, so allocation and failure handling remain
// explicit and no allocator is called from this directory.
class PteOwnerSidecars {
public:
    static constexpr uint16_t Escape=1023, Empty=0xffff;
    static constexpr unsigned Slots=512, Buckets=256;
    struct Occupancy {
        uint64_t live,empty,peak,installs,removals;
    };
    struct Page {
        Page* next;
        uint64_t tablePhysical;
        unsigned used;
        uint16_t owner[Slots];
        // User directory only. Every prefix node is itself a live sidecar.
        Page* children[Buckets];
    };
    static_assert(sizeof(Page)<=4096,"owner sidecar must fit one page");
    // Optional, private to one directory for its entire lifetime. Both
    // indexes point at the same owner slots and use the same domain lock.
    class MixedIndex {
        friend class PteOwnerSidecars;
        Page* roots[Buckets]{};
        // Count published user records regardless of lookup selection.
        Occupancy counts{};
    public:
        constexpr MixedIndex()=default;
        MixedIndex(const MixedIndex&)=delete;
        MixedIndex& operator=(const MixedIndex&)=delete;
    };
private:
    Page* buckets_[Buckets]{};
    MixedIndex* const mixedIndex_=nullptr;
    bool mixed_=false;
    static unsigned Hash(uint64_t table) {
        auto page=table>>12;return unsigned((page^(page>>8)^(page>>16))&(Buckets-1));
    }
    static bool ValidTable(uint64_t table) {return table && !(table&4095);}
    // Return the exact record's link or the vacant link for insertion.
    // Multiplication by an odd number permutes 64-bit keys. After eight
    // matching bytes there can be no different table at that link.
    Page** MixedLink(uint64_t table,unsigned* probes=nullptr) const {
        static_assert(Buckets==256);
        uint64_t key=(table>>12)*0x9e3779b97f4a7c15ULL;
        auto** link=&mixedIndex_->roots[key>>56];
        unsigned visits=0;
        while(auto* page=*link){
            ++visits;
            if(page->tablePhysical==table)break;
            if(visits==8)__builtin_trap();
            key<<=8;
            link=&page->children[key>>56];
        }
        if(probes)*probes=visits;
        return link;
    }
    static Page** FirstChild(Page* page) {
        for(auto& child:page->children)if(child)return &child;
        return nullptr;
    }
    static void UnlinkMixed(Page** link) {
        auto* old=*link;
        auto** leaf=FirstChild(old);
        if(!leaf){*link=nullptr;return;}
        while(auto** next=FirstChild(*leaf))leaf=next;
        // Every descendant shares this prefix. Detach the leaf first so
        // copying even a direct child's parent links cannot form a cycle.
        // Its table, owners and position in the legacy list never move.
        auto* replacement=*leaf;
        *leaf=nullptr;
        for(unsigned i=0;i<Buckets;++i){
            replacement->children[i]=old->children[i];
            old->children[i]=nullptr;
        }
        *link=replacement;
    }
public:
    constexpr PteOwnerSidecars()=default;
    // initiallyMixed only picks the boot-time lookup; SetMixed() still switches both ways.
    constexpr explicit PteOwnerSidecars(MixedIndex& index,bool initiallyMixed=false)
        :mixedIndex_(&index),mixed_(initiallyMixed){}
    PteOwnerSidecars(const PteOwnerSidecars&)=delete;
    PteOwnerSidecars& operator=(const PteOwnerSidecars&)=delete;
    Occupancy UserOccupancy() const {return mixedIndex_?mixedIndex_->counts:Occupancy{};}
    bool Mixed() const {return mixed_;}
    bool SetMixed(bool enabled) {
        if(enabled && !mixedIndex_)return false;
        mixed_=enabled;
        return true;
    }
    Page* Find(uint64_t table,unsigned* probes=nullptr) const {
        if(!ValidTable(table)){if(probes)*probes=0;return nullptr;}
        if(mixed_)return *MixedLink(table,probes);
        auto* page=buckets_[Hash(table)];
        unsigned visits=0;
        for(;page;page=page->next){
            ++visits;
            if(page->tablePhysical==table)break;
        }
        if(probes)*probes=visits;
        return page;
    }
    // Spare is an exclusively owned page. Returns false on invalid input or a
    // duplicate key without consuming/changing the supplied page.
    bool Install(uint64_t table,Page* spare) {
        if(!spare || !ValidTable(table))return false;
        auto** other=mixedIndex_?MixedLink(table):nullptr;
        if(other?*other:Find(table))return false;
        const auto bucket=Hash(table);
        spare->tablePhysical=table;
        spare->used=0;
        for(auto& owner:spare->owner)owner=Empty;
        spare->next=buckets_[bucket];
        buckets_[bucket]=spare;
        if(other){
            for(auto& child:spare->children)child=nullptr;
            *other=spare;
            auto& counts=mixedIndex_->counts;
            ++counts.installs;
            ++counts.empty;
            if(++counts.live>counts.peak)counts.peak=counts.live;
        }
        return true;
    }
    // A high-owner publication is allowed only after successful preflight.
    // Set rejects invalid input without changing existing owner metadata.
    bool Set(uint64_t table,unsigned slot,uint16_t owner) {
        if(slot>=Slots || owner<Escape || owner==Empty)return false;
        auto* p=Find(table);if(!p)return false;
        if(p->owner[slot]==Empty){
            if(!p->used && mixedIndex_)--mixedIndex_->counts.empty;
            ++p->used;
        }
        p->owner[slot]=owner;return true;
    }
    bool Read(uint64_t table,unsigned slot,uint16_t& owner,unsigned* probes=nullptr) const {
        if(slot>=Slots)return false;
        const auto* p=Find(table,probes);if(!p || p->owner[slot]==Empty)return false;
        owner=p->owner[slot];return true;
    }
    void Clear(uint64_t table,unsigned slot) {
        if(slot>=Slots)return;
        auto* p=Find(table);
        if(p && p->owner[slot]!=Empty) {
            p->owner[slot]=Empty;
            --p->used;
            if(!p->used && mixedIndex_)++mixedIndex_->counts.empty;
        }
    }
    // The kernel's shared tables have no transactional restore contract.
    // Their empty metadata can be returned while the leaf-table lock is held.
    Page* RemoveEmpty(uint64_t table) {
        auto* p=Find(table);
        return p && !p->used?Remove(table):nullptr;
    }
    // User mappings keep empty metadata for allocation-free rollback.
    // Unlink when the containing table retires, before recycling its frame.
    Page* Remove(uint64_t table) {
        if(!ValidTable(table))return nullptr;
        auto** link=&buckets_[Hash(table)];
        while(*link && (*link)->tablePhysical!=table)link=&(*link)->next;
        Page** other=nullptr;
        if(mixedIndex_){
            other=MixedLink(table);
            // Retirement must never recycle a frame still in either index.
            if(*other!=*link)__builtin_trap();
        }
        if(!*link)return nullptr;
        auto* p=*link;
        if(other){
            UnlinkMixed(other);
            auto& counts=mixedIndex_->counts;
            ++counts.removals;
            --counts.live;
            if(!p->used)--counts.empty;
        }
        *link=p->next;
        p->next=nullptr;
        p->tablePhysical=0;
        return p;
    }
};
}
