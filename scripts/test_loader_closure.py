#!/usr/bin/env python3
"""Check the loader closure CLI against a disposable Git repository."""
import contextlib
import io
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest
from unittest.mock import patch

import check_loader_closure

CHECKER = Path(__file__).with_name("check_loader_closure.py").resolve()


class LoaderClosureTests(unittest.TestCase):
    def setUp(self):
        temporary = tempfile.TemporaryDirectory()
        self.addCleanup(temporary.cleanup)
        self.root = Path(temporary.name)
        self.git("init", "-q", "-b", "integration")
        self.git("config", "user.name", "Loader Closure Fixture")
        self.git("config", "user.email", "loader-closure@brook.invalid")
        self.git("config", "commit.gpgsign", "false")
        self.git("commit", "-qm", "submodule fixture commit", "--allow-empty")
        self.uefi_headers = self.git("rev-parse", "HEAD").stdout.strip()
        self.put(
            "src/bootloader/CMakeLists.txt",
            'set(OPTIONAL_CRYPTO "${BROOK_ROOT}/src/third_party/monocypher")\n'
            'set(RUST_ROOT "${BROOK_ROOT}/rust")\n'
            'set(RUST_LOADER "${RUST_ROOT}/loader")\n'
            'set(LOGO "${CMAKE_CURRENT_BINARY_DIR}/generated.h")\n'
            'include_directories("${BROOK_ROOT}/vendor/uefi-headers/Include")\n'
            'target_sources(bootloader PRIVATE "${BROOK_ROOT}/src/kernel/a.cpp"\n'
            '    "${OPTIONAL_CRYPTO}/optional.c")\n'
            'add_custom_command(OUTPUT "${LOGO}"\n'
            '    COMMAND "${BROOK_ROOT}/scripts/bake_logo.py"\n'
            '    DEPENDS "${BROOK_ROOT}/data/branding/brook-mark.png"\n'
            '            ${RUST_LOADER}/lib.rs)\n',
        )
        self.put(
            "src/bootloader/src/main.cpp",
            '#include "local.h"\n#include "shared.h"\n#include "generated.h"\n#include <system.h>\n',
        )
        self.put("src/bootloader/src/local.h", "#pragma once\n")
        self.put("src/bootloader/src/DOCS.md", "# Loader\n")
        self.put("src/shared/local.h", "// Both project-local matches are protected.\n")
        self.put("src/shared/shared.h", '#include "protocol.h"\n')
        self.put("src/shared/inc_km/protocol.h", '#include "../shared.h"\n')
        self.put("src/shared/inc_km/system.h", "// A second match for the angle include.\n")
        self.put("src/shared/system.h", "// This is included using angle brackets.\n")
        self.put("src/kernel/a.cpp", '#include "tpm_wire.h"\n#include <local_angle.h>\n')
        self.put("src/kernel/local_angle.h", "// Angle lookup skips the including file's directory.\n")
        self.put("src/kernel/tpm_wire.h", "#pragma once\n")
        self.put("src/kernel/ext2_options.h", "#pragma once\n")
        self.put("src/third_party/monocypher/optional.c", '#include "primitive.h"\n')
        self.put("src/third_party/monocypher/primitive.h", "#pragma once\n")
        self.put("data/branding/brook-mark.png", "logo pixels\n")
        self.put("scripts/bake_logo.py", "# Logo generator\n")
        self.put("rust/loader/lib.rs", "// Loader source\n")
        (self.root / "vendor/uefi-headers").mkdir(parents=True)
        self.git("add", "-A")
        self.git("update-index", "--add", "--cacheinfo", f"160000,{self.uefi_headers},vendor/uefi-headers")
        self.git("commit", "-qm", "fixture")
        self.base = self.git("rev-parse", "HEAD").stdout.strip()

    def git(self, *args):
        return subprocess.run(
            ["git", *args], cwd=self.root, check=True,
            text=True, capture_output=True,
        )

    def put(self, path, text):
        dest = self.root / path
        dest.parent.mkdir(parents=True, exist_ok=True)
        dest.write_text(text, encoding="utf-8")

    def commit(self, message):
        self.git("add", "-A")
        self.git("commit", "-qm", message)

    def check(self, *args):
        return subprocess.run(
            [sys.executable, CHECKER, "--root", self.root, *args],
            capture_output=True, text=True,
        )

    def test_list(self):
        result = self.check("--list")
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(result.stdout.splitlines(), [
            "data/branding/brook-mark.png",
            "rust/loader/lib.rs",
            "scripts/bake_logo.py",
            "src/bootloader/CMakeLists.txt",
            "src/bootloader/src/DOCS.md",
            "src/bootloader/src/local.h",
            "src/bootloader/src/main.cpp",
            "src/kernel/a.cpp",
            "src/kernel/tpm_wire.h",
            "src/shared/inc_km/protocol.h",
            "src/shared/inc_km/system.h",
            "src/shared/local.h",
            "src/shared/shared.h",
            "src/shared/system.h",
            "src/third_party/monocypher/optional.c",
            "src/third_party/monocypher/primitive.h",
            "vendor/uefi-headers",
        ])

    def test_unrelated_edits_pass(self):
        self.put("src/kernel/ext2_options.h", "#pragma once\n// harmless to loader\n")
        self.assertEqual(self.check("--diff", self.base).returncode, 0)

    def test_bootstrap_default_checks_integration(self):
        self.git("branch", "rust/integration")
        self.put("src/kernel/tpm_wire.h", "// bootstrap must refuse this change\n")
        self.assertEqual(self.check().returncode, 1)

    def test_modified_include_fails(self):
        self.put("src/kernel/tpm_wire.h", "#pragma once\n// changed loader input\n")
        result = self.check("--diff", self.base, "--allow-merge-commits")
        self.assertEqual(result.returncode, 1)
        self.assertIn("src/kernel/tpm_wire.h", result.stderr)

    def test_modified_generator_inputs_fail(self):
        for path in ("data/branding/brook-mark.png", "scripts/bake_logo.py"):
            with self.subTest(path=path):
                self.put(path, "changed generator input\n")
                result = self.check("--diff", self.base)
                self.assertEqual(result.returncode, 1, result.stderr)
                self.assertIn(path, result.stderr)
                self.git("restore", "--", path)

    def test_gitlink_update_fails(self):
        self.git("config", "diff.ignoreSubmodules", "all")
        self.git("update-index", "--cacheinfo", f"160000,{self.base},vendor/uefi-headers")
        result = self.check("--diff", self.base)
        self.assertEqual(result.returncode, 1, result.stderr)
        self.assertIn("vendor/uefi-headers", result.stderr)

    def test_unresolved_cmake_variable_is_an_error(self):
        self.put("src/bootloader/CMakeLists.txt", 'target_sources(bootloader PRIVATE "${MISSING}/foo.c")\n')
        result = self.check("--list")
        self.assertEqual(result.returncode, 2, result.stderr)
        self.assertIn("${MISSING}/foo.c", result.stderr)

    def test_missing_cmake_path_is_an_error(self):
        self.git("rm", "data/branding/brook-mark.png")
        result = self.check("--diff", self.base)
        self.assertEqual(result.returncode, 2, result.stderr)
        self.assertIn("data/branding/brook-mark.png", result.stderr)

    def test_baseline_closure_protects_deleted_header(self):
        self.git("rm", "src/kernel/tpm_wire.h")
        self.commit("delete a loader dependency")
        self.assertNotIn("tpm_wire.h", self.check("--list").stdout)
        result = self.check("--diff", self.base)
        self.assertEqual(result.returncode, 1)
        self.assertIn("src/kernel/tpm_wire.h", result.stderr)

    def test_candidate_closure_protects_new_header(self):
        self.put("src/shared/shared.h", '#include "new header.h"\n')
        self.put("src/shared/new header.h", "#pragma once\n")
        result = self.check("--diff", self.base)
        self.assertEqual(result.returncode, 1)
        self.assertIn("src/shared/new header.h", result.stderr)

    def test_pinned_inventory_transitions(self):
        # Exercise the production comparison with scratch blobs so these
        # controls also run in a checkout without the #42 Git objects.
        cmake = "src/bootloader/CMakeLists.txt"
        inventory = "src/bootloader/src/boot_variable_inventory.cpp"
        header = "src/rust_interface/generated/brook_rust_loader.h"
        self.put(inventory, "// inventory before\n")
        self.commit("inventory baseline")
        base = self.git("rev-parse", "HEAD").stdout.strip()
        old_blobs = {path: self.git("rev-parse", f"{base}:{path}").stdout.strip()
                     for path in (cmake, inventory)}
        old_blobs[header] = None
        with (self.root / cmake).open("a") as stream:
            stream.write(f'include("${{BROOK_ROOT}}/{header}")\n')
        self.put(inventory, "// inventory after\n")
        self.put(header, "// generated inventory header\n")
        pins = {path: (old_blob, self.git("hash-object", path).stdout.strip())
                for path, old_blob in old_blobs.items()}

        def check():
            with contextlib.redirect_stdout(io.StringIO()), contextlib.redirect_stderr(io.StringIO()):
                closure = check_loader_closure.loader_closure(check_loader_closure.Snapshot(self.root))
                self.assertIn(header, closure)
                return check_loader_closure.check_diff(self.root, closure, base, False)

        with patch.dict(check_loader_closure.INVENTORY_TRANSITIONS, pins, clear=True):
            self.assertEqual(check(), 0)  # Includes the newly created header.
            self.commit("reviewed inventory candidate")
            self.assertEqual(check(), 0)
            for path in (cmake, inventory, header, "src/bootloader/src/local.h"):
                with self.subTest(path=path):
                    with (self.root / path).open("a") as stream:
                        stream.write("\n# changed blob\n")
                    self.assertEqual(check(), 1)
                    self.git("restore", "--", path)
            for path in pins:
                with self.subTest(mode_change=path):
                    (self.root / path).chmod(0o755)
                    self.assertEqual(check(), 1)
                    (self.root / path).chmod(0o644)
            # An exact candidate blob alone is insufficient: the base must
            # also match, including absence for a newly created input.
            for path, (old_blob, new_blob) in pins.items():
                with self.subTest(wrong_base=path):
                    with patch.dict(check_loader_closure.INVENTORY_TRANSITIONS,
                                    {path: (new_blob, new_blob)}):
                        self.assertEqual(check(), 1)

    def test_compares_against_merge_base(self):
        self.git("checkout", "-qb", "candidate")
        self.put("src/kernel/ext2_options.h", "// candidate change\n")
        self.commit("candidate")
        self.git("checkout", "-q", "integration")
        self.put("src/kernel/tpm_wire.h", "// integration-only change\n")
        self.commit("integration")
        self.git("checkout", "-q", "candidate")
        result = self.check("--diff", "integration")
        self.assertEqual(result.returncode, 0, result.stderr)

    def test_exemption_requires_one_clean_merge(self):
        self.git("checkout", "-qb", "mainline")
        self.put("src/kernel/tpm_wire.h", "// coordinator sync\n")
        self.commit("C++ mainline")
        self.git("checkout", "-q", "integration")
        self.git("merge", "--no-ff", "--no-edit", "-q", "mainline")
        self.assertEqual(self.check("--diff", self.base).returncode, 1)
        self.assertEqual(self.check("--diff", self.base, "--allow-merge-commits").returncode, 0)
        self.put("src/kernel/ext2_options.h", "// uncommitted edit\n")
        self.assertEqual(self.check("--diff", self.base, "--allow-merge-commits").returncode, 1)
        self.commit("unrelated task commit on top of the merge")
        self.assertEqual(self.check("--diff", self.base, "--allow-merge-commits").returncode, 1)

    def test_invalid_base_is_an_error(self):
        self.assertEqual(self.check("--diff", "no-such-ref").returncode, 2)


if __name__ == "__main__":
    unittest.main()
