#pragma once
// This isolated C++ oracle may inspect every field without changing the live
// table header. Only capture/parity translation units include it this way.
#define private public
#include "arp_neighbor.h"
#undef private
#include "ArpNeighborCorpus.h"

namespace brook::arp_neighbor_corpus {
template<class Table>
std::vector<uint8_t> OriginalSnapshot(const Table& table) {
    Record record;
    record.U64(table.sequence_).U32(table.cursor_);
    for (const auto& entry : table.entries_) {
        record.U8(static_cast<uint8_t>(entry.state)).U32(entry.ip);
        for (uint8_t byte : entry.mac) record.U8(byte);
        record.U32(entry.probes).U64(entry.confirmed).U64(entry.used)
            .U64(entry.nextProbe).U64(entry.started);
    }
    for (const auto& slot : table.slots_) {
        record.Bool(slot.used).U32(slot.ip).U64(reinterpret_cast<uintptr_t>(slot.context))
            .U32(slot.length).U64(slot.sequence);
        for (uint8_t byte : slot.frame) record.U8(byte);
    }
    return record.Bytes();
}
} // namespace brook::arp_neighbor_corpus
