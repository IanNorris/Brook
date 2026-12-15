#!/usr/bin/env python3
"""Known-bad controls for scripts/check_rust_objects.py (ctest rust_objects_audit).

Builds the fixture crate once clean and once per violation (Cargo features),
links a stand-in kernel from small C objects for the BROOK.elf checks, and
asserts the audit passes the clean inputs and names each violation. Needs the
dev shell: the pinned cargo (BROOK_CARGO), clang and ld.lld.
"""

from __future__ import annotations

import os
import shutil
import subprocess
import importlib.util
import sys
import tempfile
import unittest
from pathlib import Path

TestDirectory = Path(__file__).resolve().parent
RepositoryRoot = TestDirectory.parents[2]
Audit = RepositoryRoot / "scripts" / "check_rust_objects.py"
Fixture = TestDirectory / "fixture"
KernelSources = TestDirectory / "kernel"
Triple = "x86_64-unknown-none"
ArchiveName = "libbrook_audit_fixture.a"
# The fixture's flags plus unwind tables: the only way to get .eh_frame from rustc here.
UnwindRustflags = ("-Ccode-model=kernel -Crelocation-model=static "
                   "-Cforce-frame-pointers=yes -Cforce-unwind-tables=yes")
CFlags = ["--target=x86_64-elf", "-ffreestanding", "-fno-builtin", "-mcmodel=kernel", "-O1",
          "-ffunction-sections", "-fno-asynchronous-unwind-tables", "-mno-sse", "-c"]


class RustObjectsAuditTest(unittest.TestCase):
    scratch: Path
    archives: dict[str, Path]

    @classmethod
    def setUpClass(cls) -> None:
        cargo = os.environ.get("BROOK_CARGO") or shutil.which("cargo")
        if not cargo:
            raise unittest.SkipTest("no cargo: run inside nix-shell")
        cls.cargo = cargo
        cls.scratch = Path(tempfile.mkdtemp(prefix="brook-objects-audit-"))
        cls.archives = {}

    @classmethod
    def tearDownClass(cls) -> None:
        shutil.rmtree(cls.scratch, ignore_errors=True)

    def archive(self, feature: str | None, rustflags: str | None = None) -> Path:
        key = f"{feature}-{rustflags}"
        if key in self.archives:
            return self.archives[key]
        target_directory = self.scratch / f"target-{len(self.archives)}"
        environment = {k: v for k, v in os.environ.items()
                       if not k.startswith(("RUSTFLAGS", "CARGO_ENCODED_RUSTFLAGS", "CARGO_BUILD_", "RUSTC_WRAPPER"))}
        environment["CARGO_TARGET_DIR"] = str(target_directory)
        if rustflags:
            environment["RUSTFLAGS"] = rustflags
        command = [self.cargo, "build", "--offline", "--locked", "--release", "--target", Triple]
        if feature:
            command += ["--features", feature]
        result = subprocess.run(command, cwd=Fixture, env=environment, capture_output=True, text=True)
        self.assertEqual(result.returncode, 0, result.stderr)
        archive = target_directory / Triple / "release" / ArchiveName
        self.archives[key] = archive
        return archive

    def audit(self, *arguments: str) -> subprocess.CompletedProcess:
        return subprocess.run([sys.executable, str(Audit), *arguments], capture_output=True, text=True)

    def assert_fails(self, result: subprocess.CompletedProcess, expected: str) -> None:
        self.assertEqual(result.returncode, 1, result.stdout + result.stderr)
        self.assertIn(expected, result.stderr)

    def kernel(self, archive: Path, name: str, defines: tuple[str, ...] = (),
               wrong_provider: str | None = None) -> tuple[Path, Path]:
        """Link a stand-in kernel. nmi_helper.c goes first so its static SharedName
        precedes the harmless one in the symbol table, as a name-keyed index would
        then lose the Rust-calling copy. wrong_provider names the object built
        from wrong_provider.c."""
        directory = self.scratch / f"kernel-{name}"
        directory.mkdir()
        objects = []
        for source, object_name in (("nmi_helper.c", "nmi_helper.c.obj"), ("handlers.c", "handlers.c.obj"),
                                    ("runtime.c", "runtime.cpp.obj")):
            output = directory / object_name
            subprocess.run(["clang", *CFlags, *defines, str(KernelSources / source), "-o", str(output)], check=True)
            objects.append(str(output))
        if wrong_provider:
            output = directory / wrong_provider
            subprocess.run(["clang", *CFlags, str(KernelSources / "wrong_provider.c"), "-o", str(output)], check=True)
            objects.append(str(output))
        elf, link_map = directory / "BROOK.elf", directory / "BROOK.map"
        subprocess.run(["ld.lld", "-nostdlib", "-static", "--gc-sections", "-e", "kernel_entry",
                        f"-Map={link_map}", *objects, str(archive), "-o", str(elf)], check=True)
        return elf, link_map

    # --- clean inputs -------------------------------------------------------

    def test_clean_archive_and_kernel_pass(self) -> None:
        archive = self.archive(None)
        elf, link_map = self.kernel(archive, "clean")
        result = self.audit("--archive", str(archive), "--kernel", str(elf), "--map", str(link_map))
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertIn("provider memcpy:", result.stdout)
        self.assertIn("runtime.cpp.obj", result.stdout)
        self.assertIn("Rust in BROOK.elf: text", result.stdout)

    # --- archive violations -------------------------------------------------

    def test_f64_computation_fails(self) -> None:
        self.assert_fails(self.audit("--archive", str(self.archive("float"))), "soft-float routine")

    def test_x87_instruction_fails(self) -> None:
        self.assert_fails(self.audit("--archive", str(self.archive("x87"))), "non-scalar or unclassified instruction 'fldpi'")

    def test_thread_local_section_fails(self) -> None:
        self.assert_fails(self.audit("--archive", str(self.archive("tls"))), "forbidden section .tbss")

    def test_unwind_tables_fail(self) -> None:
        self.assert_fails(self.audit("--archive", str(self.archive(None, UnwindRustflags))),
                          ".eh_frame in a Brook crate")

    def test_export_outside_namespace_fails(self) -> None:
        self.assert_fails(self.audit("--archive", str(self.archive("foreign_export"))),
                          "global symbol fixture_unprefixed_export is not brook_rust_*")

    def test_test_export_needs_a_test_hook(self) -> None:
        archive = str(self.archive("test_export"))
        self.assert_fails(self.audit("--archive", archive), "test export brook_rust_test_fixture_hook")
        self.assertEqual(self.audit("--archive", archive, "--test-hooks").returncode, 0)

    def test_oversized_frame_fails(self) -> None:
        self.assert_fails(self.audit("--archive", str(self.archive("big_frame"))),
                          "brook_rust_fixture_big_frame reserves")

    def test_oversized_panic_handler_fails(self) -> None:
        # The real handler is v0-mangled (_RNvCs..._7___rustc17rust_begin_unwind).
        result = self.audit("--archive", str(self.archive("big_panic")))
        self.assert_fails(result, "___rustc17rust_begin_unwind frame")
        self.assertIn("exceeds 1024", result.stderr)

    def test_absolute_32_bit_relocation_fails(self) -> None:
        self.assert_fails(self.audit("--archive", str(self.archive("absolute32"))), "relocation type 10")

    # --- linked kernel violations -------------------------------------------

    def test_wrong_memory_routine_provider_fails(self) -> None:
        archive = self.archive(None)
        elf, link_map = self.kernel(archive, "wrong-provider", ("-DWITHOUT_MEMCPY",), wrong_provider="wrong_provider.c.obj")
        self.assert_fails(self.audit("--archive", str(archive), "--kernel", str(elf), "--map", str(link_map)),
                          "memcpy comes from")

    def test_provider_with_runtime_suffix_fails(self) -> None:
        # flight_recorder_runtime.cpp.obj ends in runtime.cpp.obj but is not runtime.cpp.
        archive = self.archive(None)
        elf, link_map = self.kernel(archive, "suffix-provider", ("-DWITHOUT_MEMCPY",),
                                    wrong_provider="flight_recorder_runtime.cpp.obj")
        self.assert_fails(self.audit("--archive", str(archive), "--kernel", str(elf), "--map", str(link_map)),
                          "flight_recorder_runtime.cpp.obj, must be runtime.cpp.obj")

    def test_same_named_static_calling_rust_fails(self) -> None:
        archive = self.archive(None)
        elf, link_map = self.kernel(archive, "same-name", ("-DNMI_CALLS_HELPER",))
        result = self.audit("--archive", str(archive), "--kernel", str(elf), "--map", str(link_map))
        self.assert_fails(result, "ExceptionHandler2 reaches Rust code: ExceptionHandler2@")
        self.assertIn("-> NmiHelper@", result.stderr)
        self.assertIn("-> SharedName@", result.stderr)

    def test_nmi_path_into_rust_fails(self) -> None:
        archive = self.archive(None)
        elf, link_map = self.kernel(archive, "nmi", ("-DNMI_CALLS_RUST",))
        self.assert_fails(self.audit("--archive", str(archive), "--kernel", str(elf), "--map", str(link_map)),
                          "ExceptionHandler2 reaches Rust code: ExceptionHandler2@")


def load_audit_module():
    specification = importlib.util.spec_from_file_location("check_rust_objects", Audit)
    module = importlib.util.module_from_spec(specification)
    sys.modules[specification.name] = module  # dataclasses look their module up here
    specification.loader.exec_module(module)
    return module


class InstructionAndFrameRulesTest(unittest.TestCase):
    """Byte-level controls for rules a Rust fixture cannot easily produce."""

    @classmethod
    def setUpClass(cls) -> None:
        cls.audit = load_audit_module()
        cls.disassembler = cls.audit.make_disassembler(False)

    def rejected(self, code: bytes) -> str | None:
        return self.audit.unscalar_instruction(self.disassembler, code + b"\xc3", 0x1000)

    def test_scalar_code_passes(self) -> None:
        # push rbp; mov rbp, rsp; xor eax, eax; rep movsb; std; cld; pop rbp
        self.assertIsNone(self.rejected(b"\x55\x48\x89\xe5\x31\xc0\xf3\xa4\xfd\xfc\x5d"))

    def test_fpu_and_state_instructions_fail(self) -> None:
        cases = {
            "fnstsw ax": b"\xdf\xe0",
            "fnstsw [rax]": b"\xdd\x38",
            "fnstcw [rax]": b"\xd9\x38",
            "fxrstor [rax]": b"\x0f\xae\x08",
            "xrstor [rax]": b"\x0f\xae\x28",
            "fxrstor64 [rax]": b"\x48\x0f\xae\x08",
            "xrstor64 [rax]": b"\x48\x0f\xae\x28",
            "fldpi": b"\xd9\xeb",
            "movaps xmm0, xmm1": b"\x0f\x28\xc1",
        }
        for label, code in cases.items():
            with self.subTest(label):
                self.assertIsNotNone(self.rejected(code), label)

    def test_undecodable_bytes_fail(self) -> None:
        self.assertIn("undecodable", self.rejected(b"\x0f\x0b\x06"))  # ud2, then an invalid opcode

    def frame(self, code: bytes, probestack: bool) -> int | None:
        return self.audit.frame_bytes(self.disassembler, code, 0x1000, lambda instruction: probestack)

    def test_every_prologue_allocation_counts(self) -> None:
        # sub rsp, 4096; mov qword ptr [rsp], 0; sub rsp, 24; ret
        code = b"\x48\x81\xec\x00\x10\x00\x00\x48\xc7\x04\x24\x00\x00\x00\x00\x48\x83\xec\x18\xc3"
        self.assertEqual(self.frame(code, False), 4120)

    def test_probe_loop_counts_its_target(self) -> None:
        # push rbp; mov r11, rsp; sub r11, 0x100000; loop: sub rsp, 0x1000; mov [rsp], 0;
        # cmp rsp, r11; jne loop; sub rsp, 8
        code = (b"\x55\x49\x89\xe3\x49\x81\xeb\x00\x00\x10\x00"
                b"\x48\x81\xec\x00\x10\x00\x00\x48\xc7\x04\x24\x00\x00\x00\x00"
                b"\x4c\x39\xdc\x75\xea\x48\x83\xec\x08\xc3")
        self.assertEqual(self.frame(code, False), 8 + 0x100000 + 8)

    def test_eax_before_an_ordinary_call_is_not_a_frame(self) -> None:
        # mov eax, 8192; call +0; ret
        code = b"\xb8\x00\x20\x00\x00\xe8\x00\x00\x00\x00\xc3"
        self.assertEqual(self.frame(code, False), 0)

    def test_probestack_call_counts(self) -> None:
        # mov eax, 8192; call __rust_probestack; sub rsp, rax; ret
        code = b"\xb8\x00\x20\x00\x00\xe8\x00\x00\x00\x00\x48\x29\xc4\xc3"
        self.assertEqual(self.frame(code, True), 8192)

    def test_unsized_stack_adjustment_fails(self) -> None:
        # sub rsp, rcx; ret
        self.assertIsNone(self.frame(b"\x48\x29\xcc\xc3", False))


if __name__ == "__main__":
    unittest.main()
