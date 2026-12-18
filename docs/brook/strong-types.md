# Strong types

## Purpose
Why Rust code never passes addresses, sizes, counts or times as bare integers, and what to use instead.

## Concept
A `u64` could be a virtual address, a physical address, a byte count or a nanosecond timestamp, and the compiler cannot tell them apart. Mixing a physical and a virtual address is a classic kernel bug that type checking can remove entirely. So every such quantity has its own `repr(transparent)` newtype: `VirtualAddress`, `PhysicalAddress`, `VideoMemoryPhysicalAddress`, `PageCount`, `ByteCount`, `LogicalBlockAddress`, `SectorCount`, `Ext2BlockNumber`, `Ext2GroupNumber`, `Nanoseconds`, `Microseconds`, `Milliseconds`, `SecondsSinceEpoch`, `TscTicks`; more are added through the [code map](code-map.md).

Rules:
- No implicit conversions between units; converting is a named function, so the intent is visible.
- Arithmetic is checked, and alignment helpers use named constants (`PageSize`), never literals.
- Addresses, sizes, counts, block addresses and times never travel as bare `u64` or `usize` inside Rust.
- At the C boundary a unit is its integer: `repr(transparent)` makes cbindgen emit an integer typedef, so the C++ signature does not change.
- No floating point crosses the boundary.

## Where in the code
`rust/shared/src/units/` in crate `brook_shared` (no `unsafe`), so the kernel and the loader share one definition. One TitleCase file per type, plus `AddressArithmetic.rs` for the alignment arithmetic every address type shares.

| Type | Raw | Notes |
|---|---|---|
| `VirtualAddress`, `PhysicalAddress`, `VideoMemoryPhysicalAddress` | `u64` | offset by `ByteCount`; `distance_from`; `align_down`, `align_up`, `is_aligned` |
| `ByteCount` | `u64` | `PageSize`, `SectorSize`; whole and rounded-up conversion to `PageCount` and `SectorCount` |
| `PageCount`, `SectorCount` | `u64` | `to_byte_count` |
| `LogicalBlockAddress` | `u64` | offset by `SectorCount` |
| `Ext2BlockNumber` | `u32` | the on-disk field is 32 bits, so the type is too |
| `Ext2GroupNumber` | `u32` | a block group's number (descriptor index, backup placement); `next` only, group arithmetic lives in the ext2 geometry module |
| `Ext2BlockCount` | `u32` | a number of blocks (volume size, descriptor table size): the first block past a volume of N blocks is block N, so a count is not a block number |
| `Ext2GroupCount` | `u32` | a number of block groups: a volume with N groups numbers them 0 to N-1 |
| `Nanoseconds`, `Microseconds`, `Milliseconds` | `u64` | explicit scaling; coarser conversions drop the remainder |
| `SecondsSinceEpoch` | `i64` | signed whole seconds since 1970-01-01 UTC (timestamps before 1970 are valid); `new` and `get` only so far |
| `TscTicks` | `u64` | no conversion to time: that needs the measured TSC frequency |

Every type has `new` and `get`; the counts and addresses also have checked arithmetic that returns `None` on overflow or underflow. An alignment that is not a power of two is a `None`/`false`, never a silent wrong answer. In the generated header each type is `typedef uint64_t BrookRust<Type>` (`uint32_t` for `Ext2BlockNumber`, `Ext2GroupNumber`, `Ext2BlockCount` and `Ext2GroupCount`, `int64_t` for `SecondsSinceEpoch`); `test_rust_units_header` checks the widths from C++17.

## Links
[rust-port.md](rust-port.md), [unsafe-policy.md](unsafe-policy.md) (boundary types), [categories.md](categories.md).
