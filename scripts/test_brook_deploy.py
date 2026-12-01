"""Exercise the deploy wrapper without opening a hardware session."""
from pathlib import Path
from tempfile import TemporaryDirectory
import unittest
from unittest.mock import Mock, patch

import brook_deploy


class DeployTests(unittest.TestCase):
    def invoke(self, *args):
        with patch.object(brook_deploy.subprocess, "run", return_value=Mock(returncode=7)) as run:
            self.assertEqual(brook_deploy.main(args), 7)
        command, = run.call_args.args
        return [command[1].name, *command[2:]]

    def test_named_rtx_push_uses_trial(self):
        with TemporaryDirectory() as temp:
            (Path(temp) / "int30b").mkdir()
            arguments = self.invoke("rtx", "--session", "S", "push", "int30b", "--sets-dir", temp,
                                    "--key", "key", "--output", "receipt")
            self.assertEqual(arguments, [
                "rtx_smoke_update.py", "push", "--session", "S", "--files", str(Path(temp) / "int30b"),
                "--key", "key", "--output", "receipt", "--restart",
            ])

    def test_dell_uses_guarded_deploy_and_canonical_revert(self):
        with TemporaryDirectory() as temp:
            (Path(temp) / "pair").mkdir()
            arguments = self.invoke("dell", "--session", "S", "--catalog", "push", "pair",
                                    "--sets-dir", temp, "--output", "receipt")
            self.assertEqual(arguments, [
                "dell_deploy.py", "--session", "S", "--pair", str(Path(temp) / "pair"),
                "--output", "receipt", "--catalog",
            ])
        self.assertEqual(self.invoke("dell", "--session", "S", "--catalog", "revert", "stable",
                                     "--output", "receipt"), [
            "boot_catalog.py", "--platform", "dell", "--session", "S", "--output", "receipt",
            "activate", "stable", "--restart", "--verified-only",
        ])

    def test_confirm_and_fixed_slot_revert(self):
        self.assertEqual(self.invoke("rtx", "--session", "S", "confirm"),
                         ["rtx_smoke_update.py", "confirm", "--session", "S"])
        self.assertEqual(self.invoke("rtx", "--session", "S", "revert", "--output", "receipt"),
                         ["rtx_smoke_update.py", "promote", "PREV", "--session", "S",
                          "--output", "receipt", "--restart"])


if __name__ == "__main__":
    unittest.main()
