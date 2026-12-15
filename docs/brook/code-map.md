# The code map

## Purpose
The code map is a database of every C++ function and every new Rust function, with a description and alternative names. It exists so nobody writes a function that already exists, and so porting progress is measured, not guessed.

## Concept
Each row is a function with a status: `unmapped`, `planned`, `ported`, `tested` or `replaced`. Rust-only functions (no C++ origin) are rows too. Rows carry a plain-words **description** and **aliases** (other names people would search for), because a search for "page flush" must find `TlbShootdown` even though neither word matches by name.

Rules:
1. **Search before writing.** Before implementing anything new, search the map. If it exists, reuse it; if it is used in two places, move it to a central utility.
2. **Map as you go.** Every function you port or add gets a row with `--desc` and `--aliases`.
3. **Categories first.** Before naming a module, list the categories, so there is never both `sched` and `scheduler`. See [categories.md](categories.md).

## Where in the code
The tool is the port database CLI. Typical use:

    portdb map search virtual memory map       # all words must match; --any for any word
    portdb sym list --cpp <name>               # look up one C++ symbol
    portdb sym add-rust --rust brook_kernel::memory::align_up \
        --rust-file rust/kernel/src/memory/Alignment.rs \
        --desc "round an address up to a power-of-two boundary" --aliases "round up,align"
    portdb category list                       # the taxonomy

Facade headers under `rust_facade/` are excluded from the import, so a replaced function is counted once.

## Links
[rust-port.md](rust-port.md), [categories.md](categories.md).
