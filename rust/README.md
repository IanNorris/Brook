# Brook Rust workspace

Crates: `shared` (brook_shared, no_std, no unsafe), `kernel` (brook_kernel, staticlib plus rlib) and `loader` (brook_loader, no_std staticlib for the non-shipping UEFI inventory diagnostic).

Build inside `nix-shell`, offline and locked:

    cd rust
    cargo build --offline --locked -p brook_kernel --target x86_64-unknown-none --profile kernel-release
    cargo test --workspace --offline --locked
    cargo fmt --check

Conventions: no external dependencies; TitleCase module files need `#[allow(non_snake_case)]` on their `mod` line; category directories are created by the first task that uses them (see the taxonomy task).

Background pages: [docs/brook/](../docs/brook/README.md) (the port, strong types, code map, categories) and [docs/os-concepts/](../docs/os-concepts/README.md).

## Mainline sync (coordinator only)

The coordinator merges the C++ mainline into `rust/integration` daily and
before each milestone with `scripts/rust_mainline_sync.sh main`. Mainline is
the latest **confirmed** trial, fast-forwarded to `main`; an unconfirmed
trial is never synced. The steps (land on `main`, sync, `sym import --prune`,
push, notify branch owners, check the loader hash on the next ordinary merge)
are in [docs/brook/rust-gate.md](../docs/brook/rust-gate.md#mainline-sync-procedure-coordinator).
Task branches need nothing extra: the queue rebases them onto the sync commit.

## UEFI inventory test

Only `bootloader_inventory` links `brook_loader`. It prints through ConOut
after console initialization and returns to the C++ inventory collector.
There is no allocator. The panic path uses the loader's fatal console and
halts while Boot Services are live. Never install either fixture on hardware.

The full gate runs the inventory and forced-panic acceptance as
`loader-inventory-ovmf`. Run the same check from the checkout root inside
the pinned shell with KVM available and the UEFI headers initialized:

    python3 scripts/test_rust_loader_qemu.py --build

It builds just `bootloader_inventory` in fresh separate directories under the
build lock, prints both hashes, and boots the fixtures under the QEMU lock
using disposable FAT images and private copies of the OVMF variables. The
positional two-EFI form remains available for existing artifacts. Compare the
normal variant hashes from two clean worktrees for reproducibility. Run
`scripts/check_loader_hash.sh HEAD` under the build lock for the independent
shipping loader comparison. To refresh the checked-in
inventory ABI after an export change, run from `rust/` and review the diff.

    cbindgen --config loader/cbindgen.toml loader/src/exports/InventoryExports.rs \
        -o ../src/rust_interface/generated/brook_rust_loader.h

## Porting playbook

A module is converted in up to three separate tasks: a split (M0, C++ only, done),
a **port task** (steps 0, 1 and 3 below: Rust, exports, parity; the C++ stays) and a
**cut task** (steps 2 and 3: facade, C++ bodies deleted, golden frozen). In M1 the
ports are #43 to #55 and the cut tasks #60 to #63, each cut task covering several
ports, so a port task never deletes C++ and a cut task never adds Rust logic. The
worked example is task #33, `src/kernel/src/ext2_extended_time.h`, which predates this
layout and did both steps in one task; copy its files, and take only the steps that
belong to your task. `portdb` is the coordination CLI from the worker prompt
(`portdb.py --agent <you>`).

**DB commands per status**

| Status | Command |
|---|---|
| queued to claimed | `portdb task claim N` (refused while deps are unmet; `task show N` lists them) |
| working | `portdb task checkin N --branch rust/<you>/<N>-<slug> --worktree <path>` at least hourly |
| stuck | `portdb task block N --reason "why"`, then `portdb next` |
| review | `portdb task review N`; a per-task receipt is needed only for some tasks (see **Review** below), then `portdb note add "sha, evidence" --task N --to <reviewer>` |
| owning a task already in review (the gate needs an owner) | `task requeue N`, `task claim N`, `task checkin N --branch ... --worktree ...`, `task review N` |
| merge | from the integration worktree, with the task owner as agent: `PORTDB_AGENT=<owner> build/rust-integ/scripts/rust_merge_queue.sh <branch> <N>`. It rebases onto `rust/integration`, runs the full gate on the rebased sha and fast-forwards; it prints the new integration sha and never moves your branch, so rebase onto that sha afterwards. See [docs/brook/rust-gate.md](../docs/brook/rust-gate.md) |
| done | the author, after the queue reports the merge: `portdb task done N` (`--evidence` for splits). The queue does not close the task: it only runs `unsafe mark-merged` and adds a note to it |

**0. Before writing anything**
- `portdb map search <words>` and `portdb category list`; note what you found
  on the task. Reuse what exists; never create a second name for a category.
- Read the C++ and its host test. A function over about 60 lines, or doing
  two jobs, with no `[split]` task: add one, depend on it, requeue.
- `scripts/rust_golden.py verify <module>` must pass on the untouched C++.
  No capture program yet: write one (corpus header plus capture, as #43 did
  for `ext2_options`), `capture`, check `verify` with clang and with
  `HOST_CXX=g++`, register `add_golden_test`, and commit that alone before
  any Rust.

**1. Port task (commit message: "Port X to Rust, with parity against the C++")**
- Corpus: move the capture program's inputs and record layout into
  `src/tests/rust_parity/<module>/<Module>Corpus.h`, include it from the capture
  program, and re-run `verify`: the golden must stay byte-identical.
- Rust: `rust/kernel/src/<top>/<child>/<Module>.rs`, one `mod` line per
  directory `mod.rs` (`file_systems/ext2/Ext2ExtendedTime.rs`).
  - Fix bare numerals and short names here, not in the C++ first: the golden
    pins the bytes. Every number becomes a TitleCase const with a purpose name.
  - Unit types from `brook_shared::units`. A missing one is added there (file,
    tests, a row in docs/brook/strong-types.md, the cbindgen `include` list,
    a width check in `test_rust_units_header`); #33 added `SecondsSinceEpoch`.
  - Keep the C++ validation order. Return `Result` with a module error enum;
    never panic: no `unwrap`, no unchecked indexing, checked arithmetic or a
    comment saying why it cannot overflow (`kernel-dev` traps on overflow).
  - Small single-job functions, why-comments, and the concept written up in
    `docs/os-concepts/<page>.md`, linked from the module doc comment.
  - A `#[cfg(test)]` test for every function (`scripts/check_rust_coverage.sh`).
- Exports: `rust/kernel/src/exports/<Module>Exports.rs`, value exports named
  `brook_rust_<top>_<module>_<verb>`. A value export may have a Rust test;
  a pointer-bearing one is tested only from C++ (parity, host test), and the
  exports directory is exempt from the coverage gate for that reason.
  Regenerate the header: `scripts/check_rust_interface_header.sh --update`.
  - Result convention: a `repr(C)` struct returned by value with the status
    field last: `succeeded: bool` for plain success or failure, or a
    `repr(i32)` `outcome` enum when the caller acts on the reason. Never both
    as status fields. `StrictGptHeaderOutcome` is an existing exception in
    shape: `header_decoded` reports whether the original populated the output
    header independently of its authoritative `result` status.
  - `bool` and enums cross only from Rust to C++. Values coming from C++ are
    taken as `u8`/`i32` (or unit types) and validated in Rust.
- Register each export, pointing `--line` at the `#[unsafe(no_mangle)]` line
  (not its SAFETY comment):
  `portdb unsafe add --file rust/kernel/src/exports/<Module>Exports.rs --line L --symbol <export> --task N --fingerprint auto --root . -j "why no caller contract"`.
- Parity: `src/tests/rust_parity/<module>/main.cpp` with `Compare` (C++
  against the export) and `Replay` (export against the golden), registered by
  `add_parity_test(NAME parity_<module> SOURCES ... GOLDEN <module>)`. Run it
  once with `BROOK_PARITY_CASES=1000000`.
- Code map: for each C++ symbol,
  `portdb sym map --id S... --rust brook_kernel::<path> --rust-file <file> --test <test> --desc "..." --aliases "..." --status tested`
  (aliases split on commas and spaces: write `i_mtime_extra`, not "mtime extra").
  New Rust-only items (helpers, exports, unit types):
  `portdb sym add-rust --rust <path> --rust-file <file> --desc "..." --aliases "..." --status tested --test <test> --task N`.
  The symbols become `replaced` in the cut task, not here.

**1b. Buffers and strings: pointer-bearing exports**

Any C++ parameter that is a pointer, array, buffer or C string. Worked
examples: task #43, `Ext2ParseBounded(const char* value, uint32_t length, ...)`
(`exports/Ext2OptionsExports.rs`, `src/kernel/src/rust_facade/Ext2Options.h`,
`src/tests/rust_parity/ext2_options/main.cpp`); for NUL-terminated strings
and scalar out-parameters task #49 (#103), `InjectParseRel(const char* s,
int32_t* dx, int32_t* dy)` (`exports/InjectParseExports.rs`,
`src/kernel/src/rust_facade/InjectParse.h`,
`src/tests/rust_parity/inject_parse/main.cpp`); and for an out-buffer task
#53 (#104), `LastLogEncode(uint8_t* file, ...)` (`exports/LastLogFormatExports.rs`,
`src/kernel/src/rust_facade/LastLogFormat.h`,
`src/tests/rust_parity/lastlog_format/`, `src/tests/test_lastlog_format_boundary/`);
and for pointers into an input buffer task #113, `DebugJobDecode(const uint8_t*
bytes, uint32_t size, DebugJobRequest* out)` (`exports/DebugJobWireExports.rs`,
`src/kernel/src/rust_facade/DebugJobWire.h`, `src/tests/rust_parity/debug_job_wire/`).
Full rules: docs/brook/unsafe-policy.md sections 4, 5.2 and 12.2.

- Export shape (copy the example): `pub unsafe extern "C" fn` taking
  `ForeignBytes` / `ForeignBytesMut` by value; a `/// # Safety` section with
  the ForeignBytes contract; one comment block with `// SAFETY:` and
  `// FACADE: src/kernel/src/rust_facade/<Module>.h#<Function>`; exactly one
  `unsafe { ForeignBoundary::readable_bytes(&value) }` block (only
  conversions, same FACADE line; the policy check enforces both). Then call
  the safe category function. A refused buffer returns the C++ failure value
  (the fallback, `succeeded: false`), never a panic. `ExportFrame` is for
  callbacks and state blocks: a byte slice already borrows the by-value
  `ForeignBytes`, so it cannot outlive the call.
- Three registry entries, one per site: `portdb unsafe fingerprint <file> --root .`
  lists the `attribute`, `unsafe_extern` and `block` lines; `unsafe add` each.
  The facade's text is in all three fingerprints: any facade edit needs
  `unsafe revise` and new votes. A facade helper the contract depends on gets
  its own `// FACADE:` line after the first, in both comment blocks, so it is
  fingerprinted too (C strings: `ForeignText.h#LendNulTerminatedText`).
- Lengths are validated at the boundary. The facade lends exactly the bytes
  the C++ original read, never more: the caller's explicit length
  (`size_t{length}`), or the original's own bound when it had one. The bound
  follows the C++, per function: where the original refused past it, Rust
  refuses; where it truncated (#53 clamps the payload to `LastLogPayloadMax`),
  the facade truncates before lending and Rust refuses anything longer as a
  broken contract. Rust never infers a length from another argument. `readable_bytes` checks null-with-length, over
  `isize::MAX` and wrap; the category code checks the length it needs
  (record size, bitmap bytes) before reading, with an error, not an index.
- No aliasing assumptions. Inputs are `ForeignBytes`; each output is its own
  `ForeignBytesMut`. The facade never lends one buffer as both; if the C++
  worked in place, the facade copies the input first. An export with inputs
  and outputs calls `ForeignBoundary::disjoint` on each input/output pair.
  For two exclusive buffers it calls `ForeignBoundary::disjoint_mut` on each
  pair. All overlap checks precede conversion. These checks see only the lent
  ranges, so the facade still vouches for the absence of other access during
  the call (no callback, no other CPU or DMA).
- NUL-terminated strings (#49). Rust never scans for a NUL. The facade lends
  `LendNulTerminatedText(text, BrookRust<Module>MaximumTextBytes)`
  (`src/kernel/src/rust_facade/ForeignText.h`), not `strnlen`: the kernel's
  freestanding `string.h` has none, and one helper keeps kernel and host
  alike. It reads at most `Bound + 1` bytes, never past the NUL, and lends
  the bytes before the NUL. `Bound` is a TitleCase `pub const` in the Rust
  module (`InjectParseMaximumTextBytes`), so cbindgen puts it in the
  generated header; Rust checks the length first and refuses `Bound + 1` as
  `TooLong` before reading a byte.
  - Choose `Bound` from what reaches the C++, not from what it reads: the
    original read to the NUL with no limit, so the bound is the longest text
    a real caller can pass (#49: 255, a whole debug command line; the
    arguments are a suffix of it). Name the buffers in the constant's
    comment. Longer text is refused; that is a declared deviation (below).
  - Where the original truncated instead (it read at most `Bound` bytes and
    used what it read), the facade lends
    `LendNulTerminatedTextTruncated(text, Bound)` from the same header: at
    most `Bound` bytes, never past the NUL, so Rust gets exactly what the C++
    read and refuses anything longer as a broken contract (#53's boot id,
    `LastLogBootIdBytes`). The bound follows the C++, per function.
  - A null string is lent as null with length 0, so Rust sees an empty text
    (the originals indexed it). Tell it apart from "" with `is_absent()`
    only if the C++ did.
- Out-buffers are written only on success: plan, then write.
  - Convert an output-only buffer with `ForeignBoundary::output_bytes`. It
    gives a `&mut [MaybeUninit<u8>]`, which is sound over the uninitialized
    stack and heap buffers C++ callers lend; safe code can write each byte
    (`MaybeUninit::write`) and never read one. `writable_bytes` is only for
    buffers the export also reads, and their facade states the bytes are
    initialized.
  - Split the category code in two. A plan function does every check and
    computes every size, small fixed header and checksum, returning
    `Result`. Then a write method copies bulk bytes from the source straight
    to the output and returns nothing. The rule: **no function that touches
    the out-buffer returns an error**, so a refused call never leaves it half
    written. A plan struct holds at most 256 bytes (kernel stacks are 32 KiB);
    bulk data stays in the source until written. A formatter with a
    variable-length result computes its exact length in the plan and checks
    the capacity there, before the first write.
  - Never read the output back. A checksum the C++ computed over bytes it
    had just written is computed from the sources instead, over exactly the
    same bytes, zero fill included where the C++ covered it; say so in a
    comment (#53's two CRCs).
  - Check the output size in the plan step too: #53 converts it to an exact
    `&mut [MaybeUninit<u8>; LastLogFileBytes]` before writing.
  - Return a `repr(C)` result (bytes written, status last). The facade passes
    the caller's buffer and capacity and nothing else.
  - The facade keeps the original signature, with one narrow exception
    (Fable, #104). A `void` function whose Rust port can refuse inputs the
    C++ could not report returns `[[nodiscard]] bool` instead, and only for
    that, never for convenience. In the port task the C++ original stays
    `void` and parity checks that the bool is true for every valid input. The
    caller change (skip the write, log once) is its own commit in the cut
    task, with a host test of the refused case and a per-task receipt.
- Scalar out-parameters (`int32_t*`, `uint8_t*`, `bool*`, #49) do not cross:
  Rust returns them in the `repr(C)` result and the facade writes them only
  when `succeeded` is true. If the original wrote some before it failed
  (#49: `InjectParseRel` wrote dx), that is a declared deviation: check that
  no caller reads an output after a failure, and say so in the facade.
- Pointers into an input (#113, `DebugJobDecode`'s argv/env/cwd). Rust never
  returns a pointer: it returns the offset of each string in the lent
  buffer, and the facade rebuilds `bytes + offset` into the caller's struct,
  so the pointers keep the original's lifetime (the caller's buffer) and
  Rust keeps nothing. A bounded table (64 + 64 + 1 there) comes back by value
  in the `repr(C)` result, decoded in place: one conversion block, no
  out-buffer of offsets and no second pass. Use the narrowest offset type
  the input's maximum allows, with a const assertion (`u16` for a 32 KiB
  request; the result is 280 bytes, a stated exception to the 256-byte
  stack guidance, Fable N911). Rust zeroes every slot, past the counts and
  after a refusal. The facade rebuilds the pointers in a helper of its own
  (`DebugJobRebuildRequest`) that refuses a count above its array and an
  offset at or past the length it lent, so a Rust bug cannot write past the
  C++ table or point outside the caller's buffer. A correct export never
  trips those checks, so test the helper directly with forged results
  (`src/tests/test_rust_facade_debug_job_wire/`). Golden records hold
  offsets, not addresses, so they replay against any placement.
- Parity through real buffers: every call gets its own heap buffer of exactly
  the lent length plus a guard byte chosen to change the result if read (#43:
  the digit '7'). Out-buffers and out-parameters start at a sentinel and go
  into the record, so a write on failure shows.
- C strings in parity (#49): place each string at the end of a readable page
  followed by a `PROT_NONE` page (`GuardedPage` in the #49 test). Text within
  the bound is laid out as text, NUL, guard digits; text past the bound is
  lent to the facade as exactly `Bound + 1` bytes with no NUL anywhere, so a
  facade that reads one byte more, or scans without a bound, faults. The
  corpus (and so the golden) holds commands padded to `Bound - 1` through
  `Bound + 2` and about `2 * Bound` that the C++ accepts, and the parity test
  `static_assert`s that the corpus bound equals the header constant.
- Declared deviations (#49: outputs untouched on failure; text past the bound
  refused) are written at the top of the parity test and applied in one
  function to the C++ outcome in compare mode and to the golden record in
  replay (`brook::parity::Main(argc, argv, suite, deviations)`). That
  function first decodes and re-encodes the golden record and fails unless
  it is byte-identical, so a decoding mistake cannot hide behind a deviation.
  A declared deviation always needs a per-task review receipt, whatever the
  task's tier: the merge queue refuses any change inside a parity test that
  declares deviations, before or after the change, until a receipt is in
  (#118).
- Reviewed hardening deviations from the #137 hygiene review: TPM `parse_response`
  requires a 12-byte or 22-byte supported command; strict GPT
  `check_copies` refuses an entry size below 128 bytes when entries exist. Both refuse an
  out-of-contract input before interpreting its contents. The existing valid
  parity records and caller outputs remain unchanged.
- Facade mutants, by hand, each failing compare and replay, with the counts in
  the commit message: length + 1, length - 1, buffer dropped (null, 0), and
  for out-buffers a write on failure and a wrong capacity. For C strings
  also: the NUL included in the length, the NUL ignored (bound + 1 always),
  a read one byte past the bound and an unbounded scan (both fault), a write
  to an out-parameter on failure, and in Rust `Bound + 1` accepted and
  `Bound` refused.
  When the C++ original never fails, parity has no failing case and cannot
  see a write on failure. A host test then calls the export directly with each
  refused input and checks that every byte of a sentinel-filled output is
  untouched (`test_lastlog_format_boundary`). The same test calls the facade
  too, for each refusal the facade can still produce; where its signature
  leaves none (#109: MakeGet and MakeShutdown take array references), say
  so in the test and test the export refusals directly. Each facade
  refusal must return its failure value (`false`) and leave the output
  untouched, so a facade that drops the export's result is caught. Name
  equivalent mutants in the commit message: #53's "NUL included in the
  boot id length" writes a 0 where the zero fill already is.
- Before its cutover the facade lives in `brook::rust_facade` next to the C++
  original; the cutover deletes the original body and adds
  `using rust_facade::<Function>;` to `namespace brook`.

#43 has no out-buffer and no C string. #49 (#103) settled the C-string and
scalar out-parameter rules above, and #53 (#104) the out-buffer rules.

**2. Cut task (commit message: "Cut X over to Rust: facade, C++ bodies deleted"; the ports it covers are merged first)**
- `src/kernel/src/rust_facade/<Module>.h`: the original signatures, each
  forwarding to its export and writing out-parameters only on success.
- The original header keeps its types and comments, loses the bodies, and
  includes the facade. Its host test stays unchanged and moves to
  `add_host_test_rust`.
- Find every other builder of the header and its host test:
  `git grep -n '<header>\|test_<module>' -- scripts '*CMakeLists.txt' '*.cmake'`.
  Each must now link Rust, or drop the step (#33 missed
  `scripts/test_large_ext2_helpers.sh`, which compiled the test by hand).
- Freeze the golden: delete the capture program, the corpus header and its
  `add_golden_test`; the parity test keeps only `Replay`, now calling the
  facade, with `add_parity_test(... GOLDEN <module> GOLDEN_ONLY)`
  (docs/brook/RustGoldens.md, "After the cutover"). Replay presets every
  out-parameter to a sentinel and marks the record when a failed call
  changed one. Prove it once by hand with a facade mutant that writes each
  out-parameter before checking for failure.
- Declare every test the cutover deletes with a `Removes-Test: <ctest name>`
  trailer on the commit that deletes it (#33: `golden_ext2_extended_time`);
  the gate refuses a candidate whose tests disappear undeclared.
- `python3 scripts/check_loader_closure.py` must pass.
- Code map: move each port task's symbols to this task with
  `portdb sym transfer --from-task <port id> --to-task <this id> --status replaced [--file F]`
  (never re-select them by `--cpp '*' --file`), then check that
  `portdb sym list --task <this id>` shows every port symbol as `replaced`.

**3. Verify, then review**
- While working: commit, then `scripts/rust_gate.sh --quick <sha>` (fmt, clippy for
  the host workspace, `brook_kernel` and `brook_loader`, `cargo test`, policy, coverage,
  interface header and unsafe registry; seconds when warm).
- Before asking to merge: the full `scripts/rust_gate.sh <sha>` on the committed, clean
  checkout. It adds the loader closure and loader hash checks, the host-test name check (declare a deliberate
  deletion with a `Removes-Test:` trailer), the Release build with its objects audit, a
  Debug kernel link, the panic-hook kernel, `ctest -LE stress`, and the QEMU boot smoke
  (plus the `net` and `rust-panic` scenarios when they apply). It sets the QEMU lock and
  memory itself. The queue runs the same script again on the rebased sha, so a pass here
  is what to expect there, not a substitute. Do not keep a hand list of checks: the
  script is the list, and [docs/brook/rust-gate.md](../docs/brook/rust-gate.md) explains it.
- Commit with the Brook Agent identity exported in the same command, then
  `portdb task review N`.

**Review.** Per Ian's 16 Dec ruling (DECISIONS-rust.md, "Review split"), a per-task
review receipt is needed only when the task tier is `hard`, `design` or `coordinator`,
or the change touches a path in `scripts/rust_review_paths.list`: concurrency, memory or
scheduler code (`src/kernel/src/{memory,sync,sched*}`, `scheduler_*`, `process*`, locks),
the gate, queue or check tooling, or new conventions (this file, `docs/brook/Rust*`).
Kernel code headed to hardware also needs one, but no path shows that: ask for the review
yourself. Other tasks (rote and
split ports, splits, tests, goldens, parity) merge on the full gate alone and are logged
as awaiting the periodic bulk review. Every new unsafe site still needs its registry
votes before the merge, receipt or not. A receipt is
`review-receipt: #<task> author=<you> reviewer=<reviewer> verdict=APPROVE sha=<branch tip>`
posted with `portdb note add ... --task N`. The reviewer is never the author and is from the other
vendor (`conventions.review_receipts`; for now Fable also reviews Claude-authored tasks); any later
commit needs a new one. An unknown or missing tier needs a receipt too. Every commit also carries a
`Port-Task: #<task>` trailer naming the task it is merged for; the queue refuses commits without one.
When one branch carries several tasks, merge them together (`rust_merge_queue.sh <branch> 102 43`):
each commit then names one of them, and each task needs its own receipt if it needs one at all.

## Unsafe and FFI

Full policy, API and worked examples: [docs/brook/unsafe-policy.md](../docs/brook/unsafe-policy.md).

**Where unsafe may live**
- `brook_kernel::runtime`: `KernelImports.rs` (the only `unsafe extern "C"`
  blocks, one per imported function, each with its own `#fn` FACADE line),
  `Panic.rs`, `Allocator.rs`, `KernelLog.rs` (safe), `ForeignBoundary.rs` and
  `ForeignStates.rs` (sealed zero-valid, tagged state blocks, first used by #51)
  exist. `ForeignCallbacks.rs` remains planned and needs a new callback design
  ruling under #123. The ARP facade iterates by returning one value view per call.
- Planned for M6 (drivers), not in the tree: `brook_kernel::memory::RawMemoryAccess`
  (today only the skeleton API in docs/brook/unsafe-policy.md): volatile/MMIO (`MmioRegion`), port
  I/O (`IoPortRange`), physical (`PhysicalMemoryRange`) and user copies. The
  capabilities are `!Send`/`!Sync`, owner-lifetime-bound and range-checked;
  mutation takes `&mut self`; raw device reads and writes are `unsafe fn`
  (a register write can program DMA); drivers use typed per-device register
  wrappers in `RawMemoryAccess/DeviceRegisters/`, whose unsafe constructor
  carries the DMA contract and whose safe methods expose only a reviewed
  register/value subset (M6).
- `brook_loader::runtime`.
- These central modules carry no `unsafe_code` lint; every site in them is
  registered, and `unsafe_op_in_unsafe_fn` and
  `clippy::undocumented_unsafe_blocks` are denied.
- `brook_kernel::exports`: `#![deny(unsafe_code)]`; each export item carries
  its own `#[allow(unsafe_code)]`, the only place that attribute is allowed.
- Every other module: `#![forbid(unsafe_code)]`.

**Names across the boundary**
- Exports: `brook_rust_<category>_<module>_<verb>`.
- C++ shims Rust calls: `brook_runtime_<verb>` in `src/kernel/src/rust_runtime.cpp`
  (no variadics; Rust never calls `KernelPanic` or `SerialPrintf` directly;
  the shim copies text into a bounded NUL-terminated buffer and uses `%s`,
  because the kernel formatter has no `%.*s`).
- Generated header types and constants are prefixed `BrookRust`
  (cbindgen `[export] prefix`).

**Exports** (`exports/<Module>Exports.rs`, plain items, no macro)
- Value export: `#[unsafe(no_mangle)] #[allow(unsafe_code)] pub extern "C" fn`,
  scalars and by-value `repr(C)` structs only. One registry entry.
- Pointer- or callback-bearing export: `pub unsafe extern "C" fn` with a
  `# Safety` section, a `// SAFETY:` paragraph and a
  `// FACADE: src/<area>/rust_facade/<Module>.h#<Function>` line above the
  attributes, and exactly one conversion block (same FACADE line) through
  `ForeignBoundary` (and `ForeignCallbacks` once it exists; enforced by the policy
  check, #19, not by the lint). Worked example and rules: step 1b (#43,
  `ext2_options.h`). Three registry entries: attribute, item, block.
- Bodies stay small: convert, call the safe category function, map the result.
  A pointer-bearing export's item fingerprint covers its body, so any edit
  re-opens its votes. A value export's only site (the attribute) covers the
  signature, not the body; that body is safe code under ordinary review.

**Boundary types**
- `ForeignBytes` / `ForeignBytesMut`: pointer + explicit length, borrowed for
  one call. Null with length 0 is the empty slice; null with a length, and a
  length over `isize::MAX` or wrapping, are errors (checked); `is_absent()`
  keeps null distinct from empty. Assumed (facade contract): one allocation,
  every byte initialized (padding-free records only), no concurrent or
  callback or DMA mutation, no overlap between inputs and outputs.
- Typed arrays cross as bytes and are decoded safely field by field; decoding
  never yields a pointer.
- Inbound flags are `u8` (`!= 0`), never `bool`; returned `bool` is fine.
- Results return by value as `repr(C)` structs; the facade fills C++
  out-parameters.
- Callbacks (planned with `ForeignCallbacks.rs`, not yet in the tree): `Option<unsafe extern "C" fn(context: *mut c_void, ...) -> i32>`
  + opaque context; `CallbackContinue = 0`, `CallbackStop = 1`; one wrapper
  type per signature in `ForeignCallbacks.rs`, its lifetime bound to the
  export's local `ExportFrame`; category code takes closures; no re-entry and
  no mutation of lent buffers from inside a callback.
- Stateful classes use the state-block or value-state facade (see
  [unsafe policy, section 7](../docs/brook/unsafe-policy.md#7-stateful-c-classes-state-block-and-value-state-facades)).
  Caller buffers are lent separately per call and never stored in the state.

  - State-block facade (`ForeignStates.rs`, first implemented in #51): C++
    owns an aligned byte block of `<Type>StateBytes` /
    `<Type>StateAlignment`, zeroed by a `constexpr` constructor (constant
    initialization kept, no Rust during static init), with copy and move
    deleted. The all-zero block is the valid empty state (sealed
    `unsafe trait ForeignStateType`). Rust owns the contents as a tagged
    `ForeignState<T>`: the tag is read raw first, published last on first
    mutable use, built from an explicit per-type literal and `LayoutRevision`
    (bumped on any incompatible change; offsets pinned by a test), never
    reset. The block crosses as `ForeignStateBlock` (or `ForeignStateView`
    for const methods), never as a byte slice. Construction parameters (ARP
    timing) stay C++ members passed per call. The facade holds the
    serializing lock.
  - Value-state facade (RouteReply, Fable N1004 on #50): the C++ facade
    keeps a state value matching Rust's `repr(C)` type, passes it by value
    and stores the state returned by each updating call. All five conditions
    must hold:

    1. Pointer-free plain integer state, with `u8` inbound flags, at most
       256 bytes.
    2. Validate the state on every entry against the call's parameters and
       fail closed if refused.
    3. Never read memory on the strength of the state. Use write-only,
       slice-bounded `MaybeUninit` output so forged state cannot cause Rust
       undefined behavior and its effects are limited to those possible
       through the original C++ members.
    4. The original C++ class was copyable and was neither a
       constant-initialized nor a lock-shared global. Such globals (ARP)
       keep the state-block facade.
    5. Kill a facade mutant that drops the returned state.

    For multi-message encoders, N1004 approves plan-then-write over a
    `ReplySink`. A plan containing by-value state is exempt from the normal
    256-byte plan cap, up to 512 bytes total with a const size assertion.
- No floats in FFI. Enums as `u32` with explicit values, decoded by
  `TryFrom`. Unit types are `repr(transparent)`. Mirrored layouts are size-
  and offset-asserted on both sides.

**Registry** (portdb `unsafe ...`)
- One entry per site, staged at proposal with
  `portdb unsafe add ... --fingerprint auto --root <worktree>`.
- Approved only by one astra and one fable vote on the current fingerprint,
  neither the proposer. Any change to the site, its comment or its facade's
  C++ needs `unsafe revise` and two new votes.
- When unsafe moves into a central function: register the central site, make
  the call site safe, then `unsafe retire ID -r "moved into ..."` in the same
  branch.

**Context rules**
- No Rust reachable from the NMI, #DF or #MC handlers.
- Panic handler: `PanicMessageBytes` = 512 stack buffer, no allocation, no
  unwinding.
- Never allocate in an ISR, NMI or #DF context; use `try_reserve` on syscall
  and driver paths. `GlobalAlloc` alignment above 64 returns null.

## Categories and naming

The category taxonomy is the DB (`portdb category list`); task #9 seeded the
children of the 23 top-level categories. Check it, and `portdb map search`,
before naming anything. A new child is added with
`portdb category add <Name> --parent <Top> --desc "..."`, which refuses
near-duplicates (prefix, abbreviation, small edit distance); override only
with `--force --reason`, which is logged. Category names are global: one
`Tests` or `Design` serves every parent.

**Layout**
- Directories are the snake_case form of the categories, two levels:
  `rust/kernel/src/<top_level>/<child>/`, e.g. `file_systems/ext2/`,
  `storage/trim/`, `networking/address_resolution/`. A `mod.rs` per
  directory lists one module per line, sorted.
- Files and modules are TitleCase full words naming the concept, usually the
  C++ concept name: `file_systems/ext2/Ext2ExtendedTime.rs`
  (`brook_kernel::file_systems::ext2::Ext2ExtendedTime::decode_extended_time`).
  `#[allow(non_snake_case)]` goes on each `mod` line.
- Exports: `brook_rust_<top_level>_<module>_<verb>` in snake_case, e.g.
  `brook_rust_storage_trim_visit_common_free_runs`; their file is
  `exports/<Module>Exports.rs`. Facades: `src/<area>/rust_facade/<Module>.h`.
- Task `area` fields are `Top/Child` (`Storage/Trim`).
- Functions and variables are snake_case full words; types TitleCase;
  constants TitleCase with a purpose name (CODE-RULES 8).

**Full words.** No abbreviations from `rust/policy/abbreviations.txt` as a
whole word or as a snake_case / TitleCase component (`vmem`, `ctx`,
`buf_len`, `MsgQueue` all fail). Standard acronyms are words and are allowed,
written as words in TitleCase (`Acpi`, `PciConfig`) and lower case in
snake_case: ACPI, AHCI, AML, APIC, ARP, ATA, CPU, DMA, DRM, EFI, ELF, ESP,
FAT, GPT, GPU, HDA, HID, I/O (`io`), IP, IPC, IRQ, LBA, MAC, MMIO, MSI, NTFS,
NVMe, OSS, PCI, PCR, RAM, SMBIOS, SSD, TCP, TLB, TPM, TRIM, TSC, UDP, UEFI,
USB, UUID, VFS, xHCI. Protocol and format names that are proper nouns (ext2,
netlink, virtio, lz4, epoll, futex, memfd) are allowed. The m0-policy check
(#19) enforces the denylist; the acronym list here is its allowlist.

**Syscall grouping.** `Syscalls` holds only the ABI: entry and dispatch
(`Syscalls/Dispatch`), errno (`Syscalls/ErrorNumbers`), Linux ABI helpers
(`Syscalls/LinuxCompatibility`) and the Brook number space
(`Syscalls/BrookExtensions`). Each handler lives in its area's category:

| Group | `src/kernel/src/syscall_*.cpp` | Category |
|---|---|---|
| Files and paths | open, rw, fd, file_ops, ioctl | FileSystems/FileDescriptors |
| | path | FileSystems/PathResolution |
| | stat, dir, xattr | FileSystems/FileMetadata |
| | mount | FileSystems/VirtualFileSystem |
| Event waiting | epoll, poll, eventfd, timerfd | Synchronization/EventWaiting |
| Memory | memory | Memory/VirtualMemory |
| | memfd | Memory/AnonymousFiles |
| Processes and signals | process, kcmp | Processes/ProcessLifecycle |
| | exec | Processes/ProgramLoading |
| | cred | Processes/Credentials |
| | ptrace, strace | Processes/ProcessTracing |
| | signal | Processes/Signals |
| Scheduling | sched | Scheduling/ThreadPolicies |
| | futex | Synchronization/Futexes |
| Timing | time | Timing/WallClock |
| | timing | Timing/Timers |
| Sockets | socket | Networking/Sockets |
| | unix_socket | Networking/UnixDomainSockets |
| IPC | pipe, sysv_ipc | Processes/InterprocessCommunication |
| System | sysinfo | Diagnostics/SystemInformation |
| | maintenance_block | Storage/MaintenanceBlockDevices |
| Brook-specific | brook_desktop, brook_wm | Display/WindowManagement |
| | brook_gpu, drm | Graphics/DirectRenderingManager |
| | dsp | Audio/OpenSoundSystem |
| | brook_system | split by area at port time (profiler, crash entry, input, system messages, paging, audio, AHCI) |
| Shared helpers | common | Syscalls/ErrorNumbers (errno), the rest to Utilities or the owning area |

A file mixing areas (`syscall_brook_system.cpp`, `syscall_common.cpp`) is
split by area when it is ported, never placed whole in one category.

## Locking, IRQs and allocation

Full design: [docs/brook/locking.md](../docs/brook/locking.md).

- C++ locks stay the implementation until M8. `SpinLock<T>`,
  `IrqSpinLock<T>`, `KernelMutex<T>` and `KernelReadWriteLock<T>`
  (`runtime/Locks.rs`) are field-for-field mirrors of the C++ locks
  (const-initialized as the C++ init functions do, offsets asserted both
  sides) driven through `brook_runtime_*` shims.
- Tokens (`runtime/ExecutionContext.rs`): `ProcessContext` exists only with
  a live scheduled process and no spinlock held; sleeping needs
  `&ProcessContext`. Spinlocks are scoped closures,
  `lock.with(&mut process, |data, atomic| ...)`, so sleeping inside does not
  compile, nesting is LIFO (IRQ state restored only after the closure) and
  nothing escapes. `irq_spin_lock!(lock, process, |data, irqs| ...)` records
  the real file and line. Sleeping locks keep guards. Compile-fail tests
  cover the rules.
- `Sync`: `T: Send` for spin and mutex locks, `T: Send + Sync` for the
  read-write lock; guards are `!Send`.
- Locks stay with their C++ data until the whole module is cut over; facade
  exports run under the caller's lock (stated in a `// LOCK CONTEXT:` line,
  part of the fingerprint) and never take it. LockWatch and `g_lockDiag` are
  diagnostics, never proof of ownership.
- Allocation is fallible-only and bounded (`runtime/Allocation.rs`:
  `try_box` incl. zero-sized types, `try_push`, `try_extend_from_slice` for
  `T: Copy`, ...). Allocating or freeing with IF=0 or under an IRQ lock
  panics in `kernel-dev`; owned values leave IRQ sections before they drop.
  User copies take `&ProcessContext`.
- Per-CPU data: `PerCpuLocal<T>` (own slot, `&mut` under a unique
  `&mut IrqsOff`) or `PerCpuShared<T: AtomicOnly>` (shared, remote allowed),
  never both. C++ objects are `ForeignHandle<Tag>` or counted references,
  never state.
