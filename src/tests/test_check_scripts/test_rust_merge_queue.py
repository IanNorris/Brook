#!/usr/bin/env python3
"""Controls for scripts/rust_merge_queue.sh and scripts/rust_mainline_sync.sh (task #32).

Each case builds a scratch repository (an integration worktree on
rust/integration plus task worktrees), a scratch port DB, and a stub in place
of scripts/rust_gate.sh, then drives the real queue script. The stub can run a
hook in the middle of the "gate" (raise an ABORT, requeue the task, revise an
unsafe entry), which is how the races the queue must catch are made
deterministic. Needs git, flock and the real portdb tool (PORTDB_TOOL); it
fails rather than skips when they are missing.
"""

from __future__ import annotations

import os
import re
import shutil
import sqlite3
import stat
import subprocess
import sys
import tempfile
import textwrap
import threading
import unittest
from pathlib import Path

RepositoryRoot = Path(__file__).resolve().parents[3]
sys.path.insert(0, str(RepositoryRoot / "scripts"))
sys.dont_write_bytecode = True
import check_parity_deviations  # noqa: E402  (the detector the queue runs, task #118)
QueueScript = RepositoryRoot / "scripts" / "rust_merge_queue.sh"
MainlineScript = RepositoryRoot / "scripts" / "rust_mainline_sync.sh"
PortDbTool = Path(os.environ.get("PORTDB_TOOL", "/data/Programming/Brook/notes/rust-port/portdb.py"))
Author = "codex-sol"
AgreedIdentity = {"GIT_AUTHOR_NAME": "Brook Agent", "GIT_COMMITTER_NAME": "Brook Agent",
                  "GIT_AUTHOR_EMAIL": "noreply@brook.invalid", "GIT_COMMITTER_EMAIL": "noreply@brook.invalid"}
OtherIdentity = {"GIT_AUTHOR_NAME": "Brook Agent", "GIT_COMMITTER_NAME": "Someone Else",
                 "GIT_AUTHOR_EMAIL": "noreply@brook.invalid", "GIT_COMMITTER_EMAIL": "someone@example.invalid"}
# A "gate" long enough for a second request to start while the first holds the lock.
OverlapSeconds = "2"
MergedExit, RefusedExit, UsageExit, HaltedExit = 0, 1, 2, 3


def unsafe_rust(name: str) -> str:
    """One registrable unsafe site at line 3 of the file."""
    return (f"pub fn {name}() {{\n    // SAFETY: {name} is only reached after the check.\n"
            f"    unsafe {{ core::hint::unreachable_unchecked() }}\n}}\n")


StubGate = textwrap.dedent("""\
    #!/usr/bin/env bash
    # Stand-in for scripts/rust_gate.sh: records when it ran and what it was given,
    # optionally runs a hook mid-gate, then passes or fails as told.
    sha="${!#}"
    echo "start $(date +%s.%N) ${sha} $*" >> "${STUB_TRACE}"
    echo "state-dir ${GATE_STATE_DIR:-unset}" >> "${STUB_TRACE}"
    # A flaky test that passed its confirmation runs, as rust_gate_ctest.sh reports one.
    if [ -n "${STUB_FLAKY:-}" ]; then echo "${STUB_FLAKY}" > "${GATE_LOG_DIR}/${GATE_RUN_ID}.flaky.txt"; fi
    if [ -n "${STUB_GATE_HOOK:-}" ]; then bash -c "${STUB_GATE_HOOK}" || exit 9; fi
    sleep "${STUB_GATE_SECONDS:-0}"
    echo "end $(date +%s.%N) ${sha}" >> "${STUB_TRACE}"
    exit "${STUB_GATE_EXIT:-0}"
""")

# portdb wrapper that makes `unsafe mark-merged` report a DB/integration disagreement.
FailingMarkMerged = textwrap.dedent("""\
    #!/usr/bin/env python3
    import os, sys
    if "mark-merged" in sys.argv:
        print("stub: the unsafe registry disagrees with integration", file=sys.stderr)
        sys.exit(3)
    os.execv(sys.executable, [sys.executable, os.environ["REAL_PORTDB_TOOL"], *sys.argv[1:]])
""")


class MergeQueueControls(unittest.TestCase):
    def setUp(self) -> None:
        for tool in ("git", "flock", "bash"):
            self.assertIsNotNone(shutil.which(tool), f"{tool} is required")
        self.assertTrue(PortDbTool.is_file(), f"portdb tool not found at {PortDbTool} (set PORTDB_TOOL)")
        self.directory = Path(tempfile.mkdtemp(prefix="brook-merge-queue-"))
        self.integration = self.directory / "integ"
        self.trace = self.directory / "gate-trace.txt"
        self.mc_calls = self.directory / "mc-calls.txt"
        stub = self.write_executable("stub_gate.sh", StubGate)
        mc = self.write_executable("mc", f'#!/usr/bin/env bash\necho "$*" >> {self.mc_calls}\n')
        self.environment = {
            **os.environ, **AgreedIdentity,
            "PORTDB_PATH": str(self.directory / "port.db"), "PORTDB_TOOL": str(PortDbTool),
            "GATE_NO_NIX": "1", "GATE_INTEG_WORKTREE": str(self.integration),
            "GATE_QUEUE_WORKTREE": str(self.directory / "queue"), "GATE_LOG_DIR": str(self.directory / "logs"),
            "GATE_MERGE_LOCK": str(self.directory / "merge.lock"),
            "GATE_HALT_FILE": str(self.directory / "halted"), "GATE_PENDING_FILE": str(self.directory / "pending"),
            "GATE_RUST_GATE_CMD": str(stub), "GATE_MC_BIN": str(mc), "GATE_LOCK_WAIT_SECONDS": "120",
            "STUB_TRACE": str(self.trace), "GATE_QUEUE_STATE_DIR": str(self.directory / "queue-state"),
            "GATE_MAINLINE_BRANCH": "mainline", "GATE_REVIEW_LEDGER": str(self.directory / "ledger.txt"),
            # The scripts under test live in this checkout, not in the scratch integration worktree.
            "GATE_ALLOW_ANY_SCRIPT_COPY": "1",
        }
        for name in ("PORTDB_AGENT", "IN_NIX_SHELL"):
            self.environment.pop(name, None)
        self.portdb("coord", "init")
        self.integration.mkdir()
        self.git(self.integration, "init", "-q", "-b", "rust/integration")
        self.commit(self.integration, {"README": "integration\n", "rust/Base.rs": "pub fn base() {}\n"}, "base")

    def tearDown(self) -> None:
        shutil.rmtree(self.directory, ignore_errors=True)

    # --- helpers ---------------------------------------------------------------

    def write_executable(self, name: str, text: str) -> Path:
        path = self.directory / name
        path.write_text(text)
        path.chmod(path.stat().st_mode | stat.S_IXUSR)
        return path

    def git(self, worktree: Path, *arguments: str, identity: dict[str, str] | None = None) -> str:
        result = subprocess.run(["git", "-C", str(worktree), *arguments], capture_output=True, text=True,
                                env={**self.environment, **(identity or AgreedIdentity)})
        self.assertEqual(result.returncode, 0, result.stderr)
        return result.stdout.strip()

    def commit(self, worktree: Path, files: dict[str, str], message: str,
               identity: dict[str, str] | None = None) -> str:
        for relative, text in files.items():
            (worktree / relative).parent.mkdir(parents=True, exist_ok=True)
            (worktree / relative).write_text(text)
        self.git(worktree, "add", "-A")
        self.git(worktree, "commit", "-q", "-m", message, identity=identity)
        return self.git(worktree, "rev-parse", "HEAD")

    def portdb(self, agent: str, *arguments: str) -> str:
        result = subprocess.run([sys.executable, str(PortDbTool), "--agent", agent, *arguments],
                                capture_output=True, text=True, env=self.environment)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        return result.stdout

    def task_branch(self, name: str, files: dict[str, str], identity: dict[str, str] | None = None,
                    approve: bool = True, milestone: str = "M0", tier: str | None = None) -> tuple[str, int, Path]:
        """A branch with one commit, its in-progress task, and (by default) an APPROVE receipt at its tip."""
        branch = f"rust/{Author}/{name}"
        worktree = self.directory / f"wt-{name}"
        self.git(self.integration, "worktree", "add", "-q", "-b", branch, str(worktree), "rust/integration")
        task = int(self.portdb("coord", "--json", "task", "add", name, "--kind", "infra", "--milestone", milestone)
                   .split('"id":')[1].split("}")[0])
        tip = self.commit(worktree, files, f"{name}\n\nPort-Task: #{task}", identity)
        self.portdb(Author, "task", "claim", str(task))
        self.portdb(Author, "task", "start", str(task))
        if tier:
            # Set directly: claiming a hard task needs a tier grant this scratch DB does not have.
            self.sql_write("UPDATE tasks SET tier=? WHERE id=?", (tier, task))
        if approve:
            self.receipt(task, tip)
        return branch, task, worktree

    def receipt(self, task: int, sha: str, reviewer: str = "claude-fable", author: str = Author,
                verdict: str = "APPROVE") -> None:
        self.portdb(reviewer, "note", "add", "--task", str(task),
                    f"review-receipt: #{task} author={author} reviewer={reviewer} verdict={verdict} sha={sha}")

    def register_unsafe(self, worktree: Path, relative: str) -> int:
        """Register the site at line 3 of the file and approve it with both votes."""
        output = self.portdb("codex-proposer", "--json", "unsafe", "add", "--file", relative, "--line", "3",
                             "-j", "test site", "--fingerprint", "auto", "--root", str(worktree))
        site = int(output.split('"id":')[1].split(",")[0].split("}")[0])
        fingerprint = self.sql("SELECT fingerprint FROM unsafe_uses WHERE id=?", (site,))[0][0]
        for agent, role in (("codex-astra", "astra"), ("claude-fable", "fable")):
            self.portdb(agent, "unsafe", "vote", str(site), "--reviewer", role, "--approve",
                        "--fingerprint", fingerprint)
        return site

    def sql_write(self, query: str, parameters: tuple) -> None:
        with sqlite3.connect(self.environment["PORTDB_PATH"]) as connection:
            connection.execute(query, parameters)

    def sql(self, query: str, parameters: tuple = ()) -> list[tuple]:
        with sqlite3.connect(self.environment["PORTDB_PATH"]) as connection:
            return connection.execute(query, parameters).fetchall()

    def queue(self, branch: str, task: int | tuple[int, ...], **extra: str) -> subprocess.CompletedProcess[str]:
        tasks = [str(each) for each in (task if isinstance(task, tuple) else (task,))]
        return subprocess.run(["bash", str(QueueScript), branch, *tasks], capture_output=True, text=True,
                              env={**self.environment, "PORTDB_AGENT": Author, **extra})

    def integration_head(self) -> str:
        return self.git(self.integration, "rev-parse", "HEAD")

    def assert_refused(self, result: subprocess.CompletedProcess[str], message: str) -> None:
        self.assertEqual(result.returncode, RefusedExit, result.stdout + result.stderr)
        self.assertIn(message, result.stdout + result.stderr)

    # --- merges ------------------------------------------------------------------

    def test_merge_lands_and_marks_sites(self) -> None:
        branch, task, worktree = self.task_branch("one", {"rust/One.rs": unsafe_rust("one")})
        tip = self.git(worktree, "rev-parse", "HEAD")
        site = self.register_unsafe(worktree, "rust/One.rs")
        result = self.queue(branch, task)
        self.assertEqual(result.returncode, MergedExit, result.stdout + result.stderr)
        head = self.integration_head()
        # The author's branch and worktree are never moved; the queue prints the sha to rebase onto.
        self.assertEqual(self.git(worktree, "rev-parse", "HEAD"), tip)
        self.assertIn(f"rust/integration is now {head}", result.stdout)
        self.assertEqual(self.sql("SELECT merged_commit FROM unsafe_uses WHERE id=?", (site,)), [(head,)])
        self.assertIn(f"--base {self.git(self.integration, 'rev-parse', 'HEAD~1')}", self.trace.read_text())

    def test_concurrent_requests_serialize_and_both_land(self) -> None:
        # Two branches with different unsafe sites: each passes gate-check and each is marked merged.
        first = self.task_branch("first", {"rust/First.rs": unsafe_rust("first")})
        second = self.task_branch("second", {"rust/Second.rs": unsafe_rust("second")})
        sites = [self.register_unsafe(first[2], "rust/First.rs"), self.register_unsafe(second[2], "rust/Second.rs")]
        results: dict[str, subprocess.CompletedProcess[str]] = {}
        threads = [threading.Thread(target=lambda b=b, t=t: results.__setitem__(b, self.queue(b, t,
                                    STUB_GATE_SECONDS=OverlapSeconds))) for b, t, _ in (first, second)]
        for thread in threads:
            thread.start()
        for thread in threads:
            thread.join()
        for result in results.values():
            self.assertEqual(result.returncode, MergedExit, result.stdout + result.stderr)
        events = [line.split() for line in self.trace.read_text().splitlines() if line.startswith(("start", "end"))]
        self.assertEqual([event[0] for event in events], ["start", "end", "start", "end"])  # never overlapping
        self.assertTrue((self.integration / "rust/First.rs").exists() and (self.integration / "rust/Second.rs").exists())
        merged = self.sql("SELECT merged_commit FROM unsafe_uses WHERE id IN (?, ?)", tuple(sites))
        self.assertTrue(all(commit for (commit,) in merged), merged)

    # --- refusals during the gate --------------------------------------------------

    def test_task_requeued_during_gate_is_refused(self) -> None:
        branch, task, _ = self.task_branch("requeued", {"rust/R.rs": "pub fn r() {}\n"})
        before = self.integration_head()
        hook = f"{sys.executable} {PortDbTool} --agent {Author} task requeue {task} -r test"
        self.assert_refused(self.queue(branch, task, STUB_GATE_HOOK=hook), "not in_progress or review")
        self.assertEqual(self.integration_head(), before)

    def test_abort_raised_during_gate_refuses_the_fast_forward(self) -> None:
        branch, task, _ = self.task_branch("aborted", {"rust/A.rs": "pub fn a() {}\n"})
        before = self.integration_head()
        hook = f"{sys.executable} {PortDbTool} --agent coord abort raise -r test"
        self.assert_refused(self.queue(branch, task, STUB_GATE_HOOK=hook), "gate-check refused the merge")
        self.assertEqual(self.integration_head(), before)

    def test_unsafe_entry_revised_during_gate_refuses_the_fast_forward(self) -> None:
        branch, task, worktree = self.task_branch("revised", {"rust/V.rs": unsafe_rust("revised")})
        site = self.register_unsafe(worktree, "rust/V.rs")
        before = self.integration_head()
        hook = (f"{sys.executable} {PortDbTool} --agent codex-proposer unsafe revise {site} "
                f"--fingerprint {'ab' * 32}")
        self.assert_refused(self.queue(branch, task, STUB_GATE_HOOK=hook), "gate-check refused the merge")
        self.assertEqual(self.integration_head(), before)

    def test_mark_merged_failure_alerts_and_halts_the_next_request(self) -> None:
        branch, task, _ = self.task_branch("halting", {"rust/H.rs": "pub fn h() {}\n"})
        wrapper = self.write_executable("portdb_failing_mark.py", FailingMarkMerged)
        result = self.queue(branch, task, PORTDB_TOOL=str(wrapper), REAL_PORTDB_TOOL=str(PortDbTool),
                            STUB_FLAKY="test_socket_lifetime")
        self.assertEqual(result.returncode, HaltedExit, result.stdout + result.stderr)
        self.assertTrue(Path(self.environment["GATE_HALT_FILE"]).exists())
        self.assertIn("ALERT: mark-merged failed", self.mc_calls.read_text())
        # The mark-merged alert, and the flaky test of the merge that stands.
        blockers = [description for (description,) in self.sql("SELECT description FROM blockers")]
        self.assertEqual(len(blockers), 2, blockers)
        self.assertEqual(sum("test_socket_lifetime" in description for description in blockers), 1)
        later = self.task_branch("later", {"rust/L.rs": "pub fn l() {}\n"})
        self.assert_refused(self.queue(later[0], later[1]), "GATE HALTED")

    # --- refusals before the gate ------------------------------------------------------

    def test_failing_gate_merges_nothing(self) -> None:
        branch, task, _ = self.task_branch("failing", {"rust/F.rs": "pub fn f() {}\n"})
        before = self.integration_head()
        self.assert_refused(self.queue(branch, task, STUB_GATE_EXIT="1"), "the gate failed")
        self.assertEqual(self.integration_head(), before)

    def test_non_brook_agent_committer_is_refused_with_the_fix(self) -> None:
        branch, task, _ = self.task_branch("identity", {"rust/I.rs": "pub fn i() {}\n"}, identity=OtherIdentity)
        result = self.queue(branch, task)
        self.assert_refused(result, "committer=Someone Else")
        self.assertIn("in the SAME command as the rebase or commit", result.stdout + result.stderr)
        self.assertFalse(self.trace.exists())  # refused before the gate ran

    def test_missing_receipt_is_refused(self) -> None:
        # An untiered task fails closed: it needs a receipt like a hard one.
        branch, task, _ = self.task_branch("unreviewed", {"rust/U.rs": "pub fn u() {}\n"}, approve=False)
        self.assert_refused(self.queue(branch, task), "no other-vendor APPROVE review receipt")
        self.assert_refused(self.queue(branch, task), "needed: unknown tier")

    # --- review split (Ian, 16 Dec) -----------------------------------------------------

    def ledger_lines(self) -> list[str]:
        ledger = Path(self.environment["GATE_REVIEW_LEDGER"])
        return ledger.read_text().splitlines() if ledger.exists() else []

    def test_rote_task_off_the_review_list_merges_without_a_receipt(self) -> None:
        branch, task, _ = self.task_branch("rote", {"rust/kernel/src/file_systems/Ext2Time.rs": "pub fn t() {}\n"},
                                           approve=False, tier="rote")
        base = self.integration_head()
        result = self.queue(branch, task)
        self.assertEqual(result.returncode, MergedExit, result.stdout + result.stderr)
        head = self.integration_head()
        self.assertEqual(len(self.ledger_lines()), 1, self.ledger_lines())
        self.assertIn(f"task=#{task} tier=rote author={Author} range={base}..{head}", self.ledger_lines()[0])

    def test_rote_task_touching_memory_needs_a_receipt(self) -> None:
        branch, task, worktree = self.task_branch("rote-memory", {"src/kernel/src/memory/page_pool.cpp": "int p;\n"},
                                                  approve=False, tier="rote")
        result = self.queue(branch, task)
        self.assert_refused(result, "needed: touches 1 review-list path(s), e.g. src/kernel/src/memory/page_pool.cpp")
        self.receipt(task, self.git(worktree, "rev-parse", "HEAD"))
        merged = self.queue(branch, task)
        self.assertEqual(merged.returncode, MergedExit, merged.stdout + merged.stderr)
        self.assertEqual(self.ledger_lines(), [])  # a reviewed merge is not queued for bulk review

    def test_hard_tier_task_needs_a_receipt(self) -> None:
        branch, task, _ = self.task_branch("hard", {"rust/kernel/src/file_systems/Ext2Time.rs": "pub fn t() {}\n"},
                                           approve=False, tier="hard")
        self.assert_refused(self.queue(branch, task), "needed: tier hard")

    def test_candidate_cannot_relax_the_review_list(self) -> None:
        # The list comes from the queue's own scripts directory, not from the branch being merged.
        branch, task, _ = self.task_branch("relax", {"scripts/rust_review_paths.list": "# nothing is sensitive\n",
                                                     "src/kernel/src/sync/kmutex.cpp": "int m;\n"},
                                           approve=False, tier="rote")
        self.assert_refused(self.queue(branch, task), "needed: touches 2 review-list path(s)")

    def test_unreadable_review_list_fails_closed(self) -> None:
        branch, task, _ = self.task_branch("no-list", {"rust/kernel/src/file_systems/Ext2Time.rs": "pub fn t() {}\n"},
                                           approve=False, tier="rote")
        result = self.queue(branch, task, GATE_REVIEW_PATHS=str(self.directory / "missing.txt"))
        self.assert_refused(result, "cannot read the review path list")

    def test_moving_a_memory_file_out_of_its_directory_needs_a_receipt(self) -> None:
        # Rename detection would list only the new, unlisted name.
        self.commit(self.integration, {"src/kernel/src/memory/heap.cpp": "int heap_size = 1;\n" * 20}, "memory file")
        branch, task, worktree = self.task_branch("move-out", {"rust/kernel/src/file_systems/Ext2Time.rs": "pub fn t() {}\n"},
                                                  approve=False, tier="rote")
        self.git(worktree, "mv", "src/kernel/src/memory/heap.cpp", "src/kernel/src/heap_moved.cpp")
        (worktree / "src/kernel/src/heap_moved.cpp").write_text("int heap_size = 2;\n" + "int heap_size = 1;\n" * 19)
        self.git(worktree, "commit", "-q", "-am", f"move\n\nPort-Task: #{task}")
        self.assert_refused(self.queue(branch, task), "e.g. src/kernel/src/memory/heap.cpp")

    def test_review_list_without_patterns_fails_closed(self) -> None:
        patterns = self.directory / "comments-only.txt"
        patterns.write_text("# every pattern was deleted\n\n")
        branch, task, _ = self.task_branch("empty-list", {"rust/kernel/src/file_systems/Ext2Time.rs": "pub fn t() {}\n"},
                                           approve=False, tier="rote")
        self.assert_refused(self.queue(branch, task, GATE_REVIEW_PATHS=str(patterns)), "has no patterns")

    def test_invalid_review_pattern_fails_closed(self) -> None:
        patterns = self.directory / "bad-patterns.txt"
        patterns.write_text("^src/(unclosed\n")
        branch, task, _ = self.task_branch("bad-list", {"rust/kernel/src/file_systems/Ext2Time.rs": "pub fn t() {}\n"},
                                           approve=False, tier="rote")
        self.assert_refused(self.queue(branch, task, GATE_REVIEW_PATHS=str(patterns)), "has an invalid pattern")

    def test_commit_without_the_port_task_trailer_is_refused(self) -> None:
        branch, task, worktree = self.task_branch("trailer", {"rust/X.rs": "pub fn x() {}\n"})
        self.commit(worktree, {"rust/X.rs": "pub fn x() { y(); }\n"}, "follow-up without a trailer")
        self.receipt(task, self.git(worktree, "rev-parse", "HEAD"))
        result = self.queue(branch, task)
        self.assert_refused(result, f"must carry 'Port-Task: #{task}'")
        self.assertIn("follow-up without a trailer", result.stdout + result.stderr)
        self.assertIn("--trailer", result.stdout + result.stderr)  # the fix is printed
        self.assertFalse(self.trace.exists())  # refused before the gate

    def test_trailer_naming_another_task_is_refused_and_a_list_is_accepted(self) -> None:
        branch, task, worktree = self.task_branch("other-task", {"rust/X.rs": "pub fn x() {}\n"})
        self.commit(worktree, {"rust/Y.rs": "pub fn y() {}\n"}, f"shared work\n\nPort-Task: #{task + 1000}")
        self.receipt(task, self.git(worktree, "rev-parse", "HEAD"))
        self.assert_refused(self.queue(branch, task), f"must carry 'Port-Task: #{task}'")
        self.git(worktree, "commit", "-q", "--amend", "-m", f"shared work\n\nPort-Task: #{task + 1000}, #{task}")
        self.receipt(task, self.git(worktree, "rev-parse", "HEAD"))
        result = self.queue(branch, task)
        self.assertEqual(result.returncode, MergedExit, result.stdout + result.stderr)

    def test_review_list_covers_the_named_areas(self) -> None:
        # The real list (scripts/rust_review_paths.list) against paths of each kind the ruling names,
        # and against routine port paths that must stay off it.
        patterns = [line for line in (QueueScript.parent / "rust_review_paths.list").read_text().splitlines()
                    if line.strip() and not line.lstrip().startswith("#")]
        listed = lambda path: any(re.search(pattern, path) for pattern in patterns)
        sensitive = ["src/kernel/src/memory/page_pool.cpp", "src/kernel/src/sync/kmutex.cpp", "src/kernel/src/scheduler.cpp",
                     "src/kernel/src/process.cpp", "src/kernel/src/spinlock.h", "src/kernel/src/file_locks.cpp",
                     "rust/kernel/src/memory/mod.rs", "rust/kernel/src/runtime/ForeignBoundary.rs",
                     "rust/kernel/src/runtime/Panic.rs", "scripts/rust_gate.sh", "scripts/rust_merge_queue.sh",
                     "scripts/check_test_names.py", "scripts/smoke-test.sh", "scripts/build.sh", "scripts/rust_golden.py",
                     "cmake/BrookRust.cmake", "cmake/BrookRustCargo.cmake", "rust/kernel/cbindgen.toml",
                     "rust/Cargo.toml", "rust/kernel/Cargo.toml", "rust/.cargo/config.toml", "rust/README.md",
                     "rust/Cargo.lock", "shell.nix", "nix/rust-toolchain.nix", "scripts/check-module-symbols.sh",
                     "docs/brook/RustGoldens.md", "docs/brook/rust-gate.md", "docs/brook/rust-port.md",
                     "docs/brook/rust-objects-audit.md", "docs/brook/unsafe-policy.md", "docs/brook/strong-types.md",
                     "src/tests/test_check_scripts/test_rust_merge_queue.py", "scripts/rust_review_paths.list",
                     "src/tests/rust_parity/common/Parity.h", "src/tests/goldens/common/GoldenWriter.h",
                     "src/tests/goldens/capture/CaptureHelpers.h", "scripts/check_parity_deviations.py"]
        routine = ["rust/kernel/src/file_systems/Ext2Time.rs", "src/kernel/src/fs/ext2_time.cpp",
                   "src/tests/test_ext2_time/main.cpp", "src/kernel/src/clock_overlay.cpp", "docs/brook/code-map.md",
                   "src/tests/rust_parity/tpm_wire/main.cpp", "src/tests/goldens/capture/tpm_wire.cpp",
                   "src/tests/goldens/rust/tpm_wire.bin"]
        self.assertEqual([path for path in sensitive if not listed(path)], [])
        self.assertEqual([path for path in routine if listed(path)], [])

    # --- declared parity deviations (#118) ---------------------------------------------

    ParityTest = "src/tests/rust_parity/sample_port"
    PlainMain = 'int main(int argc, char** argv) {\n    return brook::parity::Main(argc, argv, {"sample", Compare, Replay});\n}\n'
    DeviatingMain = ('int main(int argc, char** argv) {\n    return brook::parity::Main(argc, argv, {"sample", Compare, Replay},'
                     ' GoldenWithDeclaredDeviations);\n}\n')

    def test_rote_task_adding_a_declared_deviation_needs_a_receipt(self) -> None:
        self.commit(self.integration, {f"{self.ParityTest}/main.cpp": self.PlainMain}, "parity test without deviations")
        branch, task, worktree = self.task_branch("deviate", {f"{self.ParityTest}/main.cpp": self.DeviatingMain},
                                                  approve=False, tier="rote")
        result = self.queue(branch, task)
        self.assert_refused(result, "needed: declared parity deviations: 1 path(s) in a test that declares them, "
                                    f"e.g. {self.ParityTest}/main.cpp")
        self.receipt(task, self.git(worktree, "rev-parse", "HEAD"))
        merged = self.queue(branch, task)
        self.assertEqual(merged.returncode, MergedExit, merged.stdout + merged.stderr)
        self.assertEqual(self.ledger_lines(), [])

    def test_rote_task_editing_a_declaring_test_needs_a_receipt(self) -> None:
        # The deviation itself may live in any file of the test: editing the corpus header of a test that
        # declares deviations is refused too, and so is dropping the declaration.
        self.commit(self.integration, {f"{self.ParityTest}/main.cpp": self.DeviatingMain,
                                       f"{self.ParityTest}/Corpus.h": "int corpus;\n"}, "parity test with deviations")
        branch, task, _ = self.task_branch("edit-deviating", {f"{self.ParityTest}/Corpus.h": "int corpus = 1;\n"},
                                           approve=False, tier="rote")
        self.assert_refused(self.queue(branch, task), f"e.g. {self.ParityTest}/Corpus.h")
        branch, task, _ = self.task_branch("drop-deviation", {f"{self.ParityTest}/main.cpp": self.PlainMain},
                                           approve=False, tier="rote")
        self.assert_refused(self.queue(branch, task), "needed: declared parity deviations")

    def test_rote_task_on_a_parity_test_without_deviations_merges(self) -> None:
        # The data control: a deviation-free parity test stays routine, even beside a declaring test whose name
        # is a prefix of its own, and a comment naming the hook is no declaration.
        plain = f"{self.ParityTest}_two/main.cpp"
        self.commit(self.integration, {plain: self.PlainMain, f"{self.ParityTest}/main.cpp": self.DeviatingMain},
                    "parity tests with and without deviations")
        edited = "// No DeclaredDeviations: Main(argc, argv, suite, hook) is not used here.\n" + self.PlainMain
        branch, task, _ = self.task_branch("plain", {plain: edited}, approve=False, tier="rote")
        result = self.queue(branch, task)
        self.assertEqual(result.returncode, MergedExit, result.stdout + result.stderr)
        self.assertEqual(len(self.ledger_lines()), 1, self.ledger_lines())

    def test_moving_a_declaring_test_and_dropping_the_declaration_needs_a_receipt(self) -> None:
        # With rename detection only the new, now deviation-free directory would be listed.
        self.commit(self.integration, {f"{self.ParityTest}/main.cpp": self.DeviatingMain}, "parity test with deviations")
        branch, task, worktree = self.task_branch("move-deviating", {"rust/Moved.rs": "pub fn m() {}\n"},
                                                  approve=False, tier="rote")
        self.git(worktree, "mv", self.ParityTest, f"{self.ParityTest}_moved")
        self.commit(worktree, {f"{self.ParityTest}_moved/main.cpp": self.PlainMain}, f"move\n\nPort-Task: #{task}")
        self.assert_refused(self.queue(branch, task), f"e.g. {self.ParityTest}/main.cpp")

    def test_a_file_directly_in_the_parity_directory_needs_a_receipt(self) -> None:
        branch, task, _ = self.task_branch("loose", {"src/tests/rust_parity/Hooks.hh": "int hooks;\n"},
                                           approve=False, tier="rote")
        self.assert_refused(self.queue(branch, task), "e.g. src/tests/rust_parity/Hooks.hh")

    def test_a_detector_failure_refuses_the_merge(self) -> None:
        failing = self.write_executable("failing_detector.py", "#!/usr/bin/env python3\nimport sys\nsys.exit(2)\n")
        branch, task, _ = self.task_branch("no-scan", {"rust/kernel/src/file_systems/Ext2Time.rs": "pub fn t() {}\n"},
                                           approve=False, tier="rote")
        result = self.queue(branch, task, GATE_PARITY_DEVIATIONS_TOOL=str(failing))
        self.assert_refused(result, "cannot scan")
        self.assertEqual(self.ledger_lines(), [])

    # --- several tasks on one branch ---------------------------------------------------

    def two_task_branch(self) -> tuple[str, int, int, Path]:
        """A branch whose two commits belong to two tasks (a port and its split, say)."""
        branch, first, worktree = self.task_branch("pair", {"rust/A.rs": "pub fn a() {}\n"}, approve=False)
        second = int(self.portdb("coord", "--json", "task", "add", "pair-split", "--kind", "infra", "--milestone", "M0")
                     .split('"id":')[1].split("}")[0])
        self.portdb(Author, "task", "claim", str(second))
        self.portdb(Author, "task", "start", str(second))
        tip = self.commit(worktree, {"rust/B.rs": "pub fn b() {}\n"}, f"split\n\nPort-Task: #{second}")
        self.receipt(first, tip)
        self.receipt(second, tip)
        return branch, first, second, worktree

    def test_branch_carrying_two_tasks_merges_when_both_are_named(self) -> None:
        branch, first, second, _ = self.two_task_branch()
        result = self.queue(branch, (first, second))
        self.assertEqual(result.returncode, MergedExit, result.stdout + result.stderr)
        for task in (first, second):
            notes = self.sql("SELECT body FROM notes WHERE task_id=? AND body LIKE 'merge queue %'", (task,))
            self.assertEqual(len(notes), 1, (task, notes))

    def test_branch_carrying_two_tasks_is_refused_for_one(self) -> None:
        branch, first, _, _ = self.two_task_branch()
        self.assert_refused(self.queue(branch, first), f"must carry 'Port-Task: #{first}'")

    def test_every_task_of_a_shared_branch_is_rechecked(self) -> None:
        branch, first, second, _ = self.two_task_branch()
        self.portdb(Author, "task", "requeue", str(second), "-r", "test")
        self.assert_refused(self.queue(branch, (first, second)), f"task #{second} is 'queued'")

    def test_non_numeric_task_id_is_a_usage_error(self) -> None:
        # A typo such as "#43" or "43," must not reach portdb or the Port-Task match.
        branch, task, _ = self.task_branch("usage", {"rust/X.rs": "pub fn x() {}\n"})
        for bad in ("#" + str(task), f"{task},", "abc"):
            result = subprocess.run(["bash", str(QueueScript), branch, str(task), bad], capture_output=True, text=True,
                                    env={**self.environment, "PORTDB_AGENT": Author})
            self.assertEqual(result.returncode, UsageExit, result.stdout + result.stderr)
            self.assertIn(f"task ids are numbers, not '{bad}'", result.stderr)
        self.assertFalse(self.trace.exists())

    def test_queue_refuses_a_copy_outside_the_integration_worktree(self) -> None:
        branch, task, _ = self.task_branch("copy", {"rust/X.rs": "pub fn x() {}\n"})
        result = self.queue(branch, task, GATE_ALLOW_ANY_SCRIPT_COPY="")
        self.assert_refused(result, "run the merge scripts from the integration worktree")
        self.assertFalse(self.trace.exists())

    # --- run log ---------------------------------------------------------------------------

    def test_run_log_does_not_hold_the_merge_lock(self) -> None:
        # A stray child of the gate keeps stdout, and so tee, alive after the queue exits. tee must
        # not hold the lock (fd 9), or the next request would wait for that child.
        pid_file = self.directory / "stray.pid"
        branch, task, _ = self.task_branch("stray-child", {"rust/X.rs": "pub fn x() {}\n"})
        environment = {**self.environment, "PORTDB_AGENT": Author,
                       "STUB_GATE_HOOK": f"sleep 60 & echo $! > {pid_file}"}
        try:
            with open(self.directory / "first.out", "w") as output:
                first = subprocess.run(["bash", str(QueueScript), branch, str(task)], stdout=output,
                                       stderr=subprocess.STDOUT, env=environment)
            self.assertEqual(first.returncode, MergedExit, (self.directory / "first.out").read_text())
            later = self.task_branch("after-stray", {"rust/Y.rs": "pub fn y() {}\n"})
            second = self.queue(later[0], later[1], GATE_LOCK_WAIT_SECONDS="3")
            self.assertEqual(second.returncode, MergedExit, second.stdout + second.stderr)
        finally:
            if pid_file.exists():
                subprocess.run(["kill", pid_file.read_text().strip()], capture_output=True)

    def test_dirty_author_worktree_is_refused(self) -> None:
        branch, task, worktree = self.task_branch("dirty", {"rust/D.rs": "pub fn d() {}\n"})
        (worktree / "rust/D.rs").write_text("pub fn d() { changed(); }\n")
        self.assert_refused(self.queue(branch, task), "has uncommitted changes")

    def test_stray_disk_image_is_ignored(self) -> None:
        branch, task, worktree = self.task_branch("stray", {"rust/S.rs": "pub fn s() {}\n"})
        (worktree / "brook_tmp_disk.img").write_bytes(b"\0" * 512)
        (self.integration / "brook_tmp_disk.img").write_bytes(b"\0" * 512)
        result = self.queue(branch, task)
        self.assertEqual(result.returncode, MergedExit, result.stdout + result.stderr)
        self.assertIn("ignoring stray brook_tmp_disk.img", result.stdout)

    # --- receipt, ownership and milestone guards (one control each) ------------------------

    def test_request_changes_after_approve_at_the_same_tip_is_refused(self) -> None:
        branch, task, worktree = self.task_branch("rejected", {"rust/X.rs": "pub fn x() {}\n"})
        self.receipt(task, self.git(worktree, "rev-parse", "HEAD"), verdict="REQUEST_CHANGES")
        self.assert_refused(self.queue(branch, task), "is not APPROVE")

    def test_same_vendor_receipt_is_refused(self) -> None:
        # Only Fable may review another Claude's work; a Codex reviewer of a Codex author does not count.
        branch, task, worktree = self.task_branch("same-vendor", {"rust/X.rs": "pub fn x() {}\n"}, approve=False)
        self.receipt(task, self.git(worktree, "rev-parse", "HEAD"), reviewer="codex-astra")
        self.assert_refused(self.queue(branch, task), "no other-vendor APPROVE review receipt")

    def haiku_task(self, name: str) -> tuple[str, int, Path]:
        branch, task, worktree = self.task_branch(name, {"rust/X.rs": "pub fn x() {}\n"}, approve=False)
        self.sql_write("UPDATE tasks SET owner=? WHERE id=?", ("claude-haiku-1", task))
        return branch, task, worktree

    def test_opus_receipt_for_a_haiku_author_merges(self) -> None:
        # Ian, 17 Dec: Opus reviews Haiku-authored tasks.
        branch, task, worktree = self.haiku_task("haiku-opus")
        self.receipt(task, self.git(worktree, "rev-parse", "HEAD"), reviewer="claude-coordinator",
                     author="claude-haiku-1")
        result = self.queue(branch, task, PORTDB_AGENT="claude-haiku-1")
        self.assertEqual(result.returncode, MergedExit, result.stdout + result.stderr)

    def test_sonnet_receipt_for_a_haiku_author_is_refused(self) -> None:
        branch, task, worktree = self.haiku_task("haiku-sonnet")
        self.receipt(task, self.git(worktree, "rev-parse", "HEAD"), reviewer="claude-sonnet-1",
                     author="claude-haiku-1")
        self.assert_refused(self.queue(branch, task, PORTDB_AGENT="claude-haiku-1"),
                            "no other-vendor APPROVE review receipt")

    def test_opus_receipt_for_a_non_haiku_claude_author_is_refused(self) -> None:
        branch, task, worktree = self.task_branch("sonnet-opus", {"rust/X.rs": "pub fn x() {}\n"}, approve=False)
        self.sql_write("UPDATE tasks SET owner=? WHERE id=?", ("claude-sonnet-1", task))
        self.receipt(task, self.git(worktree, "rev-parse", "HEAD"), reviewer="claude-coordinator",
                     author="claude-sonnet-1")
        self.assert_refused(self.queue(branch, task, PORTDB_AGENT="claude-sonnet-1"),
                            "no other-vendor APPROVE review receipt")

    def claude_opus_task(self, name: str, tier: str = "hard") -> tuple[str, int, Path]:
        """A task owned by claude-opus, with no receipt yet (tier hard needs one)."""
        branch, task, worktree = self.task_branch(name, {"rust/X.rs": "pub fn x() {}\n"}, approve=False, tier=tier)
        self.sql_write("UPDATE tasks SET owner=? WHERE id=?", ("claude-opus", task))
        return branch, task, worktree

    def test_opus_review_receipt_for_a_claude_opus_author_merges(self) -> None:
        # 22-23 Dec (DECISIONS-rust.md): claude-opus-review reviews every Claude author.
        branch, task, worktree = self.claude_opus_task("opus-author")
        self.receipt(task, self.git(worktree, "rev-parse", "HEAD"), reviewer="claude-opus-review", author="claude-opus")
        result = self.queue(branch, task, PORTDB_AGENT="claude-opus")
        self.assertEqual(result.returncode, MergedExit, result.stdout + result.stderr)

    def test_claude_opus_with_its_own_receipt_is_refused(self) -> None:
        branch, task, worktree = self.claude_opus_task("opus-self")
        self.receipt(task, self.git(worktree, "rev-parse", "HEAD"), reviewer="claude-opus", author="claude-opus")
        self.assert_refused(self.queue(branch, task, PORTDB_AGENT="claude-opus"),
                            "no other-vendor APPROVE review receipt")
        self.assertFalse(self.trace.exists())  # refused before the gate ran

    def test_claude_opus_review_reviewing_itself_is_refused(self) -> None:
        branch, task, worktree = self.claude_opus_task("opus-review-self")
        self.sql_write("UPDATE tasks SET owner=? WHERE id=?", ("claude-opus-review", task))
        self.receipt(task, self.git(worktree, "rev-parse", "HEAD"), reviewer="claude-opus-review",
                     author="claude-opus-review")
        self.assert_refused(self.queue(branch, task, PORTDB_AGENT="claude-opus-review"),
                            "no other-vendor APPROVE review receipt")
        self.assertFalse(self.trace.exists())  # refused before the gate ran

    def test_missing_receipt_is_refused_before_the_gate(self) -> None:
        # The pre-gate check: a task with no receipt never reaches the (stub) gate.
        branch, task, _ = self.claude_opus_task("opus-missing")
        self.assert_refused(self.queue(branch, task, PORTDB_AGENT="claude-opus"),
                            "no other-vendor APPROVE review receipt")
        self.assertFalse(self.trace.exists())

    def test_stale_receipt_is_refused_before_the_gate(self) -> None:
        branch, task, worktree = self.claude_opus_task("opus-stale")
        self.receipt(task, self.git(worktree, "rev-parse", "HEAD"), reviewer="claude-opus-review", author="claude-opus")
        self.commit(worktree, {"rust/X.rs": "pub fn x() { later(); }\n"}, f"after the review\n\nPort-Task: #{task}")
        self.assert_refused(self.queue(branch, task, PORTDB_AGENT="claude-opus"),
                            "no other-vendor APPROVE review receipt")
        self.assertFalse(self.trace.exists())

    def test_rust_facade_cut_needs_a_receipt_even_when_rote(self) -> None:
        # Every cut edits a facade under rust_facade/, so a rote cut is on the review list (task #167).
        branch, task, worktree = self.task_branch("facade-cut", {"src/kernel/src/rust_facade/Memory.h": "// cut\n"},
                                                  approve=False, tier="rote")
        self.assert_refused(self.queue(branch, task), "no other-vendor APPROVE review receipt")
        self.assertFalse(self.trace.exists())
        self.receipt(task, self.git(worktree, "rev-parse", "HEAD"))
        result = self.queue(branch, task)
        self.assertEqual(result.returncode, MergedExit, result.stdout + result.stderr)

    def test_approve_at_an_older_sha_is_refused(self) -> None:
        branch, task, worktree = self.task_branch("moved-on", {"rust/X.rs": "pub fn x() {}\n"})
        self.commit(worktree, {"rust/X.rs": "pub fn x() { unreviewed(); }\n"}, f"after the review\n\nPort-Task: #{task}")
        self.assert_refused(self.queue(branch, task), "no other-vendor APPROVE review receipt")

    def test_receipt_for_another_author_is_refused(self) -> None:
        branch, task, worktree = self.task_branch("wrong-author", {"rust/X.rs": "pub fn x() {}\n"}, approve=False)
        self.receipt(task, self.git(worktree, "rev-parse", "HEAD"), author="codex-other")
        self.assert_refused(self.queue(branch, task), "no other-vendor APPROVE review receipt")

    def test_request_from_a_non_owner_is_refused(self) -> None:
        branch, task, _ = self.task_branch("not-mine", {"rust/X.rs": "pub fn x() {}\n"})
        self.assert_refused(self.queue(branch, task, PORTDB_AGENT="codex-other"), "is owned by 'codex-sol'")

    def test_later_milestone_needs_the_previous_tag(self) -> None:
        branch, task, _ = self.task_branch("m1-work", {"rust/X.rs": "pub fn x() {}\n"}, milestone="M1")
        self.assert_refused(self.queue(branch, task), "tag rust-m0 does not exist yet")
        self.git(self.integration, "tag", "rust-m0")
        result = self.queue(branch, task)
        self.assertEqual(result.returncode, MergedExit, result.stdout + result.stderr)

    def test_halt_file_refuses_every_request(self) -> None:
        Path(self.environment["GATE_HALT_FILE"]).write_text("mark-merged failed earlier\n")
        branch, task, _ = self.task_branch("halted", {"rust/X.rs": "pub fn x() {}\n"})
        result = self.queue(branch, task)
        self.assert_refused(result, "GATE HALTED")
        self.assertIn("mark-merged failed earlier", result.stderr)
        self.assertFalse(self.trace.exists())

    def test_leftover_pending_file_halts_the_queue(self) -> None:
        Path(self.environment["GATE_PENDING_FILE"]).write_text("task #9 abc ff from def\n")
        branch, task, _ = self.task_branch("pending", {"rust/X.rs": "pub fn x() {}\n"})
        before = self.integration_head()
        self.assert_refused(self.queue(branch, task), "a run died between fast-forward and mark-merged")
        self.assertEqual(self.integration_head(), before)

    def test_pending_file_spans_the_fast_forward_and_mark_merged(self) -> None:
        # The portdb wrapper records whether the pending file exists when mark-merged runs.
        seen = self.directory / "pending-at-mark-merged"
        wrapper = self.write_executable("portdb_watch_pending.py", textwrap.dedent(f"""\
            #!/usr/bin/env python3
            import os, sys
            if "mark-merged" in sys.argv:
                with open({str(seen)!r}, "w") as record:
                    record.write("present" if os.path.exists({self.environment["GATE_PENDING_FILE"]!r}) else "absent")
            os.execv(sys.executable, [sys.executable, os.environ["REAL_PORTDB_TOOL"], *sys.argv[1:]])
            """))
        branch, task, _ = self.task_branch("watched", {"rust/X.rs": "pub fn x() {}\n"})
        result = self.queue(branch, task, PORTDB_TOOL=str(wrapper), REAL_PORTDB_TOOL=str(PortDbTool))
        self.assertEqual(result.returncode, MergedExit, result.stdout + result.stderr)
        self.assertEqual(seen.read_text(), "present")
        self.assertFalse(Path(self.environment["GATE_PENDING_FILE"]).exists())

    def test_queue_directory_without_the_marker_is_never_reset(self) -> None:
        # A worktree someone else made at the queue path keeps its files: the queue refuses to reset or clean it.
        queue = Path(self.environment["GATE_QUEUE_WORKTREE"])
        self.git(self.integration, "worktree", "add", "-q", "--detach", str(queue), "rust/integration")
        (queue / "someone-elses-work.txt").write_text("keep me\n")
        branch, task, _ = self.task_branch("unmarked", {"rust/X.rs": "pub fn x() {}\n"})
        self.assert_refused(self.queue(branch, task), "marker; refusing to reset or clean it")
        self.assertTrue((queue / "someone-elses-work.txt").exists())

    # --- step cache and flaky tests ------------------------------------------------------

    def test_queue_uses_its_own_step_cache(self) -> None:
        # An author's GATE_STATE_DIR never reaches the queue's gate run.
        branch, task, _ = self.task_branch("cache", {"rust/X.rs": "pub fn x() {}\n"})
        result = self.queue(branch, task, GATE_STATE_DIR=str(self.directory / "author-state"))
        self.assertEqual(result.returncode, MergedExit, result.stdout + result.stderr)
        self.assertIn(f"state-dir {self.directory / 'queue-state'}\n", self.trace.read_text())

    def test_flaky_test_merges_and_files_a_blocker(self) -> None:
        branch, task, _ = self.task_branch("flaky", {"rust/X.rs": "pub fn x() {}\n"})
        result = self.queue(branch, task, STUB_FLAKY="test_sched_lock_owner")
        self.assertEqual(result.returncode, MergedExit, result.stdout + result.stderr)
        head = self.integration_head()
        blockers = self.sql("SELECT description, assignee FROM blockers")
        self.assertEqual(len(blockers), 1, blockers)
        self.assertIn("test_sched_lock_owner", blockers[0][0])
        self.assertIn(head, blockers[0][0])
        self.assertIn(".test.", blockers[0][0])  # points at the saved logs
        self.assertEqual(blockers[0][1], "claude-coordinator")
        self.assertFalse(Path(self.environment["GATE_HALT_FILE"]).exists())  # a blocker, not a halt

    # --- mainline sync -------------------------------------------------------------------

    def mainline_branch(self) -> Path:
        self.git(self.integration, "branch", "mainline", "HEAD~0")
        mainline = self.directory / "wt-mainline"
        self.git(self.integration, "worktree", "add", "-q", str(mainline), "mainline")
        # Mainline's own commits keep their (non-agent) identities.
        self.commit(mainline, {"src/kernel/Cpp.cpp": "int f();\n"}, "C++ change", identity=OtherIdentity)
        return mainline

    def mainline_sync(self, reference: str, agent: str = "claude-coordinator") -> subprocess.CompletedProcess[str]:
        return subprocess.run(["bash", str(MainlineScript), reference], capture_output=True, text=True,
                              env={**self.environment, "PORTDB_AGENT": agent})

    def test_mainline_sync_by_another_agent_is_refused(self) -> None:
        self.mainline_branch()
        result = self.mainline_sync("mainline", agent=Author)
        self.assert_refused(result, "only claude-coordinator runs a mainline sync")
        self.assertFalse(self.trace.exists())

    def test_mainline_sync_of_a_commit_not_on_mainline_is_refused(self) -> None:
        # A task branch passed as the "mainline ref" would skip review.
        self.mainline_branch()
        branch, _, _ = self.task_branch("sneaky", {"rust/X.rs": "pub fn x() {}\n"}, approve=False)
        before = self.integration_head()
        self.assert_refused(self.mainline_sync(branch), "is not on mainline")
        self.assertEqual(self.integration_head(), before)
        self.assertFalse(self.trace.exists())

    def test_mainline_sync_merges_a_merge_commit_through_the_gate(self) -> None:
        self.mainline_branch()
        self.commit(self.integration, {"rust/Port.rs": "pub fn port() {}\n"}, "port work")
        result = self.mainline_sync("mainline")
        self.assertEqual(result.returncode, MergedExit, result.stdout + result.stderr)
        parents = self.git(self.integration, "rev-list", "--parents", "-n", "1", "HEAD").split()
        self.assertEqual(len(parents), 3)  # a merge commit
        self.assertIn("--mainline-merge", self.trace.read_text())
        again = self.mainline_sync("mainline")
        self.assertEqual(again.returncode, MergedExit, again.stdout + again.stderr)
        self.assertIn("nothing to do", again.stdout)


class ParityDeviationDetector(unittest.TestCase):
    """scripts/check_parity_deviations.py, the detector the queue runs (#118)."""

    def test_the_real_tree_declares_deviations_only_where_reviewed(self) -> None:
        # Data control: a new declaring test changes this list, and that change is reviewed with this file.
        # netlink_route: D1 (failed reply leaves the buffer untouched), #50.
        # debug_job_wire: D1 (a refused request leaves *out untouched), #113, Fable N940.
        # brkvol_ext2_format: D1 (a group outside the volume or longer than a group is refused), #131.
        # ext2_trim_plan_edges: S6 (a null reserved list with a count refuses an empty plan), #154, Opus N1692.
        self.assertEqual(check_parity_deviations.declaring_in_checkout(RepositoryRoot),
                         {"src/tests/rust_parity/brkvol_ext2_format", "src/tests/rust_parity/debug_job_wire",
                          "src/tests/rust_parity/ext2_trim_plan_edges", "src/tests/rust_parity/inject_parse",
                          "src/tests/rust_parity/netlink_route"})

    def test_a_fourth_harness_argument_or_the_hook_type_declares(self) -> None:
        declares = check_parity_deviations.declares_deviations
        self.assertTrue(declares('Main(argc, argv, {"s", Compare, Replay}, Hook);'))
        self.assertTrue(declares("using namespace brook::parity;\nreturn Main(argc,\n argv, suite, [](const Bytes& b) { return f(b, 1); });"))
        self.assertTrue(declares("return brook::parity::Replay(suite, path, digest, hook);"))
        self.assertTrue(declares("const brook::parity::DeclaredDeviations hook = Golden;"))
        self.assertTrue(declares("return Main(argc, argv, suite, "))  # unterminated: fails closed

    def test_three_arguments_comments_and_strings_do_not_declare(self) -> None:
        declares = check_parity_deviations.declares_deviations
        self.assertFalse(declares('return brook::parity::Main(argc, argv, {"s,t", Compare, Replay});'))
        self.assertFalse(declares("Record Replay(const Bytes& goldenRecord) { return Main(a, b, c); }"))
        self.assertFalse(declares("// Main(argc, argv, suite, DeclaredDeviations)\n/* Replay(a, b, c, d) */"))
        self.assertFalse(declares('Fail("Main(a, b, c, d) DeclaredDeviations");'))

    def test_the_shared_harness_and_files_elsewhere_are_not_scanned(self) -> None:
        directory = check_parity_deviations.test_directory
        self.assertIsNone(directory("src/tests/rust_parity/common/Parity.h"))
        self.assertIsNone(directory("src/tests/goldens/capture/inject_parse.cpp"))
        self.assertEqual(directory("src/tests/rust_parity/inject_parse/sub/Corpus.h"), "src/tests/rust_parity/inject_parse")

    def test_every_file_is_scanned_whatever_its_suffix(self) -> None:
        hook = "return brook::parity::Main(argc, argv, suite, Hook);\n"
        reported = check_parity_deviations.reported
        for name in ("main.cc", "Hook.hh", "deviations.def", "README.md", "noext"):
            self.assertEqual(reported(f"src/tests/rust_parity/sample/{name}", lambda _: hook),
                             "src/tests/rust_parity/sample", name)
        self.assertIsNone(reported("src/tests/rust_parity/sample/main.cc", lambda _: "int main() {}\n"))

    def test_a_loose_file_is_reported_whatever_it_holds(self) -> None:
        self.assertEqual(check_parity_deviations.reported("src/tests/rust_parity/Hooks.hh", lambda _: ""),
                         "src/tests/rust_parity/Hooks.hh")


if __name__ == "__main__":
    unittest.main()
