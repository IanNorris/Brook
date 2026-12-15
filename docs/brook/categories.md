# Categories and naming

## Purpose
How Rust code is grouped and named, so that related code is found in one place and names read like prose.

## Concept
Code is grouped by what it is for, not by the C++ file it came from. The taxonomy has top-level categories (for example `FileSystems`, `Storage`, `Networking`, `Memory`, `Syscalls`) with children (`Ext2`, `Trim`, `AddressResolution`). A new category is created deliberately, never by accident; the tool refuses near-duplicates.

Naming rules:
- Use full words: `VirtualMemory`, not `vmem`. A denylist of abbreviations is enforced mechanically; standard acronyms (ACPI, AHCI, GPT, TPM, PCI, ...) and proper-noun formats (ext2, netlink, epoll) are allowed.
- Types are TitleCase, functions and variables snake_case, constants TitleCase with a purpose name (`MinRowHeight`), never a bare number inline.
- Syscalls are grouped by area, not by the syscall file: `Syscalls` holds only the ABI (dispatch, errno, Linux compatibility, the Brook number space); each handler lives in its area's category.
- A file that mixes areas is split by area when it is ported.

## Where in the code
- Layout: `rust/kernel/src/<top_level>/<child>/<Module>.rs`, with `#[allow(non_snake_case)]` on each `mod` line and one module per line in a sorted `mod.rs`.
- Exports: `brook_rust_<top_level>_<module>_<verb>` in `exports/<Module>Exports.rs`; facades in `src/<area>/rust_facade/<Module>.h`.
- Full table and the abbreviation allowlist: [rust/README.md](../../rust/README.md); denylist: `rust/policy/abbreviations.txt`; check: `scripts/check_rust_policy.py`.
- The taxonomy itself: `portdb category list` (see [code-map.md](code-map.md)).

## Links
[rust-port.md](rust-port.md), [code-map.md](code-map.md), [strong-types.md](strong-types.md).
