# The Rust gate and the merge queue

## Purpose

How a Rust-port change gets into `rust/integration`: what the gate checks,
how the merge queue serializes merges, and what to do when either refuses.
Read it before your first merge request, or when a gate run fails.

## Concept

**One gate, one sha.** `scripts/rust_gate.sh <sha>` runs every check on one
committed, clean checkout. It runs the Cargo and policy steps first. All of
them run, so one pass reports every finding:

- `cargo fmt --check`;
- clippy with `-D warnings` for the host workspace (all targets), for
  `brook_kernel` on `x86_64-unknown-none` (`kernel-release`), and for
  `brook_loader` on `x86_64-unknown-uefi`;
- `cargo test`;
- the policy, coverage and interface-header checks;
- the unsafe registry check.

`--quick` stops there; it takes seconds when warm and is well under two
minutes cold. The full gate goes on to the following steps, stopping at the
first failure:

1. the PCR4 loader closure and loader hash checks, against the base;
2. the non-shipping BROOKINV OVMF acceptance, building both normal and
   forced-panic variants in fresh directories under the build lock, then
   booting disposable FAT media and private OVMF variable copies under the
   QEMU lock (512 MiB guest memory);
3. the host-test name check: every test registered at the base must still
   be registered (see below);
4. the Release build (`build.sh Release`, at most `-j8`, under
   `/tmp/brook-build.lock`), whose objects audit runs after the kernel link;
5. a Debug kernel link, so Debug-only link breaks are caught (it never boots);
6. a `BROOK_RUST_PANIC_TEST_HOOK=ON` kernel build;
7. the host tests (`ctest -LE stress -j8`, see below);
8. the QEMU boot smoke, plus the `net` scenario when networking files
   changed, and the `rust-panic` scenario on the hook kernel. QEMU runs one
   guest at a time (`/tmp/brook-qemu.lock`) with 8 GB of memory.

The networking smoke uses the disposable NIXSTORE image at
`/data/Programming/Codex/Brook/build/net-smoke-nix.img` by default (under
`GATE_BUILD_ROOT` if configured). An explicit `BROOK_NIX_DISK` selects another
fixture. The source may be prepared by copying a disposable Nix disk with the
curl store closure and running `scripts/update_nix_disk.sh --tools` on the copy
in the dev shell. The shared desktop disk must not be refreshed for this gate.
Before launch, the gate checks for an executable, nonempty `/nix/bin/curl`;
missing fixtures fail with a provisioning message. Under the QEMU lock the
gate makes a private sparse/reflink copy. QEMU's writable Nix drive and any
refresh affect only the copy.
The HTTPS fetch and curl exit-status assertion are unchanged.

The gate waits while `free -g` shows less than 8 GB available.

**Loader inventory (#42 / #134).** The one-use #132 closure exceptions
were consumed by #42 and removed in #134. The loader's CMake wiring, inventory
implementation and generated header now receive the ordinary strict closure
check. BROOKINV remains off by default. The full gate invokes
`scripts/test_rust_loader_qemu.py --build` for both inventory variants and
requires the greeting, complete boot-variable report and forced-panic message
in their respective boots. The independent shipping loader hash gate still
runs for every port, and the loader exports directory follows the same export
policy as the kernel exports directory.

**Caching.** Each step that passes is recorded in
`build/rust-gate/<tree sha>.txt` (under the shared build root). A rerun on
an identical tree skips those steps. The unsafe-registry step is the
exception and always runs, because the port DB can change while the tree
does not. The merge queue keeps its own cache,
`build/rust-gate-queue-state`. It never skips a step on a pass recorded by an
author's run, which may have used other tool or environment overrides.

Build directories carry a stamp naming the tree they hold. A step that needs
build output rebuilds whenever the stamp names another tree, even if the
build step itself is cached. The warm queue worktree builds many trees.

**Flakes and regressions.** The host tests run once in full. Any failures
are rerun once, by name:

- a test that fails again is a regression;
- a test that passes the rerun must then pass 5 more solo runs. One quiet
  rerun alone would let a race that fails 30% of runs through 91% of the
  time. A failure in those runs is a regression too;
- a test that passes all 5 is `FLAKY`. The gate passes, but the host-tests
  pass is not cached, so the next run tries the test again. After the merge,
  the queue files a portdb blocker for claude-coordinator naming the test,
  the merged sha and the logs. It is a blocker, not a halt.

The verbose output of every failing test is saved as
`gate-logs/<run>.test.<name>.first.log` (and `.rerun.log`, `.confirm.log`),
with the ctest logs beside it, so nothing lives only in a scratch build
directory.

**Tests that disappear.** The rerun rule cannot see a test that is no longer
registered, for example one lost to a build option, a glob or an `if()`
block. `scripts/check_test_names.py` configures `src/tests/host` from fresh
archives of the base and the candidate, and compares their `ctest -N`
lists. Both lists use the gate's own selection (`HOST_TEST_SELECTION`,
`-LE stress`), so a test relabelled `stress` counts as gone. A name missing from the candidate fails the gate unless a commit in
base..candidate carries a `Removes-Test: <name>` trailer naming it. Several
names may share one trailer, separated by commas. A deliberate deletion, such
as a golden capture removed at its cutover (#33), declares itself this way;
deleting the `add_test` line alone is not enough.

The name lists are cached per tree and selection, next to the step cache.
The trailers live in commit messages, not in the tree, so they are read
fresh on every run, and the step is cached per base..candidate range.

**The merge queue.** `scripts/rust_merge_queue.sh <branch> <task> [<task>...]`
is the only way a task branch merges. Give several task ids when one branch
carries several tasks, for example a port and its split. Each task is then
re-read and checked, and each commit must name one of them. Run it from the
integration worktree (`build/rust-integ/scripts/rust_merge_queue.sh`), so the
merge rules are the merged ones and not the copy on the branch being merged.
The queue refuses to run from any other copy. Under
`/tmp/brook-rust-merge.lock`, held from the first git operation to the end,
it:

1. refuses while merging is halted, on dirty trees, and on any commit not
   authored and committed as `Brook Agent <noreply@brook.invalid>`. The
   refusal prints the fix: export the identity in the same command as the
   rebase or commit. It also refuses any commit without a
   `Port-Task:` trailer naming one of the tasks being merged (one trailer may
   list several, `#12, #13`), and prints the `rebase --exec` that adds it;
2. rebases the branch in the warm worktree `build/rust-gate-queue` and
   checks the rebased commits' identity again;
3. runs the full gate on that exact rebased sha. The queue merges this
   rebased sha, not the receipted tip. When the rebase is not a no-op the two
   differ, and the full gate on the rebased sha is what covers the
   difference;
4. re-reads the task. It must still be the caller's, in progress or in
   review, and an M(n+1) task needs tag `rust-mN`. When the change needs
   per-task review (see "Review split" below), there must also be an
   other-vendor APPROVE receipt at the branch tip;
5. runs `portdb gate-check` immediately before the fast-forward. It exits 3
   on an ABORT or an unapproved or changed unsafe site;
6. fast-forwards `rust/integration`;
7. runs `portdb unsafe mark-merged`. If that fails, the queue writes the halt
   file, adds a coordinator blocker, posts an MC alert and exits 3. Nothing
   merges until the coordinator clears the halt file;
8. prints the new `rust/integration` sha. It never moves the author's
   branch or worktree, because agents share worktrees; the author rebases
   onto that sha.

Requests wait on the lock, so a merge never invalidates a gate that is
running. A stray `brook_tmp_disk.img` at a checkout root is old run-qemu
scratch (#83), and never counts as a change.

**Review split.** This follows Ian's 16 Dec ruling in DECISIONS-rust.md.
On 15 and 16 Dec, every bug review caught was in concurrency, memory,
gate tooling or new conventions. Routine ports are covered mechanically by
goldens, parity and the gate. A per-task receipt is therefore needed only
when one of these holds:

- the task's tier is hard, design or coordinator, or is unknown or missing
  (the queue fails closed);
- the change touches a path in `scripts/rust_review_paths.list`. The list
  has one regular expression per line and covers:
  - memory, sync, scheduler, process and lock code;
  - the central unsafe runtime, `rust/kernel/src/runtime/`;
  - the gate, check, build and smoke tooling, and the Rust build glue;
  - the conventions: `rust/README.md`, and the Rust, unsafe-policy and
    strong-types pages in `docs/brook/`;
  - the shared parity and golden harness: `src/tests/rust_parity/common/`,
    `src/tests/goldens/common/`, and shared headers and scripts in
    `src/tests/goldens/capture/`.
- the change touches a parity test that declares deviations from the C++
  at the base or at the candidate, whatever the tier (#118). A deviation
  is a decision to differ from the C++ that golden replay then accepts.
  `scripts/check_parity_deviations.py` finds these tests: any file in the
  test's directory, whatever its suffix, that names `DeclaredDeviations`,
  or calls `Main` or `Replay` with a fourth argument. Comments and strings
  do not count, and a call it cannot parse counts as a declaration. A file
  directly in `src/tests/rust_parity/`, outside any test directory, always
  counts. Every changed file in such a directory then needs a receipt, so
  adding, editing or dropping a deviation is reviewed; the changed files
  are listed with `--no-renames`, so moving a declaring test elsewhere
  still matches by its old paths. The queue runs the detector from its own
  scripts directory, and a tree it cannot scan refuses the merge.

  The detector cannot see, and bulk review covers instead:
  - a macro or alias that forwards to `Main`, such as
    `RUN(argc, argv, suite, hook)` or `auto run = &Main`;
  - a parity main outside `src/tests/rust_parity/`;
  - a deviation applied only to the C++ side in compare mode, with no hook
    passed to `Main`. Golden replay against the unchanged golden still
    fails for it.

The changed files are listed with `--no-renames`, so a file moved out of a
listed directory still matches by its old path. The queue reads the list
from its own scripts directory, so a branch cannot relax its own check. An
unreadable list, an invalid pattern, or a list with no patterns refuses the
merge.
Everything else (rote, split and review tiers off the list) merges on the
full gate alone. Each such merge appends one line to the bulk-review ledger,
`notes/rust-port/bulk-review-ledger.txt`:
`<time> task=#N tier=T author=A range=<base>..<merged>`. The bulk reviewer
reads it as ranges. Unsafe sites are unaffected: gate-check still refuses
any site without its registry votes.

**Mainline sync.** `scripts/rust_mainline_sync.sh <ref>` is the
coordinator's merge of the C++ mainline. It works like the queue, but:

- it makes a merge commit;
- it runs the gate with `--mainline-merge`, so the loader closure and hash
  rules, which do not apply to mainline, are skipped;
- it has no task to re-read;
- only `claude-coordinator` may run it, and only on a commit reachable from
  `main`. Otherwise any agent could pass a task branch as the "mainline ref"
  and skip review.

### Mainline sync procedure (coordinator)

**What mainline is.** `main` is the latest **confirmed** C++ trial,
fast-forwarded. A trial branch (for example `claude/t38`) becomes mainline
only after it is RTX- or Dell-CONFIRMED, its new commits pass the
secrets and identity scan (noreply authors only; no keys, tokens, LAN
addresses or agent notes), and `main` fast-forwards to it and is pushed to
origin. Never sync an unconfirmed trial, and never point
`GATE_MAINLINE_BRANCH` at a trial branch to get around this.

**When.** Daily, and before each milestone tag (`rust-mN`).

**Steps.**

1. Land the confirmed trial on `main` (fast-forward only, then
   `git push origin main`). Moving `main` deploys nothing: devices update
   only from explicitly staged signed packages.
2. Merge the approved task branches first, so the sync does not leave a
   large rebase for them.
3. As `PORTDB_AGENT=claude-coordinator`, from the integration worktree, run
   `scripts/rust_mainline_sync.sh main`. It waits for the merge lock, so do
   not wrap it in `flock` yourself. Exit 1 means it refused or the gate
   failed: nothing moved. Exit 3 means it merged but the unsafe registry
   disagrees: halt, file a blocker and raise an MC alert.
4. `portdb sym import --prune --repo <integration worktree>`, then
   `portdb sym list --gone`. A gone row that is linked or mapped must be
   reconciled (`sym map --id OLD --superseded-by NEW --status replaced`).
5. Push `rust/integration` after the same identity and secrets scan.
6. Post one note to all: branch owners rebase onto the sync commit at their
   next queue run. Name any hot files the sync touched (usually the
   `CMakeLists.txt` files).
7. Run the queue once on the next ordinary branch (or a docs-only control
   branch) and check that the loader closure and loader hash checks compare
   against the post-sync base. If they flag a file that only mainline
   changed, that is a gate bug: fix it in a gate task, never waive it.

**First sync (#41, 21 Dec).** main 11db5d3b0 (T38 62dcfe348 plus two
test-only fixes) merged at c31693dad. Two mainline faults showed up only
under the gate, because a trial build runs neither: the standalone kernel
tests no longer linked (bd1a8ef4d), and the entry-state audit had not
modelled a new LAPIC timer argument (11db5d3b0, Fable-approved). Before
moving `main`, run `scripts/build.sh Release` on the trial commit so the
sync does not find such faults first.

## Where in the code

| What | Where |
|---|---|
| The gate | `scripts/rust_gate.sh` |
| Merge queue / mainline sync | `scripts/rust_merge_queue.sh`, `scripts/rust_mainline_sync.sh` |
| Host-test run with one rerun (FLAKY / REGRESSION) | `scripts/rust_gate_ctest.sh` |
| Review path list (needs a per-task receipt) | `scripts/rust_review_paths.list` |
| Parity tests that declare deviations (need a per-task receipt) | `scripts/check_parity_deviations.py` |
| Disappeared-test check | `scripts/check_test_names.py` (controls: `src/tests/test_check_scripts/test_check_test_names.py`, ctest `check_test_names_controls`) |
| Shared steps (lock, halt, identity, gate-check, ff, mark-merged) | `scripts/rust_gate_lib.sh` |
| Controls (stubbed gate, scratch repo and DB) | `src/tests/test_check_scripts/test_rust_merge_queue.py` (ctest `rust_merge_queue_controls`) |
| Controls (scratch CTest project) | `src/tests/test_check_scripts/test_rust_gate_ctest.py` (ctest `rust_gate_ctest_controls`) |
| Logs | `notes/rust-port/gate-logs/<run>.*` |
| Halt and pending files | `/tmp/brook-rust-gate-halted`, `/tmp/brook-rust-gate-pending` |

`scripts/rust_bootstrap_gate.sh` is retired and forwards to the queue.

## Links

- [unsafe-policy.md](unsafe-policy.md): the registry that gate-check and
  mark-merged enforce.
- [rust-port.md](rust-port.md): the port as a whole.
- Task #32 (m0-gate) owns this page.
