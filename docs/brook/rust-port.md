# The Rust port

## Purpose
How Brook moves from C++ to Rust without ever leaving the tree unbootable. Read this before touching `rust/` or any `rust_facade/` header.

## Concept
**Strangler, mixed language.** C++ keeps ownership of entry, the IDT, the scheduler, VFS vtables and the module loader until late milestones. Rust implements functions behind C++ **facades**, so callers do not change while the implementation does.

**Facades.** A replaced module keeps its original C++ signatures as one-line inline forwards in `src/<area>/rust_facade/<Module>.h`. They call the Rust export `brook_rust_<category>_<module>_<verb>`. For exports that take pointers or callbacks, the facade also establishes and states the caller contract (null only with length 0, the held lock, the buffer length), so the facade is reviewed together with the export. See [unsafe-policy.md](unsafe-policy.md).

**Up to three steps per module.**
1. *Split* (only when needed): oversized C++ functions are split in C++ first and shown to behave the same, using [goldens](RustGoldens.md) and tests. Rust is never ported from a function that does too much.
2. *Port*: the Rust exists and is tested against the live C++. Code-map status `tested`.
3. *Cutover*: callers use Rust and the C++ is deleted. Status `replaced`. Cutovers are batched to limit hardware boots.

**The twin rule.** Code that the bootloader also includes is off limits to port until the loader promotion, because changing the loader changes its measured hash (PCR4). Such a module may have a Rust *twin* in `brook_shared` if it is pure, a parity test against the C++ copy stays in ctest, and its symbols stay `tested` until both sides cut over together.

**Feature switches.** Behaviour-bearing cutovers ship behind a switch with the old path kept, choosing the cheapest kind that works: live toggle, process restart, reboot, then a boot module. A switch is removed only after the new path is confirmed on hardware.

**Why not rewrite at once.** The kernel boots on real machines with a TPM; every boot is costly and a half-ported kernel is not testable. Small verified steps keep each change reviewable and revertible.

## Where in the code
- `rust/`: the Cargo workspace (`shared`, `kernel`, `loader`); see [rust/README.md](../../rust/README.md).
- `src/rust_interface/generated/brook_rust.h`: the generated C header; regenerate and check with `scripts/check_rust_interface_header.sh`.
- `src/<area>/rust_facade/`: facade headers (excluded from the code-map import).
- `scripts/check_rust_policy.py`: the mechanical policy check; `scripts/rust_golden.py`: golden capture and verify.

## Links
[strong-types.md](strong-types.md), [unsafe-policy.md](unsafe-policy.md), [code-map.md](code-map.md), [categories.md](categories.md), [RustGoldens.md](RustGoldens.md).
