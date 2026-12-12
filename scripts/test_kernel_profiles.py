#!/usr/bin/env python3
"""Pin scripts/kernel_profiles.py to the option sets the build scripts used on
12 Dec (4bdc64788), and check the scripts read the profile table."""
import ast
import subprocess
import sys
import unittest
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
import kernel_profiles  # noqa: E402

# Literal copies of the dicts and flags the scripts carried before step 0.
# BROOK_MULTI_OUTPUT was dropped from every profile when the option was
# removed (quirks step 4); the sets are otherwise the 12 Dec literals.
RTX_SMOKE_12DEC = {
    'BROOK_BRIDGE_V3': 'ON', 'BROOK_NV_DISPLAY': 'ON', 'BROOK_QEMU_LEGACY_OUTBOUND_DEBUG': 'OFF',
    'BROOK_MAPPING_TEST_HOOKS': 'OFF', 'BROOK_REGISTER_TEST_HOOKS': 'OFF',
    'BROOK_GPU_CAPTURE_FAULT_TEST': 'OFF', 'BROOK_EFI_SHUTDOWN_TEST': 'OFF',
    'BROOK_DELL_ACPI_MONITOR': 'OFF', 'BROOK_AHCI_WRITE_TEST_HOOKS': 'OFF', 'BROOK_USB_SEAL_TEST_HOOKS': 'OFF',  # tpm-t2
    'BROOK_AHCI_PANIC_TEST': 'OFF', 'BROOK_AHCI_PANIC_CONTENTION_TEST': 'OFF',
    'BROOK_SSD_INSTALLER': 'OFF', 'BROOK_SSD_GUARD_CHECK': 'OFF',
    'BROOK_SSD_GUARD_PENDING_TEST': 'OFF', 'BROOK_SSD_GUARD_EXT2_TEST': 'OFF',
    'BROOK_SSD_GUARD_COMPLETE_TEST': 'OFF', 'BROOK_SSD_AUTO_RECOVERY': 'OFF',
    'BROOK_VM_PERSISTENT_AHCI': 'OFF', 'BROOK_SSD_GUARDED_DESKTOP': 'OFF',
    'BROOK_SSD_GUARDED_DESKTOP_RESET': 'OFF', 'BROOK_SSD_GUARDED_DESKTOP_RESET_TEST': 'OFF',
    'BROOK_GPU_BLOCKED_RECOVERY_TEST': 'OFF', 'BROOK_BDW_CACHE_PROBE': 'OFF',
}
RTX_PAIRING_12DEC = {
    'BROOK_NV_GSP': 'ON', 'BROOK_NV_DISPLAY': 'ON', 'BROOK_BRIDGE_V3': 'ON',
    'BROOK_IA32_ENTRY': 'ON', 'BROOK_HIGHRES_TRANSIENT': 'ON',
    'BROOK_RTX_PAIRING_RUNTIME': 'ON', 'BROOK_RTX_PAIRING_INERT_FIXTURE': 'OFF',
    'BROOK_REGISTER_TEST_HOOKS': 'OFF', 'BROOK_QEMU_LEGACY_OUTBOUND_DEBUG': 'OFF',
}
# build/brook-inbox/claude-dell-glass-12dec/build-kernel-4bdc64788.sh (the
# confirmed Dell capsule kernel), without the update key pin.
GENERIC_DELL_12DEC = [
    '-DBROOK_GENERIC_INSTALL=ON', '-DBROOK_GENERIC_DELL_MEDIA=ON', '-DBROOK_GENERIC_DELL_GLASS=ON',
    '-DBROOK_GENERIC_PAIRING_RUNTIME=ON', '-DBROOK_KERNEL_GC_SECTIONS=ON',
    '-DCMAKE_C_FLAGS_RELEASE=-O2 -DNDEBUG', '-DCMAKE_CXX_FLAGS_RELEASE=-O2 -DNDEBUG',
]
GUARDED_SSD_12DEC = {
    'BROOK_SSD_GUARD_CHECK': 'ON', 'BROOK_SSD_AUTO_RECOVERY': 'ON',
    'BROOK_SSD_GUARDED_DESKTOP': 'ON', 'BROOK_SSD_GUARDED_DESKTOP_RESET': 'ON',
    'BROOK_DELL_ACPI_MONITOR': 'ON', 'BROOK_BDW_COHERENT_RENDER': 'ON',
    'BROOK_BDW_RPS_TRIAL': 'ON', 'BROOK_GPU_SUBMISSION_TIMING': 'ON',
    'BROOK_KERNEL_OPTIMIZE_SIZE': 'ON',
}


def defines_as_dict(args):
    out = {}
    for arg in args:
        assert arg.startswith('-D'), arg
        name, _, value = arg[2:].partition('=')
        out[name.split(':')[0]] = value
    return out


class KernelProfiles(unittest.TestCase):
    def test_option_sets_equal_12dec(self):
        self.assertEqual(kernel_profiles.options('rtx-stick'), RTX_SMOKE_12DEC)
        self.assertEqual(kernel_profiles.options('rtx-pairing'), RTX_PAIRING_12DEC)
        self.assertEqual(kernel_profiles.options('guarded-ssd'), GUARDED_SSD_12DEC)
        self.assertEqual(kernel_profiles.options('qemu-dev'), {})
        self.assertEqual(defines_as_dict(kernel_profiles.cmake_defines('generic-dell')),
                         defines_as_dict(GENERIC_DELL_12DEC))

    def test_copies_are_independent(self):
        first = kernel_profiles.options('rtx-stick')
        first['BROOK_NV_GSP'] = 'ON'
        self.assertNotIn('BROOK_NV_GSP', kernel_profiles.options('rtx-stick'))

    def test_profiles_carry_no_keys_or_pins(self):
        for name in kernel_profiles.PROFILES:
            for option, value in kernel_profiles.options(name).items():
                self.assertIn(value, ('ON', 'OFF'), (name, option))
                self.assertNotRegex(option, r'KEY|SHA256|OPERATOR|PANIC_INGEST', (name, option))

    def test_cli_matches_module(self):
        out = subprocess.run([sys.executable, HERE / 'kernel_profiles.py', 'generic-dell'],
                             check=True, capture_output=True, text=True).stdout.splitlines()
        self.assertEqual(out, kernel_profiles.cmake_defines('generic-dell'))
        extra = subprocess.run([sys.executable, HERE / 'kernel_profiles.py', 'rtx-stick',
                                '--extra', 'BROOK_NV_GSP=ON'], check=True, capture_output=True,
                               text=True).stdout.splitlines()
        self.assertIn('-DBROOK_NV_GSP:BOOL=ON', extra)
        bad = subprocess.run([sys.executable, HERE / 'kernel_profiles.py', 'no-such-profile'],
                             capture_output=True, text=True)
        self.assertNotEqual(bad.returncode, 0)

    def test_scripts_read_the_table(self):
        # The build scripts must not carry their own option dicts again.
        for script, name, profile in (('build_rtx_smoke_files.py', 'KERNEL_FLAGS', 'rtx-stick'),
                                      ('build_rtx_pairing_set.py', 'KERNEL_OPTIONS', 'rtx-pairing'),
                                      ('build_dell_image.py', 'KERNEL_OPTIONS', 'guarded-ssd')):
            tree = ast.parse((HERE / script).read_text())
            assigned = [node.value for node in ast.walk(tree) if isinstance(node, ast.Assign)
                        and any(isinstance(t, ast.Name) and t.id == name for t in node.targets)]
            self.assertEqual(len(assigned), 1, script)
            call = assigned[0]
            self.assertIsInstance(call, ast.Call, script)
            self.assertEqual(call.func.id, 'kernel_options', script)
            self.assertEqual(call.args[0].value, profile, script)
        shell = (HERE.parent / 'build/proof/build-kernel.sh').read_text()
        self.assertIn('scripts/kernel_profiles.py generic-dell', shell)
        self.assertNotIn('-DBROOK_GENERIC_INSTALL', shell)


if __name__ == '__main__':
    unittest.main()
