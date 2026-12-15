#!/usr/bin/env python3
"""Exercise the shared Rust driver with a hostile environment.

Check the kernel flags, run the workspace tests and regenerate the C header
with the pinned toolchain. The negative control shows that the fingerprint
check detects displaced flags. Run inside nix-shell (needs BROOK_CARGO).
"""

from __future__ import annotations

import glob
import json
import os
import shlex
import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path

RepositoryRoot = Path(__file__).resolve().parents[3]
Driver = RepositoryRoot / "cmake" / "BrookRustCargo.cmake"
Workspace = RepositoryRoot / "rust"
Triple = "x86_64-unknown-none"
Profile = "kernel-release"
Crate = "brook_kernel"
KernelRustflags = [
    "-C", "code-model=kernel",
    "-C", "relocation-model=static",
    "-C", "force-frame-pointers=yes",
    "-C", "force-unwind-tables=no",
]
DisplacingFlag = "-Cdebuginfo=0"


def kernel_rustflags(target_directory: Path) -> list[list[str]]:
    pattern = str(target_directory / Triple / Profile / ".fingerprint" / f"{Crate}-*" / f"lib-{Crate}.json")
    return [json.loads(Path(path).read_text())["rustflags"] for path in glob.glob(pattern)]


class CargoDriverEnvironmentTest(unittest.TestCase):
    def setUp(self) -> None:
        self.cargo = os.environ.get("BROOK_CARGO")
        if not self.cargo:
            self.skipTest("BROOK_CARGO not set: run inside nix-shell")
        self.rustc = str(Path(self.cargo).parent / "rustc")
        self.scratch = Path(tempfile.mkdtemp(prefix="brook-cargo-driver-"))
        self.markers = self.scratch / "markers"
        self.markers.mkdir()
        self.stub = self.scratch / "stub"
        # Any call to the stub leaves a marker and fails the build.
        self.stub.write_text(f'#!/bin/sh\ntouch "{self.markers}/$$"\nexit 97\n')
        self.stub.chmod(0o755)
        hostile_home = self.scratch / "hostile-cargo-home"
        hostile_home.mkdir()
        (hostile_home / "config.toml").write_text(f'[build]\nrustflags = ["{DisplacingFlag}"]\n')
        # An unmatched "[" in an unrelated value (a terminal escape) must not
        # hide the variables listed after it (Astra N246), so these come first.
        bracket_values = {"LESS_TERMCAP_md": "\x1b[1m", "BROOK_UNBALANCED_BRACKET": "a[b;c"}
        self.hostile = dict(bracket_values)
        self.hostile.update((k, v) for k, v in os.environ.items() if k not in bracket_values)
        self.hostile.update({
            "CARGO": str(self.stub),
            "RUSTC": str(self.stub),
            "RUSTDOC": str(self.stub),
            "RUSTC_WRAPPER": str(self.stub),
            "RUSTC_WORKSPACE_WRAPPER": str(self.stub),
            "CARGO_BUILD_RUSTC": str(self.stub),
            "CARGO_BUILD_RUSTC_WRAPPER": str(self.stub),
            "CARGO_BUILD_RUSTDOC": str(self.stub),
            "RUSTFLAGS": DisplacingFlag,
            "CARGO_ENCODED_RUSTFLAGS": DisplacingFlag,
            "CARGO_BUILD_RUSTFLAGS": DisplacingFlag,
            "CARGO_BUILD_TARGET": "invalid-brook-target",
            "CARGO_TARGET_X86_64_UNKNOWN_NONE_RUSTFLAGS": DisplacingFlag,
            "CARGO_TARGET_X86_64_UNKNOWN_LINUX_GNU_RUSTFLAGS": "--invalid-brook-rustflags",
            "CARGO_TARGET_X86_64_UNKNOWN_LINUX_GNU_RUNNER": str(self.stub),
            "RUSTDOCFLAGS": "--invalid-brook-rustdocflags",
            "CARGO_ENCODED_RUSTDOCFLAGS": "--invalid-brook-encoded-rustdocflags",
            "CARGO_PROFILE_KERNEL_RELEASE_PANIC": "unwind",
            "CARGO_HOME": str(hostile_home),
        })

    def tearDown(self) -> None:
        shutil.rmtree(self.scratch, ignore_errors=True)

    def run_driver(self, target_directory: Path, *arguments: str) -> subprocess.CompletedProcess:
        return subprocess.run(
            [
                "cmake",
                f"-DCARGO={self.cargo}",
                f"-DRUSTC={self.rustc}",
                f"-DWORKSPACE={Workspace}",
                f"-DTARGET_DIRECTORY={target_directory}",
                *arguments,
                "-P", str(Driver),
            ],
            env=self.hostile,
            capture_output=True,
            text=True,
        )

    def test_hostile_environment_keeps_pinned_rustc_and_kernel_flags(self) -> None:
        target_directory = self.scratch / "target"
        archive = target_directory / Triple / Profile / f"lib{Crate}.a"
        result = self.run_driver(
            target_directory, f"-DCRATE={Crate}", f"-DTRIPLE={Triple}", f"-DPROFILE={Profile}",
            "-DENVIRONMENT=", f"-DARCHIVE={archive}",
        )
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertEqual(list(self.markers.iterdir()), [], "a stub compiler or wrapper ran")
        self.assertTrue(archive.exists())
        self.assertEqual(kernel_rustflags(target_directory), [KernelRustflags])
        self.assertIn("ignoring inherited", result.stdout + result.stderr)

    def test_hostile_environment_runs_host_and_doc_tests_with_the_host_linker(self) -> None:
        linker_variable = "CARGO_TARGET_X86_64_UNKNOWN_LINUX_GNU_LINKER"
        linker = os.environ.get(linker_variable) or shutil.which("cc")
        self.assertIsNotNone(linker, "cannot find the host linker")
        linker_marker = self.scratch / "host-linker-ran"
        linker_wrapper = self.scratch / "host-linker"
        linker_wrapper.write_text(
            f'#!/bin/sh\ntouch {shlex.quote(str(linker_marker))}\n'
            f'exec {shlex.quote(linker)} "$@"\n'
        )
        linker_wrapper.chmod(0o755)
        self.hostile[linker_variable] = str(linker_wrapper)
        result = self.run_driver(self.scratch / "cargo-test", "-DACTION=test")
        output = result.stdout + result.stderr
        self.assertEqual(result.returncode, 0, output)
        self.assertEqual(list(self.markers.iterdir()), [], "a stub compiler, rustdoc or runner ran")
        self.assertTrue(linker_marker.is_file(), "the configured host linker was ignored")
        self.assertIn("Doc-tests", output)

    def test_hostile_environment_checks_generated_header(self) -> None:
        if not (self.hostile.get("BROOK_CBINDGEN") or shutil.which("cbindgen")):
            self.skipTest("cbindgen not found: run inside nix-shell")
        result = subprocess.run(
            [str(RepositoryRoot / "scripts" / "check_rust_interface_header.sh")],
            env=self.hostile, capture_output=True, text=True,
        )
        output = result.stdout + result.stderr
        self.assertEqual(result.returncode, 0, output)
        self.assertEqual(list(self.markers.iterdir()), [], "a stub compiler or Cargo ran")
        self.assertIn("ignoring inherited", output)
        self.assertIn("brook_rust.h is up to date.", output)

    def test_without_the_driver_the_flags_are_displaced(self) -> None:
        # Negative control: plain cargo under the same RUSTFLAGS loses the
        # kernel flags, which is what the fingerprint check must catch.
        target_directory = self.scratch / "plain"
        environment = dict(os.environ)
        environment.update({
            "RUSTC": self.rustc,
            "RUSTFLAGS": DisplacingFlag,
            "CARGO_TARGET_DIR": str(target_directory),
        })
        environment.pop("CARGO_ENCODED_RUSTFLAGS", None)
        result = subprocess.run(
            [self.cargo, "build", "--offline", "--locked", "--package", Crate, "--target", Triple, "--profile", Profile],
            cwd=Workspace, env=environment, capture_output=True, text=True,
        )
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(kernel_rustflags(target_directory), [[DisplacingFlag]])


if __name__ == "__main__":
    unittest.main()
