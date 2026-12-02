#pragma once

#include "nv_gmmu.h"

namespace brook::nvgsp {

struct VmPageWrites {
    uint64_t small = 0, big = 0, huge = 0;
    uint64_t split_big = 0, split_huge = 0;
    // Compression (TU102 comptag lines): large leaves written with a compressible kind and
    // a comptag line; mappings whose compressible kind was demoted here (a 4 KiB leaf or no
    // comptags); and splits of a compressed large leaf (its 4 KiB pieces keep the kind and
    // their comptag lines so the data written compressed stays readable).
    uint64_t compressed = 0, demoted = 0, split_compressed = 0;
};

// TU102 runtime bindings. The legacy GMMU builder remains available for BAR,
// RM context and other fixed tables. All translations below are serialized by
// the VAS writer; the caller acknowledges the GPU TLB before retiring memory.
template<class Mem>
class VmPages {
public:
    explicit VmPages(GmmuBuilder<Mem>& tables) : b(tables) {}

    static bool Supported(const GmmuFormat& f) {
        return f.levels == 5 && f.dual_level == 3 && f.lv[3].shift == 21 &&
               f.lv[3].entry_bytes == 16 && f.big_shift == 16 && f.lv[4].shift == 12;
    }

    // `comptags`: a compressible kind (0x08-0x0e) on VRAM gets RM's 1:1 comptag line in every
    // leaf, provided every leaf of the binding is 64 KiB or 2 MiB (TU102 compresses only those
    // page sizes, nouveau vmmtu102 NVKM_VMM_PAGE_COMP). Otherwise the whole binding is demoted
    // to the uncompressed kind, so one binding never mixes compressed and plain leaves.
    bool Map(uint64_t va, uint64_t pa, uint64_t bytes, uint8_t limit,
             Aperture aperture, uint8_t kind, VmPageWrites& writes, bool cache_sysmem = false,
             bool comptags = false) {
        const uint64_t physical_limit = aperture == Aperture::Video ? (1ull << 37) : (1ull << 47);
        if (!Range(va, bytes) || ((pa | bytes) & (Small - 1)) ||
            pa >= physical_limit || bytes > physical_limit - pa) return Fail("binding bounds");
        bool compress = gmmu::Tu102Compressible(kind);
        if (compress && (!comptags || aperture != Aperture::Video)) compress = false;
        // Preallocate the paths before changing any translation. A failed
        // reservation may leave reachable zeroed tables, never mapped pages.
        // The reservation pass also sees every leaf size before anything is published.
        for (unsigned pass = 0; pass != 2; ++pass) {
            const bool publish = pass != 0;
            if (publish && gmmu::Tu102Compressible(kind) && !compress) {
                kind = gmmu::Tu102UncompressedKind(kind);
                ++writes.demoted;
            }
            for (uint64_t offset = 0; offset < bytes;) {
                const uint64_t addr = va + offset, phys = pa + offset;
                Entry pd;
                if (!Directory(addr, true, pd)) return false;
                const uint8_t shift = Choose(pd, addr, phys, bytes - offset, limit);
                const uint32_t comptag = publish && compress ? gmmu::Tu102Comptagline(phys) : 0;
                if (!shift || !MapLeaf(pd, addr, phys, shift, aperture, kind, publish, cache_sysmem, comptag))
                    return Fail("binding overlaps a live page or table allocation failed");
                if (!publish && shift == 12) compress = false;
                if (publish) {
                    if (shift == 21) ++writes.huge;
                    else if (shift == 16) ++writes.big;
                    else ++writes.small;
                    if (comptag) ++writes.compressed;
                }
                offset += 1ull << shift;
            }
        }
        return true;
    }

    bool Unmap(uint64_t va, uint64_t bytes, bool sparse, VmPageWrites& writes) {
        if (!Range(va, bytes)) return Fail("unmap bounds");
        // Only the two endpoints of a contiguous unmap can intersect part of
        // a 2 MiB leaf. Keep the demotion SPTs detached until they are filled.
        Split splits[2]{};
        uint32_t split_count = 0;
        for (unsigned pass = 0; pass != 2; ++pass) {
            const bool publish = pass != 0;
            for (uint64_t cur = va; cur < va + bytes;) {
                const uint64_t end = va + bytes;
                const uint64_t next = Min(end, (cur & ~(Huge - 1)) + Huge);
                Entry pd;
                if (!Directory(cur, sparse, pd)) return false;
                if (pd.ptr && !UnmapDirectory(pd, cur, next, sparse, publish, splits,
                                               split_count, writes)) return false;
                cur = next;
            }
        }
        return true;
    }

private:
    static constexpr uint64_t Small = 1ull << 12, Big = 1ull << 16, Huge = 1ull << 21;
    static constexpr uint64_t VaLimit = 1ull << 49;
    struct Entry { uint64_t ptr = 0; Aperture ap = Aperture::Video; };
    struct Split { uint64_t where; Entry table; };
    GmmuBuilder<Mem>& b;

    static uint64_t Min(uint64_t a, uint64_t c) { return a < c ? a : c; }
    static bool Range(uint64_t va, uint64_t bytes) {
        return bytes && !((va | bytes) & (Small - 1)) && va < VaLimit && bytes <= VaLimit - va;
    }
    bool Fail(const char* why) { if (!b.err) b.err = why; return false; }
    uint64_t Read(Entry e, uint64_t offset = 0) { return b.m.rd64(e.ap, e.ptr + offset); }
    void Write(Entry e, uint64_t offset, uint64_t value) { b.m.wr64(e.ap, e.ptr + offset, value); }
    static uint64_t Index(uint64_t va, uint64_t coverage, uint64_t size) {
        return ((va & (coverage - 1)) / size) * sizeof(uint64_t);
    }
    static Entry ChildEntry(uint64_t pde, bool big) {
        if (!gmmu::PdeValid(pde) || gmmu::PteValid(pde)) return {};
        return {big ? gmmu::FieldAddrBig(pde) : gmmu::FieldAddr(pde), gmmu::PdeAperture(pde)};
    }
    bool Directory(uint64_t va, bool make, Entry& pd) {
        uint64_t table = b.root;
        Aperture ap = b.root_aper;
        for (uint32_t i = 0; i < b.f.dual_level; ++i) {
            const auto& level = b.f.lv[i];
            const uint64_t idx = (va >> level.shift) & ((1ull << level.bits) - 1);
            const uint64_t slot = idx * level.entry_bytes;
            const Entry child = ChildEntry(b.m.rd64(ap, table + slot), false);
            if (child.ptr) {
                table = child.ptr;
                ap = child.ap;
            } else if (!make) return true;
            else if (!b.Child(table, ap, slot, &table, &ap)) return false;
        }
        const auto& level = b.f.lv[b.f.dual_level];
        pd = {table + ((va >> level.shift) & ((1ull << level.bits) - 1)) * level.entry_bytes, ap};
        return true;
    }
    bool Table(Entry pd, bool big, bool make, Entry& table) {
        const uint64_t slot = big ? 0 : 8;
        table = ChildEntry(Read(pd, slot), big);
        return table.ptr || !make || b.Child(pd.ptr, pd.ap, slot, &table.ptr, &table.ap, big);
    }
    uint8_t Choose(Entry pd, uint64_t va, uint64_t pa, uint64_t bytes, uint8_t limit) {
        const uint64_t lo = Read(pd), hi = Read(pd, 8);
        if (gmmu::PteValid(lo)) return 0;
        if (limit >= 21 && bytes >= Huge && !((va | pa) & (Huge - 1)) && !lo && !hi) return 21;
        const Entry lpt = ChildEntry(lo, true);
        if (lpt.ptr && Read(lpt, Index(va, Huge, Big))) return 0;
        if (limit < 16 || bytes < Big || ((va | pa) & (Big - 1))) return 12;
        const Entry spt = ChildEntry(hi, false);
        if (spt.ptr) {
            const uint64_t i = Index(va, Huge, Small);
            for (uint64_t slot = i; slot < i + (Big / Small) * 8; slot += 8)
                if (Read(spt, slot)) return 12; // valid or sparse small leaf
        }
        return 16;
    }
    bool MapLeaf(Entry pd, uint64_t va, uint64_t pa, uint8_t shift,
                 Aperture aperture, uint8_t kind, bool publish, bool cache_sysmem, uint32_t comptag = 0) {
        const uint64_t pte = gmmu::Pte(pa, aperture, kind, aperture == Aperture::SysCoh && !cache_sysmem,
                                       false, false, comptag);
        if (shift == 21) {
            if (publish) Write(pd, 0, pte);
            return true;
        }
        Entry table;
        if (!Table(pd, shift == 16, true, table)) return false;
        const uint64_t slot = Index(va, Huge, 1ull << shift);
        if (gmmu::PteValid(Read(table, slot))) return false;
        if (publish) Write(table, slot, pte);
        return true;
    }
    // Keeps the kind and advances a comptag line: the surviving 4 KiB pieces of a compressed
    // leaf still read the data that was written compressed.
    static uint64_t Relocate(uint64_t pte, uint64_t offset) { return gmmu::PteRelocate(pte, offset); }
    bool UnmapDirectory(Entry pd, uint64_t start, uint64_t end, bool sparse, bool publish,
                        Split* splits, uint32_t& split_count, VmPageWrites& writes) {
        const uint64_t base = start & ~(Huge - 1);
        const uint64_t hole = sparse ? gmmu::kVol : 0;
        const uint64_t lo = Read(pd);
        if (gmmu::PteValid(lo)) {
            if (start == base && end - start == Huge && !sparse) {
                if (publish) Write(pd, 0, 0);
                return true;
            }
            if (!publish) {
                if (split_count == 2) return Fail("too many huge splits");
                Entry table;
                if (!b.m.alloc(&table.ptr, &table.ap)) return Fail("huge split table allocation");
                splits[split_count++] = {pd.ptr, table};
                ++b.tables;
                return true;
            }
            Entry table;
            for (uint32_t i = 0; i < split_count; ++i)
                if (splits[i].where == pd.ptr) table = splits[i].table;
            if (!table.ptr) return Fail("huge split reservation");
            for (uint64_t va = base; va < base + Huge; va += Small)
                Write(table, Index(va, Huge, Small),
                      va >= start && va < end ? hole : Relocate(lo, va - base));
            // Device writes are synchronized by the caller before invalidate.
            // Make the SPT contents complete before publishing the PDE.
            Write(pd, 0, 0);
            Write(pd, 8, gmmu::Pde(table.ptr, table.ap));
            ++writes.split_huge;
            if (gmmu::PteComptag(lo)) ++writes.split_compressed;
            return true;
        }

        const Entry lpt = ChildEntry(lo, true);
        for (uint64_t va = start; va < end;) {
            const uint64_t at = va & ~(Big - 1), z = Min(end, at + Big);
            const uint64_t slot = Index(va, Huge, Big);
            const uint64_t lpte = lpt.ptr ? Read(lpt, slot) : 0;
            const bool large = gmmu::PteValid(lpte);
            const bool split = large && (va != at || z != at + Big);
            Entry spt;
            if (!Table(pd, false, split || sparse, spt)) return false;
            if (publish) {
                if (split) {
                    for (uint64_t x = at; x < at + Big; x += Small)
                        Write(spt, Index(x, Huge, Small), x >= va && x < z ? hole : Relocate(lpte, x - at));
                    ++writes.split_big;
                    if (gmmu::PteComptag(lpte)) ++writes.split_compressed;
                } else if (spt.ptr) {
                    for (uint64_t x = va; x < z; x += Small)
                        Write(spt, Index(x, Huge, Small), hole);
                }
                if (large) Write(lpt, slot, 0); // zero makes the MMU fall through to SPT
            }
            va = z;
        }
        return true;
    }
};

} // namespace brook::nvgsp
