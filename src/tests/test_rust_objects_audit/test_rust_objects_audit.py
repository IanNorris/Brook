#!/usr/bin/env python3
"""Known-bad controls for scripts/check_rust_objects.py (ctest rust_objects_audit).

Builds the fixture crate once clean and once per violation (Cargo features),
links a stand-in kernel from small C objects for the BROOK.elf checks, and
asserts the audit passes the clean inputs and names each violation. Needs the
dev shell: the pinned cargo (BROOK_CARGO), clang and ld.lld.
"""

from __future__ import annotations

import os
import re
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
# kernel-dev's code generation (rust/Cargo.toml: opt-level 1, the default 16 codegen units for a
# non-incremental build), on top of the fixture's target flags; RUSTFLAGS replaces the config's.
KernelDevRustflags = ("-Ccode-model=kernel -Crelocation-model=static "
                      "-Cforce-frame-pointers=yes -Cforce-unwind-tables=no -Copt-level=1 -Ccodegen-units=16")
# ThinLTO's name for a private item it promoted to a global: the mangled name, then .llvm.<n>.
PromotedInnerPattern = r"^_ZN19brook_audit_fixture8promoted5inner17h[0-9a-f]{16}E\.llvm\.\d+$"
CFlags = ["--target=x86_64-elf", "-ffreestanding", "-fno-builtin", "-mcmodel=kernel", "-O1",
          "-ffunction-sections", "-fno-asynchronous-unwind-tables", "-mno-sse", "-c"]

# v0-mangled symbols of rustc's #[global_allocator] shim object (as in BROOK.elf).
ShimErrorHandler = "_RNvCs1Y7DaGC1cwg_7___rustc26___rust_alloc_error_handler"
ShimNoAllocShim = "_RNvCs1Y7DaGC1cwg_7___rustc35___rust_no_alloc_shim_is_unstable_v2"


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
               wrong_provider: str | None = None, unwind_object: bool = False) -> tuple[Path, Path]:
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
        roots = []
        if unwind_object:
            output = directory / "unwind_probe.cpp.obj"
            flags = [flag for flag in CFlags if flag != "-fno-asynchronous-unwind-tables"]
            subprocess.run(["clang", "-x", "c++", "-fno-exceptions", "-fno-rtti", *flags,
                            "-fasynchronous-unwind-tables",
                            str(KernelSources / "unwind_probe.cpp"), "-o", str(output)], check=True)
            objects.append(str(output))
            roots.append("--undefined=fixture_unwind_probe")
        elf, link_map = directory / "BROOK.elf", directory / "BROOK.map"
        subprocess.run(["ld.lld", "-nostdlib", "-static", "--gc-sections", "-e", "kernel_entry", *roots,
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

    def with_allocator_shim(self, archive: Path, name: str) -> Path:
        """A copy of the archive plus a stand-in for rustc's #[global_allocator]
        shim object: the two shim symbols, compiled with unwind tables, as a
        member named like a Brook crate object. (The fixture crate cannot
        build a real one: a GlobalAlloc needs unsafe, which the test-crate
        policy forbids. The kernel link audits the real shim every build.)"""
        directory = self.scratch / f"shim-{name}"
        directory.mkdir(exist_ok=True)
        source = directory / "shim.c"
        source.write_text(f"void {ShimErrorHandler}(void) {{}}\nvoid {ShimNoAllocShim}(void) {{}}\n")
        member = directory / "brook_audit_fixture-0123456789abcdef.allocator_shim.rcgu.o"
        flags = [flag for flag in CFlags if flag != "-fno-asynchronous-unwind-tables"]
        subprocess.run(["clang", *flags, "-fasynchronous-unwind-tables", str(source), "-o", str(member)],
                       check=True)
        combined = directory / ArchiveName
        shutil.copyfile(archive, combined)
        subprocess.run(["ar", "rS", str(combined), str(member)], check=True)
        return combined

    def test_allocator_shim_unwind_tables_pass(self) -> None:
        result = self.audit("--archive", str(self.with_allocator_shim(self.archive(None), "clean")))
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertIn("allocator_shim.rcgu.o): rustc allocator shim", result.stdout)

    def test_crate_unwind_tables_fail_next_to_the_allocator_shim(self) -> None:
        archive = self.with_allocator_shim(self.archive(None, UnwindRustflags), "unwind")
        self.assert_fails(self.audit("--archive", str(archive)), ".eh_frame in a Brook crate")

    def test_export_outside_namespace_fails(self) -> None:
        self.assert_fails(self.audit("--archive", str(self.archive("foreign_export"))),
                          "global symbol fixture_unprefixed_export is not brook_rust_*")

    def test_thinlto_promoted_private_function_passes(self) -> None:
        # #116: the archive really holds the promoted global and its imports, or this proves nothing.
        archive = self.archive("promoted_local", KernelDevRustflags)
        audit = load_audit_module()
        defined, imported = [], []
        for _, body in audit.archive_members(archive):
            elf = audit.ELFFile(audit.io.BytesIO(body))
            defined += [symbol.name for symbol in audit.global_definitions(elf)]
            imported += audit.undefined_references(elf)
        self.assertTrue(any(re.match(PromotedInnerPattern, name) for name in defined), defined)
        self.assertTrue(any(re.match(PromotedInnerPattern, name) for name in imported), imported)
        result = self.audit("--archive", str(archive))
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)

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

    def test_cpp_object_with_unwind_tables_fails(self) -> None:
        archive = self.archive(None)
        elf, link_map = self.kernel(archive, "unwind-object", unwind_object=True)
        self.assert_fails(self.audit("--archive", str(archive), "--kernel", str(elf), "--map", str(link_map)),
                          "unwind_probe.cpp.obj: .eh_frame")

    def test_nmi_path_into_rust_fails(self) -> None:
        archive = self.archive(None)
        elf, link_map = self.kernel(archive, "nmi", ("-DNMI_CALLS_RUST",))
        self.assert_fails(self.audit("--archive", str(archive), "--kernel", str(elf), "--map", str(link_map)),
                          "ExceptionHandler2 reaches Rust code: ExceptionHandler2@")

    def test_every_ist_handler_is_a_root(self) -> None:
        # One kernel per handler, where only that handler reaches Rust: it passes if its root is removed.
        archive = self.archive(None)
        cases = (("-DLIVE_NMI_CALLS_RUST", "PanicNmiHandlerAsm reaches Rust code: PanicNmiHandlerAsm@", "-> BrookRuntimeNmi@"),
                 ("-DDF_CALLS_RUST", "ExceptionHandler8 reaches Rust code: ExceptionHandler8@", ""),
                 ("-DMC_CALLS_RUST", "ExceptionHandler18 reaches Rust code: ExceptionHandler18@", ""),
                 ("-DMC_CALLBACK_CALLS_RUST", "ExceptionHandler18 reaches Rust code: ExcPutHex@", ""))
        for define, message, step in cases:
            with self.subTest(define):
                elf, link_map = self.kernel(archive, define.strip("-").lower(), (define,))
                result = self.audit("--archive", str(archive), "--kernel", str(elf), "--map", str(link_map))
                self.assert_fails(result, message)
                self.assertIn(step, result.stderr)
                self.assertIn("(1 problems", result.stderr)

    def test_calls_the_search_cannot_follow_fail(self) -> None:
        archive = self.archive(None)
        cases = (("-DLIVE_NMI_CALLS_POINTER", "PanicNmiHandlerAsm reaches BrookRuntimeNmi, which calls through a pointer"),
                 ("-DLIVE_NMI_CALLS_TABLE", "PanicNmiHandlerAsm reaches NmiTableCall, which calls through a pointer"),
                 ("-DLIVE_NMI_CALLS_UNSIZED", "PanicNmiHandlerAsm calls code outside any sized function"))
        for define, message in cases:
            with self.subTest(define):
                elf, link_map = self.kernel(archive, define.strip("-").lower(), (define,))
                self.assert_fails(self.audit("--archive", str(archive), "--kernel", str(elf), "--map", str(link_map)),
                                  message)

    def test_missing_ist_handler_fails(self) -> None:
        # Only a test-hook kernel that lacks SmpInit too may lack the live NMI handler.
        archive = self.archive(None)
        elf, link_map = self.kernel(archive, "renamed-nmi")
        arguments = ("--archive", str(archive), "--kernel", str(elf), "--map", str(link_map))
        message = "IST handler entry PanicNmiHandlerAsm not found"
        subprocess.run(["objcopy", "--redefine-sym", "PanicNmiHandlerAsm=RenamedNmiHandler", str(elf)], check=True)
        self.assert_fails(self.audit(*arguments), message)
        self.assert_fails(self.audit(*arguments, "--test-hooks"), message)
        subprocess.run(["objcopy", "--redefine-sym", "SmpInit=RenamedInstaller", str(elf)], check=True)
        self.assert_fails(self.audit(*arguments), message)
        result = self.audit(*arguments, "--test-hooks")
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertIn("PanicNmiHandlerAsm: not in this test-hook kernel, and neither is SmpInit", result.stdout)


class IstHandlerTableTest(unittest.TestCase):
    """The audit's roots are exactly the handlers the kernel sources install on IST vectors."""

    # SetIdtEntry(vector, handler, IST_...) builds the gate; IdtInstallHandler(vector, handler) keeps its IST.
    GatePattern = re.compile(r"\bSetIdtEntry\(\s*(\w+)\s*,\s*reinterpret_cast<void\*>\((\w+)\)\s*,\s*([^,)]+)")
    InstallPattern = re.compile(r"\bIdtInstallHandler\(\s*(\w+)\s*,\s*(?:reinterpret_cast<void\*>\((\w+)\))?")
    ExceptionVectors = 32

    def test_roots_match_the_idt_code(self) -> None:
        sources = [path for path in (RepositoryRoot / "src/kernel/src").rglob("*")
                   if path.suffix in (".cpp", ".h", ".inc")]
        text = "\n".join(path.read_text(errors="replace") for path in sources)
        installed, ist_vectors = set(), set()
        for vector, handler, stack in self.GatePattern.findall(text):
            if stack.strip() != "0":
                ist_vectors.add(int(vector, 0))
                installed.add(handler)
        self.assertEqual(ist_vectors, {2, 8, 18})
        for vector, handler in self.InstallPattern.findall(text):
            if vector[0].isdigit() and int(vector, 0) < self.ExceptionVectors:
                self.assertTrue(handler, f"cannot read the handler installed on vector {vector}")
                if int(vector, 0) in ist_vectors:
                    installed.add(handler)
        self.assertIn("PanicNmiHandlerAsm", installed)
        self.assertEqual(installed, {handler.entry for handler in load_audit_module().IstHandlers})


def load_audit_module():
    specification = importlib.util.spec_from_file_location("check_rust_objects", Audit)
    module = importlib.util.module_from_spec(specification)
    sys.modules[specification.name] = module  # dataclasses look their module up here
    specification.loader.exec_module(module)
    return module


class GlobalNameRulesTest(unittest.TestCase):
    """The .llvm.<n> promotion suffix is accepted on Rust-mangled names only (#116)."""

    @classmethod
    def setUpClass(cls) -> None:
        cls.audit = load_audit_module()

    def problems(self, name: str) -> list[str]:
        audit = self.audit.Audit(allow_test_exports=False)
        self.audit.check_rust_global(audit, "object", name, allow_intrinsics=False)
        return audit.problems

    def test_promoted_rust_names_pass(self) -> None:
        for name in ("_ZN12brook_kernel5input4read17h1db006b765941c3bE.llvm.1340820205045277811",
                     "_RNvCs1Y7DaGC1cwg_12brook_kernel4read.llvm.42",
                     "_ZN12brook_kernel5input4read17h1db006b765941c3bE"):
            with self.subTest(name=name):
                self.assertEqual(self.problems(name), [])

    def test_suffix_does_not_admit_other_names(self) -> None:
        for name in ("fixture_unprefixed_export.llvm.123", "memcpy.llvm.7",
                     "_ZN12brook_kernel4read17h1db006b765941c3bE.llvm.",
                     "_ZN12brook_kernel4read17h1db006b765941c3bE.llvm.12x",
                     "_ZN12brook_kernel4read17h1db006b765941c3bE.lto.12"):
            with self.subTest(name=name):
                self.assertTrue(self.problems(name))


class LinkedInputResolutionTest(unittest.TestCase):
    """The unwind-table check skips only linker-synthesised <...> origins;
    any other map origin it cannot read is a finding, not a silent skip."""

    @classmethod
    def setUpClass(cls) -> None:
        cls.audit = load_audit_module()

    def check(self, origins: list[str]) -> object:
        audit = self.audit.Audit(allow_test_exports=False)
        sections = [self.audit.InputSection(0, 1, ".text", origin, ".text") for origin in origins]
        with tempfile.TemporaryDirectory(prefix="brook-origins-") as directory:
            self.audit.check_linked_objects_have_no_unwind_tables(audit, sections, Path(directory),
                                                                   ArchiveName)
        return audit

    def test_synthesised_origin_is_skipped_and_counted(self) -> None:
        audit = self.check(["<internal>"])
        self.assertEqual(audit.problems, [])
        self.assertIn("0 linked inputs read, 1 linker-synthesised (<...>) skipped", audit.notes[-1])

    def test_unresolvable_origin_fails(self) -> None:
        audit = self.check(["kernel/missing.cpp.obj"])
        self.assertEqual(len(audit.problems), 1)
        self.assertIn("linked input kernel/missing.cpp.obj: no such file", audit.problems[0])


class AllocatorShimIdentificationTest(unittest.TestCase):
    """The .eh_frame exception applies only to an object whose function and
    object symbols are exactly rustc's two allocator-shim symbols."""

    @classmethod
    def setUpClass(cls) -> None:
        cls.audit = load_audit_module()
        cls.directory = Path(tempfile.mkdtemp(prefix="brook-shim-"))

    @classmethod
    def tearDownClass(cls) -> None:
        shutil.rmtree(cls.directory, ignore_errors=True)

    def identified(self, source: str) -> bool:
        from elftools.elf.elffile import ELFFile
        source_path, output = self.directory / "shim.c", self.directory / "shim.o"
        source_path.write_text(source)
        subprocess.run(["clang", *CFlags, str(source_path), "-o", str(output)], check=True)
        with output.open("rb") as stream:
            return self.audit.is_allocator_shim(ELFFile(stream))

    def test_exact_shim_is_identified(self) -> None:
        self.assertTrue(self.identified(f"void {ShimErrorHandler}(void) {{}}\nint {ShimNoAllocShim};\n"))

    def test_extra_local_function_is_not_the_shim(self) -> None:
        self.assertFalse(self.identified(
            f"void {ShimErrorHandler}(void) {{}}\nint {ShimNoAllocShim};\n"
            "__attribute__((used)) static void extra(void) {}\n"))

    def test_extra_global_function_is_not_the_shim(self) -> None:
        self.assertFalse(self.identified(
            f"void {ShimErrorHandler}(void) {{}}\nint {ShimNoAllocShim};\nvoid brook_rust_extra(void) {{}}\n"))

    def test_suffix_only_match_is_not_the_shim(self) -> None:
        self.assertFalse(self.identified(
            f"void x{ShimErrorHandler}(void) {{}}\nint {ShimNoAllocShim}_tail;\n"))

    def test_one_shim_symbol_is_not_the_shim(self) -> None:
        self.assertFalse(self.identified(f"void {ShimErrorHandler}(void) {{}}\n"))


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
                b"\x4c\x39\xdc\x75\xec\x48\x83\xec\x08\xc3")
        self.assertEqual(self.frame(code, False), 8 + 0x100000 + 8)

    def test_eax_before_an_ordinary_call_is_not_a_frame(self) -> None:
        # mov eax, 8192; call +0; ret
        code = b"\xb8\x00\x20\x00\x00\xe8\x00\x00\x00\x00\xc3"
        self.assertEqual(self.frame(code, False), 0)

    def test_probestack_call_counts(self) -> None:
        # mov eax, 8192; call __rust_probestack; sub rsp, rax; ret
        code = b"\xb8\x00\x20\x00\x00\xe8\x00\x00\x00\x00\x48\x29\xc4\xc3"
        self.assertEqual(self.frame(code, True), 8192)

    def test_lea_allocation_counts(self) -> None:
        # lea rsp, [rsp - 8192]; lea rsp, [rsp + 8192]; ret   (Astra N365)
        code = bytes.fromhex("488da42400e0ffff488da42400200000c3")
        self.assertEqual(self.frame(code, False), 8192)

    def test_alignment_mask_counts_its_worst_case(self) -> None:
        # push rbp; mov rbp, rsp; and rsp, -8192; mov rsp, rbp; pop rbp; ret   (Astra N365)
        code = bytes.fromhex("554889e54881e400e0ffff4889ec5dc3")
        self.assertEqual(self.frame(code, False), 8 + 8191)

    def test_allocation_after_an_early_epilogue_counts(self) -> None:
        # sub rsp, 0xff8; test eax, eax; jne taken; add rsp, 0xff8; ret;
        # taken: sub rsp, 16; call; ud2   (Astra N365: the taken path is 4104)
        code = bytes.fromhex("4881ecf80f000085c075084881c4f80f0000c34883ec10e8000000000f0b")
        self.assertEqual(self.frame(code, False), 4104)

    def test_unmodelled_stack_write_fails(self) -> None:
        # mov rsp, rdi; ret
        self.assertIsNone(self.frame(bytes.fromhex("4889fcc3"), False))

    def test_r11_setup_without_a_loop_suppresses_nothing(self) -> None:
        # mov r11, rsp; sub r11, 16; sub rsp, 8192; add rsp, 8192; ret   (Astra N375)
        code = bytes.fromhex("4989e34983eb104881ec002000004881c400200000c3")
        self.assertEqual(self.frame(code, False), 8192)

    def test_loop_without_the_r11_compare_is_not_a_probe_loop(self) -> None:
        # mov r11, rsp; sub r11, 0x2000; step: sub rsp, 0x1000; mov [rsp], 0; cmp rsp, rax;
        # jne step; ...  -- the stack grows in an unverified loop: fail closed
        code = bytes.fromhex("4989e34981eb00200000" "4881ec00100000" "48c7042400000000"
                             "4839c4" "75ec" "c3")
        self.assertIsNone(self.frame(code, False))

    def test_non_mask_and_on_rsp_fails(self) -> None:
        # and rsp, -24 (not a power-of-two alignment mask); ret
        self.assertIsNone(self.frame(bytes.fromhex("4883e4e8c3"), False))

    def test_jump_table_block_counts(self) -> None:
        # sub rsp, 8; jmp rax; sub rsp, 16; ud2  (only the jump table reaches the second block)
        self.assertEqual(self.frame(bytes.fromhex("4883ec08ffe04883ec100f0b"), False), 24)

    def test_jump_table_does_not_reenter_a_shrink_wrapped_prologue(self) -> None:
        # #115: AmlReader::integer from rust/kernel at 06b617033, kernel-dev (opt-level 1). The
        # early path ends in "jmp 0x22", which makes the prologue (push rbp; mov rbp, rsp;
        # push r14; push rbx) a block leader; the jump table "jmp [rdx*8]" was assumed to reach
        # it at depth 24, pushed again, and grew until the state cap. Decoded edges enter the
        # prologue only at depth 0, so the table edge there is dropped; the frame is the 24 bytes.
        code = bytes.fromhex(
        "488b47084885c07419488b17488d70ff0fb60a48ffc248891748897708ff4710eb00554889e54156534885c00f842202"
        "00000fb6d131c080fa0e7711ff24d500000000b801000000e90902000081faff0000000f85fd010000b80100000048c7"
        "c2ffffffffe9ec01000041b201eb034531d24531c9eb0641b1014531d24531c0eb0941b0014531d24531c9488b37488b"
        "5f088b4f104885db74184c8d5bff0fb61648ffc64889374c895f08ffc1894f10eb054531db31d231c04885db0f95c341"
        "0f94c64508f24180fa01750788d8e9830100004d85db74234d8d53ff0fb60648ffc64889374c895708ffc1894f10c1e0"
        "084d85db7513e9590100004531d231c04d85db0f844b0100004809c2b8010000004584c90f853c0100004d85d2742549"
        "8d5aff440fb61e48ffc648893748895f08ffc1894f1041c1e3104d85d27513e91001000031db4531db4d85d20f840201"
        "00004885db741d4c8d4bff440fb61648ffc64889374c894f08ffc1894f1041c1e218eb064531c94531d24885db0f84d1"
        "0000004d09d34c09da4584c00f85c40000004d85c9741d4d8d51ff440fb60648ffc64889374c895708ffc1894f1049c1"
        "e020eb064531d24531c04d85c90f84910000004d85d2741d4d8d5aff440fb60e48ffc64889374c895f08ffc1894f1049"
        "c1e128eb064531db4531c94d85d274644d85db741d498d5bff440fb61648ffc648893748895f08ffc1894f1049c1e230"
        "eb0531db4531d24d85db74384885db741d4c8d73ff440fb61e48ffc64889374c897708ffc1894f1049c1e338eb034531"
        "db4885db740e4d09c84d09da4d09c24c09d2eb0231c05b415e5dc3")
        self.assertEqual(len(code), 603)
        self.assertEqual(self.frame(code, False), 24)

    def test_nested_jump_tables_fail_closed(self) -> None:
        # Fable N890: depths found behind a table edge must not drop a later table edge.
        #   jmp rax                      ; outer table, depth 0
        # A: sub rsp, 0x100; jmp rcx     ; inner table at depth 0x100
        # B: <body>; add rsp, 0x100; ret ; real entry depth 0x100
        # The outer table also offers B at depth 0; B's real depth must not be dropped
        # against that. Real frames 264 and 768; the audit cannot size them (None), which
        # fails closed, and never answers less than the real depth.
        head = bytes.fromhex("ffe0" "4881ec00010000" "ffe1")
        tail = bytes.fromhex("4881c400010000" "c3")
        push_body = bytes.fromhex("53" "e800000000" "5b")  # push rbx; call; pop rbx
        allocate_body = bytes.fromhex("4881ec00020000" "e800000000" "4881c400020000")  # sub 0x200; call; add
        for body, real in ((push_body, 0x108), (allocate_body, 0x300)):
            with self.subTest(real=real):
                frame = self.frame(head + body + tail, False)
                self.assertTrue(frame is None or frame >= real, frame)
                self.assertIsNone(frame)

    def test_small_decimal_branch_target_is_followed(self) -> None:
        # dec edi; jo 7; mov eax, edi; ret; 7: push rbp; mov rbp, rsp; sub rsp, 32; ud2
        # (capstone prints the target as "7", not "0x7")
        self.assertEqual(self.frame(bytes.fromhex("ffcf700389f8c3554889e54883ec200f0b"), False), 40)

    def test_branch_into_an_instruction_fails(self) -> None:
        # jne 1 (inside itself); ret
        self.assertIsNone(self.frame(bytes.fromhex("75ffc3"), False))

    def test_unsized_stack_adjustment_fails(self) -> None:
        # sub rsp, rcx; ret
        self.assertIsNone(self.frame(b"\x48\x29\xcc\xc3", False))


if __name__ == "__main__":
    unittest.main()
