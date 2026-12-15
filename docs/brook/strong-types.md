# Strong types

## Purpose
Why Rust code never passes addresses, sizes, counts or times as bare integers, and what to use instead.

## Concept
A `u64` could be a virtual address, a physical address, a byte count or a nanosecond timestamp, and the compiler cannot tell them apart. Mixing a physical and a virtual address is a classic kernel bug that type checking can remove entirely. So every such quantity has its own `repr(transparent)` newtype: `VirtualAddress`, `PhysicalAddress`, `VideoMemoryPhysicalAddress`, `PageCount`, `ByteCount`, `LogicalBlockAddress`, `SectorCount`, `Ext2BlockNumber`, `Nanoseconds`, `Microseconds`, `Milliseconds`, `TscTicks`; more are added through the [code map](code-map.md).

Rules:
- No implicit conversions between units; converting is a named function, so the intent is visible.
- Arithmetic is checked, and alignment helpers use named constants (`PageSize`), never literals.
- Addresses, sizes, counts, block addresses and times never travel as bare `u64` or `usize` inside Rust.
- At the C boundary a unit is its integer: `repr(transparent)` makes cbindgen emit an integer typedef, so the C++ signature does not change.
- No floating point crosses the boundary.

## Where in the code
The `units` module of crate `brook_shared` (`rust/shared`, no `unsafe`), so the kernel and the loader share one definition. It is created by the strong-unit-types task; until it lands this page describes the rule, not yet the code.

## Links
[rust-port.md](rust-port.md), [unsafe-policy.md](unsafe-policy.md) (boundary types), [categories.md](categories.md).
