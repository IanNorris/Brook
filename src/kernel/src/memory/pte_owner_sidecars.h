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
        Page* mixedNext;
        unsigned used;
        uint16_t owner[Slots];
    };
    static_assert(sizeof(Page)<=4096,"owner sidecar must fit one page");
    // Optional, private to one directory for its entire lifetime. Both
    // indexes point at the same owner slots and use the same domain lock.
    class MixedIndex {
        friend class PteOwnerSidecars;
        Page* buckets[Buckets]{};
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
    static unsigned MixedHash(uint64_t table) {
        static_assert(Buckets==256);
        // Keep the high byte of the wrapping 64-bit PFN product.
        return unsigned(((table>>12)*0x9e3779b97f4a7c15ULL)>>56);
    }
    static bool ValidTable(uint64_t table) {return table && !(table&4095);}
    template<Page* Page::*Link>
    static Page* Search(Page* p,uint64_t table,unsigned* probes) {
        unsigned visits=0;
        for(;p;p=p->*Link){
            ++visits;
            if(p->tablePhysical==table)break;
        }
        if(probes)*probes=visits;
        return p;
    }
public:
    constexpr PteOwnerSidecars()=default;
    constexpr explicit PteOwnerSidecars(MixedIndex& index):mixedIndex_(&index){}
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
        if(mixed_)return Search<&Page::mixedNext>(mixedIndex_->buckets[MixedHash(table)],table,probes);
        return Search<&Page::next>(buckets_[Hash(table)],table,probes);
    }
    // Spare is an exclusively owned page. Returns false on invalid input or a
    // duplicate key without consuming/changing the supplied page.
    bool Install(uint64_t table,Page* spare) {
        if(!spare || !ValidTable(table) || Find(table))return false;
        const auto bucket=Hash(table);
        spare->tablePhysical=table;
        spare->used=0;
        for(auto& owner:spare->owner)owner=Empty;
        spare->next=buckets_[bucket];
        buckets_[bucket]=spare;
        spare->mixedNext=nullptr;
        if(mixedIndex_){
            auto& head=mixedIndex_->buckets[MixedHash(table)];
            spare->mixedNext=head;
            head=spare;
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
            other=&mixedIndex_->buckets[MixedHash(table)];
            while(*other && (*other)->tablePhysical!=table)other=&(*other)->mixedNext;
            // Retirement must never recycle a frame still in either index.
            if(*other!=*link)__builtin_trap();
        }
        if(!*link)return nullptr;
        auto* p=*link;
        if(other){
            *other=p->mixedNext;
            p->mixedNext=nullptr;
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
