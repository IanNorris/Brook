#!/usr/bin/env python3
"""Known-bad controls for the loader-hash comparison in scripts/check_loader_hash.sh.

The script's --check-manifests mode runs the same manifest validation and
comparison as the real check, on two recorded manifests, so no loader is built.
Cases: identical (0); a loader hash differs (3); a missing or extra artifact
(5); the accepted-exception marker paths (valid marker 0, one-sided marker 3,
two markers 5, marker without its configuration 5); a malformed line (5).
Run inside the dev shell (the script re-enters it otherwise).
"""

import os
import subprocess
import tempfile
import unittest
from pathlib import Path

Script = Path(__file__).resolve().parents[3] / "scripts" / "check_loader_hash.sh"
IdenticalExit, DifferExit, ManifestExit = 0, 3, 5
Marker = "ACCEPTED-EXCEPTION B1 generic"
Artifacts = ["./default/BOOTX64.efi", "./generic/BROOKGEN.efi", "./protected/BOOTX64.efi", "./protected/BROOKGUARD.efi"]


def digest(seed):
    return (seed * 64)[:64]


def manifest(hashes=None, drop=(), extra=(), marker=False, markers=1):
    hashes = hashes or {}
    lines = []
    for index, artifact in enumerate(Artifacts):
        if artifact in drop or (marker and artifact.startswith("./generic/")):
            continue
        lines.append(f"{hashes.get(artifact, digest(str(index + 1)))}  {artifact}")
    lines += [f"{digest('9')}  {artifact}" for artifact in extra]
    if marker:
        lines += [Marker] * markers
    return "\n".join(lines) + "\n"


class LoaderHashControl(unittest.TestCase):
    def setUp(self):
        self.directory = tempfile.TemporaryDirectory(prefix="brook-loader-hash-")
        self.addCleanup(self.directory.cleanup)
        self.gate = Path(self.directory.name) / "gate"

    def compare(self, base_text, candidate_text):
        base = Path(self.directory.name) / "base.txt"
        candidate = Path(self.directory.name) / "candidate.txt"
        base.write_text(base_text)
        candidate.write_text(candidate_text)
        env = dict(os.environ, BROOK_LOADER_GATE_DIR=str(self.gate))
        return subprocess.run([str(Script), "--check-manifests", str(base), str(candidate)],
                              capture_output=True, text=True, env=env)

    def test_identical_manifests_pass(self):
        result = self.compare(manifest(), manifest())
        self.assertEqual(result.returncode, IdenticalExit, result.stderr)

    def test_a_loader_that_differs_exits_three(self):
        changed = manifest({"./protected/BOOTX64.efi": digest("e")})
        result = self.compare(manifest(), changed)
        self.assertEqual(result.returncode, DifferExit)
        self.assertIn("a shipping loader differs", result.stderr)

    def test_missing_artifact_exits_five(self):
        result = self.compare(manifest(), manifest(drop={"./protected/BROOKGUARD.efi"}))
        self.assertEqual(result.returncode, ManifestExit)
        self.assertIn("does not hold exactly the expected loaders", result.stderr)

    def test_extra_artifact_exits_five(self):
        result = self.compare(manifest(), manifest(extra=["./default/BROOKINV.efi"]))
        self.assertEqual(result.returncode, ManifestExit)

    def test_missing_artifact_in_the_base_manifest_exits_five(self):
        result = self.compare(manifest(drop={"./default/BOOTX64.efi"}), manifest())
        self.assertEqual(result.returncode, ManifestExit)

    def test_matching_exception_markers_pass(self):
        result = self.compare(manifest(marker=True), manifest(marker=True))
        self.assertEqual(result.returncode, IdenticalExit, result.stderr)

    def test_one_sided_exception_marker_differs(self):
        result = self.compare(manifest(marker=True), manifest())
        self.assertEqual(result.returncode, DifferExit)

    def test_two_exception_markers_exit_five(self):
        result = self.compare(manifest(), manifest(marker=True, markers=2))
        self.assertEqual(result.returncode, ManifestExit)
        self.assertIn("more than one exception marker", result.stderr)

    def test_marker_for_another_configuration_exits_five(self):
        wrong = manifest().replace("\n", "\n", 1) + "ACCEPTED-EXCEPTION B1 protected\n"
        result = self.compare(manifest(), wrong)
        self.assertEqual(result.returncode, ManifestExit)

    def test_malformed_hash_line_exits_five(self):
        broken = manifest().replace(digest("1"), "zz" + digest("1")[2:], 1)
        result = self.compare(manifest(), broken)
        self.assertEqual(result.returncode, ManifestExit)


if __name__ == "__main__":
    unittest.main()
