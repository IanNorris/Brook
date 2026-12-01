#pragma once
#include <stdint.h>

namespace brook {
// Identity of one watched inode: the mount backing (shared by every bind
// attachment and mount namespace of one filesystem instance), the backend
// object type and its identity (the inode number on ext2 and tmpfs). A watch
// added through one path therefore matches changes made through any other.
struct InotifyKey {
    const void* backing = nullptr;
    const void* ops = nullptr;
    uint64_t identity = 0;
    bool valid() const { return backing != nullptr; }
    bool operator==(const InotifyKey& other) const {
        return backing == other.backing && ops == other.ops && identity == other.identity;
    }
    uint32_t hash() const {
        uint64_t value = reinterpret_cast<uintptr_t>(backing) * 0x9e3779b97f4a7c15ull ^
                         reinterpret_cast<uintptr_t>(ops) * 0xc2b2ae3d27d4eb4full ^
                         identity * 0x165667b19e3779f9ull;
        value ^= value >> 29;
        return static_cast<uint32_t>(value ^ (value >> 32));
    }
};
} // namespace brook
