#!/usr/bin/env python3
"""Host-only negative controls for the inventory OVMF gate's decisions."""
from pathlib import Path
import sys
import tempfile
import unittest
from unittest.mock import MagicMock, patch

RepositoryRoot = Path(__file__).resolve().parents[3]
sys.path.insert(0, str(RepositoryRoot / "scripts"))
import test_rust_loader_qemu as loader


class TestInventoryOvmfControls(unittest.TestCase):
    def test_single_explicit_boot_device(self):
        with patch.dict(loader.os.environ, {"OVMF_CODE": "/code.fd"}):
            command = loader.qemu_command(Path("/disk.img"), Path("/vars.fd"), Path("/serial.log"))
        self.assertIn("if=none,id=inventory,format=raw,file=/disk.img", command)
        self.assertIn("ide-hd,drive=inventory,bus=ide.0,bootindex=1", command)
        self.assertIn("strict=on", command)
        self.assertEqual(command[command.index("-accel") + 1], "tcg,thread=single")
        self.assertEqual(command[command.index("-cpu") + 1], "max")

    def test_each_variant_requires_its_ordered_greeting_and_stop(self):
        for panic, stop in ((False, loader.InventoryStop), (True, loader.PanicStop)):
            with self.subTest(panic=panic):
                self.assertFalse(loader.check_serial("BdsDxe: starting Boot0002", panic))
                self.assertFalse(loader.check_serial(loader.Greeting, panic))
                self.assertTrue(loader.check_serial(f"{loader.Greeting}\n{stop}", panic))
                for transcript in (stop, f"{stop}\n{loader.Greeting}",
                                   f"{loader.Greeting}\n{loader.Greeting}\n{stop}"):
                    with self.assertRaisesRegex(RuntimeError, "missing or misplaced greeting"):
                        loader.check_serial(transcript, panic)

    def test_wrong_terminal_message_fails_even_before_expected_stop(self):
        for panic, wrong in ((False, loader.PanicStop), (True, loader.InventoryStop)):
            with self.subTest(panic=panic):
                with self.assertRaisesRegex(RuntimeError, "unexpected panic"):
                    loader.check_serial(f"{loader.Greeting}\n{wrong}", panic)
        with self.assertRaisesRegex(RuntimeError, "unexpected panic"):
            loader.check_serial(f"{loader.Greeting}\n{loader.PanicStop}\n{loader.InventoryStop}", False)

    def test_inventory_report_requires_both_markers(self):
        loader.check_report(b"BRKBOOTV1\nBoot0002\nEND\n")
        for report in (b"", b"Boot0002\nEND\n", b"BRKBOOTV1\nBoot0002\n", b"BRKBOOTV1\nEND\ntrailing"):
            with self.subTest(report=report):
                with self.assertRaisesRegex(RuntimeError, "incomplete boot variable inventory"):
                    loader.check_report(report)

    def test_boot_once_enforces_serial_and_report_checks(self):
        def guest_with_output(output):
            def start(command):
                serial = Path(command[command.index("-serial") + 1].removeprefix("file:"))
                serial.write_text(output)
                guest = MagicMock()
                guest.__enter__.return_value = guest
                guest.poll.return_value = None
                return guest
            return start

        with tempfile.TemporaryDirectory() as directory:
            variables = Path(directory) / "vars.fd"
            variables.write_bytes(b"test variables")
            with patch.dict(loader.os.environ, {"OVMF_VARS": str(variables), "OVMF_CODE": "/code.fd"}), \
                 patch.object(loader.subprocess, "run"), \
                 patch.object(loader.subprocess, "check_output", return_value=b"BRKBOOTV1\ntruncated") as report:
                normal = f"{loader.Greeting}\n{loader.InventoryStop}"
                with patch.object(loader.subprocess, "Popen", side_effect=guest_with_output(normal)):
                    with self.assertRaisesRegex(RuntimeError, "incomplete boot variable inventory"):
                        loader.boot_once(Path("BROOKINV.efi"), False)
                    report.assert_called_once()
                wrong = f"{loader.Greeting}\n{loader.PanicStop}"
                report.reset_mock()
                with patch.object(loader.subprocess, "Popen", side_effect=guest_with_output(wrong)):
                    with self.assertRaisesRegex(RuntimeError, "unexpected panic"):
                        loader.boot_once(Path("BROOKINV.efi"), False)
                    report.assert_not_called()

    def test_only_exact_live_firmware_prelude_is_retryable(self):
        prelude = loader.PreBootSerial
        self.assertIsInstance(loader.boot_failure(prelude, None), loader.FirmwareStartupStall)
        for output, returncode in (
            (prelude, 0), (prelude, 1), (b"", None), (prelude[:-1], None),
            (prelude + b"BdsDxe: loading Boot0002", None),
            (prelude + b"BdsDxe: starting Boot0002", None),
            (prelude + loader.Greeting.encode(), None), (prelude + loader.PanicStop.encode(), None),
        ):
            with self.subTest(output=output, returncode=returncode):
                self.assertNotIsInstance(loader.boot_failure(output, returncode), loader.FirmwareStartupStall)

    def test_pre_test_stall_retries_once_and_logs(self):
        path = Path("BROOKINV.efi")
        for panic in (False, True):
            with self.subTest(panic=panic):
                stall = loader.FirmwareStartupStall("pre-test stall")
                with patch.object(loader, "boot_once", side_effect=[stall, None]) as attempt, patch("builtins.print") as log:
                    loader.boot(path, panic)
                    self.assertEqual(attempt.call_count, 2)
                    self.assertEqual(attempt.call_args_list[0], attempt.call_args_list[1])
                    self.assertEqual(attempt.call_args.args, (path, panic))
                    self.assertIn("retrying once", log.call_args.args[0])
                    self.assertIn("pre-test stall", log.call_args.args[0])

    def test_failed_second_attempt_is_never_accepted(self):
        stall = loader.FirmwareStartupStall("pre-test stall")
        for failure in (loader.FirmwareStartupStall("second stall"), RuntimeError("wrong loader result")):
            with self.subTest(failure=failure):
                with patch.object(loader, "boot_once", side_effect=[stall, failure, None]) as attempt:
                    with self.assertRaises(RuntimeError) as raised:
                        loader.boot(Path("BROOKINV.efi"), True)
                    self.assertIs(raised.exception, failure)
                    self.assertEqual(attempt.call_count, 2)

    def test_loader_or_inventory_failure_is_not_retried(self):
        for failure in (RuntimeError("missing or misplaced greeting"), RuntimeError("unexpected panic"),
                        RuntimeError("incomplete boot variable inventory"), loader.boot_failure(b"", 1)):
            with self.subTest(failure=failure):
                with patch.object(loader, "boot_once", side_effect=[failure, None]) as attempt:
                    with self.assertRaises(RuntimeError) as raised:
                        loader.boot(Path("BROOKINV.efi"), False)
                    self.assertIs(raised.exception, failure)
                    self.assertEqual(attempt.call_count, 1)


if __name__ == "__main__":
    unittest.main()
