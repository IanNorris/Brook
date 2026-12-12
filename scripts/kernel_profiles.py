#!/usr/bin/env python3
"""Single source of the kernel option sets (CMake -D values) per image profile.

Profiles are image flavours, not machines (docs: build/brook-inbox/quirks-12dec
PLAN.md, step 0). The build scripts import this table instead of keeping their
own dicts:

  rtx-stick     scripts/build_rtx_smoke_files.py (signed RTX USB stick set;
                --nv-gsp and --ia32-wow64 add BROOK_NV_GSP / BROOK_IA32_ENTRY)
  rtx-pairing   scripts/build_rtx_pairing_set.py (RTX pairing-runtime set)
  generic-dell  build/proof/build-kernel.sh (generic signed install on the Dell,
                the 4bdc64788 capsule kernel; production builds add the
                BROOK_GENERIC_UPDATE_PUBLIC_KEY pin themselves)
  guarded-ssd   scripts/build_dell_image.py (frozen guarded-SSD pair line)
  qemu-dev      scripts/build.sh (kernel CMake defaults)

Keys, pins and operator files are never part of a profile: callers pass them.
test_kernel_profiles.py pins every set to the values the scripts used on
12 Dec, so a change here is always a reviewed, deliberate change.

CLI: kernel_profiles.py PROFILE [--extra NAME=VALUE ...] prints one -D argument
per line (for `mapfile -t` in shell scripts); --list prints the profile names.
"""
import argparse
import sys

# The options every shipped hardware kernel forces OFF (tests and SSD-line
# fixtures); the RTX stick set spells them out.
_RTX_STICK = {
    'BROOK_BRIDGE_V3': 'ON', 'BROOK_NV_DISPLAY': 'ON', 'BROOK_QEMU_LEGACY_OUTBOUND_DEBUG': 'OFF',
    'BROOK_MAPPING_TEST_HOOKS': 'OFF', 'BROOK_REGISTER_TEST_HOOKS': 'OFF',
    'BROOK_GPU_CAPTURE_FAULT_TEST': 'OFF', 'BROOK_EFI_SHUTDOWN_TEST': 'OFF',
    'BROOK_DELL_ACPI_MONITOR': 'OFF', 'BROOK_AHCI_WRITE_TEST_HOOKS': 'OFF',
    'BROOK_AHCI_PANIC_TEST': 'OFF', 'BROOK_AHCI_PANIC_CONTENTION_TEST': 'OFF',
    'BROOK_SSD_INSTALLER': 'OFF', 'BROOK_SSD_GUARD_CHECK': 'OFF',
    'BROOK_SSD_GUARD_PENDING_TEST': 'OFF', 'BROOK_SSD_GUARD_EXT2_TEST': 'OFF',
    'BROOK_SSD_GUARD_COMPLETE_TEST': 'OFF', 'BROOK_SSD_AUTO_RECOVERY': 'OFF',
    'BROOK_VM_PERSISTENT_AHCI': 'OFF', 'BROOK_SSD_GUARDED_DESKTOP': 'OFF',
    'BROOK_SSD_GUARDED_DESKTOP_RESET': 'OFF', 'BROOK_SSD_GUARDED_DESKTOP_RESET_TEST': 'OFF',
    'BROOK_GPU_BLOCKED_RECOVERY_TEST': 'OFF', 'BROOK_BDW_CACHE_PROBE': 'OFF',
}

PROFILES = {
    'rtx-stick': _RTX_STICK,
    # Matches the RTX fixture/unified kernel options, with the inert fixture off.
    'rtx-pairing': {
        'BROOK_NV_GSP': 'ON', 'BROOK_NV_DISPLAY': 'ON', 'BROOK_BRIDGE_V3': 'ON',
        'BROOK_IA32_ENTRY': 'ON', 'BROOK_MULTI_OUTPUT': 'ON', 'BROOK_HIGHRES_TRANSIENT': 'ON',
        'BROOK_RTX_PAIRING_RUNTIME': 'ON', 'BROOK_RTX_PAIRING_INERT_FIXTURE': 'OFF',
        'BROOK_REGISTER_TEST_HOOKS': 'OFF', 'BROOK_QEMU_LEGACY_OUTBOUND_DEBUG': 'OFF',
    },
    # Generic install on the Dell XPS 13 9343 (confirmed as 4bdc64788, trial 2011).
    'generic-dell': {
        'BROOK_GENERIC_INSTALL': 'ON', 'BROOK_GENERIC_DELL_MEDIA': 'ON',
        'BROOK_GENERIC_DELL_GLASS': 'ON', 'BROOK_GENERIC_PAIRING_RUNTIME': 'ON',
        'BROOK_KERNEL_GC_SECTIONS': 'ON', 'BROOK_MULTI_OUTPUT': 'ON',
    },
    # Kernel options matching the accepted gen 338/355 Dell baseline.
    'guarded-ssd': {
        'BROOK_SSD_GUARD_CHECK': 'ON', 'BROOK_SSD_AUTO_RECOVERY': 'ON',
        'BROOK_SSD_GUARDED_DESKTOP': 'ON', 'BROOK_SSD_GUARDED_DESKTOP_RESET': 'ON',
        'BROOK_DELL_ACPI_MONITOR': 'ON', 'BROOK_BDW_COHERENT_RENDER': 'ON',
        'BROOK_BDW_RPS_TRIAL': 'ON', 'BROOK_GPU_SUBMISSION_TIMING': 'ON',
        # The Dell has one panel: leave the multi-output desktop paths out.
        'BROOK_MULTI_OUTPUT': 'OFF',
        'BROOK_KERNEL_OPTIMIZE_SIZE': 'ON',
    },
    'qemu-dev': {},
}

# Non-option CMake cache values a profile needs (compiler flags), kept apart
# so the BOOL option sets stay comparable.
PROFILE_CMAKE = {
    'generic-dell': {
        'CMAKE_C_FLAGS_RELEASE': '-O2 -DNDEBUG',
        'CMAKE_CXX_FLAGS_RELEASE': '-O2 -DNDEBUG',
    },
}


def options(profile):
    """A fresh copy of the profile's BROOK_* option dict."""
    try:
        return dict(PROFILES[profile])
    except KeyError:
        raise SystemExit(f'kernel_profiles: unknown profile {profile!r} (known: {", ".join(PROFILES)})')


def cmake_values(profile):
    options(profile)
    return dict(PROFILE_CMAKE.get(profile, {}))


def cmake_defines(profile, extra=None, typed=True):
    """-D arguments for the profile; `extra` (dict) overrides or adds options."""
    values = options(profile)
    values.update(extra or {})
    kind = ':BOOL' if typed else ''
    args = [f'-D{name}{kind}={value}' for name, value in values.items()]
    args += [f'-D{name}={value}' for name, value in cmake_values(profile).items()]
    return args


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__.split('\n\n')[0])
    parser.add_argument('profile', nargs='?')
    parser.add_argument('--list', action='store_true')
    parser.add_argument('--extra', action='append', default=[], metavar='NAME=VALUE')
    args = parser.parse_args(argv)
    if args.list:
        print('\n'.join(PROFILES))
        return 0
    if not args.profile:
        parser.error('a profile is required')
    extra = {}
    for item in args.extra:
        name, sep, value = item.partition('=')
        if not sep or not name.startswith('BROOK_') or value not in ('ON', 'OFF'):
            parser.error(f'bad --extra {item!r}')
        extra[name] = value
    print('\n'.join(cmake_defines(args.profile, extra)))
    return 0


if __name__ == '__main__':
    sys.exit(main())
