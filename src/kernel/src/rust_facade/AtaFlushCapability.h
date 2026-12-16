#pragma once
// C++ facade for the FLUSH CACHE EXT capability check, implemented in Rust
// (rust/kernel/src/storage/ahci_commands/AtaFlushCapability.rs, export in
// rust/kernel/src/exports/AtaFlushCapabilityExports.rs). Until the cutover (M2, with ahci_write_plan.h)
// the C++ original stays, so the facade lives in brook::rust_facade; the cutover deletes the original
// and adds `using rust_facade::AtaSupportsFlushExt;` to namespace brook.
//
// Contract (the export's # Safety): `identify` is readable for `bytes` bytes and nobody writes them
// during the call; the caller owns the buffer and is blocked here. The original read only word 83, and
// only when `bytes` is at least 512, so a null pointer or a shorter buffer is lent as nothing (Rust
// answers false, as the original did without reading); a buffer of 512 bytes or more is lent whole.
#include <stddef.h>
#include <stdint.h>

#include "brook_rust.h"

namespace brook::rust_facade {

// The original refused a buffer under one identify sector without reading it.
constexpr uint32_t AtaFlushIdentifyBytes = 512;

inline bool AtaSupportsFlushExt(const uint8_t* identify, uint32_t bytes) {
    const bool reads = identify != nullptr && bytes >= AtaFlushIdentifyBytes;
    const BrookRustForeignBytes lent{reads ? identify : nullptr, reads ? size_t{bytes} : 0};
    return brook_rust_storage_ata_flush_capability_supports_flush_ext(lent);
}

}  // namespace brook::rust_facade
