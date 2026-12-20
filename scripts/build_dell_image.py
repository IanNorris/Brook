#!/usr/bin/env python3
"""Build a Dell XPS 13 9343 boot pair (kernel.elf + INITRD.IMG) reproducibly from this checkout.

Run inside the pinned dev shell from the repository root:

    nix-shell --run 'python3 scripts/build_dell_image.py --payload-id dell-main-20261114 --output build/dell/pair'

Steps (each is deterministic for a given checkout and asset set):
  1. Configure and build the guarded Dell kernel in build/dell/kernel with a fixed option set.
  2. nix-build the userspace boot services: the Vulkan desktop supervisor and renderer, and the
     Vulkan-enabled waylandd ("INTLWL").
  3. prepare_hardware_kernel_pair.py embeds them, plus the matched modules, into the pinned source initrd.
  4. verify_guarded_desktop_candidate.py checks the result independently.
  5. build-manifest.json records the commit, options, store paths, hashes and the runtime store
     paths the boot binaries need on the target.
  6. With --qemu-check, scripts/check_dell_image_qemu.py runs the guarded recovery-to-desktop
     QEMU/KVM test on the exact pair (the pre-deployment gate).

This prepares private files only. Deployment is separate (scripts/hardware_update_device.py) and needs
the target to already contain the runtime store paths listed in the manifest.
"""
from boot_module_requirements import validate_initrd
import argparse, hashlib, json, os, re, subprocess, sys
from datetime import datetime, timezone
from pathlib import Path

from bridge_operator_policy import validate_operator_policy
from kernel_profiles import options as kernel_options
from prepare_hardware_kernel_pair import INITRD_MAX, kernel_capacity

ROOT = Path(__file__).resolve().parents[1]
DEFAULT_SHARED = Path('/data/Programming/Brook/shared/dell')
SOURCE_INITRD = 'source-initrd-keyless-v1.img'
SOURCE_INITRD_SHA = '1d08775083ce3ef2df8d4990d1c45f5ef463f1eba4048320149f7afd1b82460b'
MODULE_ABI_HEADER = ROOT / 'src/kernel/src/module_abi.h'

# Kernel options matching the accepted gen 338/355 Dell baseline.
KERNEL_OPTIONS = kernel_options('guarded-ssd')  # scripts/kernel_profiles.py
# Options accepted by --kernel-option, mapped to the verifier flag each needs (None = none needed).
VERIFY_ALLOW = {
    'BROOK_GPU_SUBMISSION_TIMING': '--allow-gpu-submission-timing',
    'BROOK_BDW_COHERENT_RENDER': '--allow-bdw-coherent-render',
    'BROOK_BDW_RPS_TRIAL': '--allow-bdw-rps-trial',
    'BROOK_DELL_ACPI_MONITOR': '--allow-dell-acpi-monitor',
    # Compiled in but runtime-gated off at every boot (debug-channel commands).
    'BROOK_BDW_PERSISTENT_SCANOUT_MAP': '--allow-bdw-persistent-scanout-map',
    'BROOK_BDW_SCANOUT_FLIP': '--allow-bdw-scanout-flip',
    'BROOK_BDW_ZERO_COPY_SCANOUT': '--allow-bdw-zero-copy-scanout',  # requires BROOK_BDW_SCANOUT_FLIP
    'BROOK_BDW_VIDEO_ENGINE': '--allow-bdw-video-engine',  # VCS0 bring-up, runtime gate off at boot
}


def sha(path):
    return hashlib.sha256(Path(path).read_bytes()).hexdigest()


def run(argv, **kw):
    print('+', ' '.join(str(a) for a in argv), flush=True)
    return subprocess.run([str(a) for a in argv], check=True, **kw)


def build_bridge_objects(build):
    """Build freestanding crypto objects once for the static boot helpers."""
    vendor = ROOT / 'src/third_party/monocypher'
    sources = [
        ROOT / 'src/shared/update/bridge_v3.c',
        vendor / 'monocypher.c',
        vendor / 'monocypher-ed25519.c',
    ]
    objects = []
    for source in sources:
        obj = build / ('boot-helper-' + source.stem + '.o')
        run([os.environ['MUSL_CC'], '-std=c11', '-O2', '-Wall', '-Wextra', '-Werror',
             '-I', vendor, '-c', source, '-o', obj])
        objects.append(obj)
    return vendor, objects


def bridge_compression():
    expression = """let pkgs = import ./nix/nixpkgs.nix {};
        z = pkgs.pkgsCross.musl64.zlib;
        in { outputs = [ z.dev z.static ]; }"""
    result = run(['nix-build', '--no-out-link', '-E', expression, '-A', 'outputs'],
                 cwd=ROOT, stdout=subprocess.PIPE, text=True)
    headers, archive = map(Path, result.stdout.splitlines())
    return ['-DBROOK_BULK_ZLIB', '-I', headers / 'include'], archive / 'lib/libz.a'


def embed_update_helpers(output, build, operator_input):
    """Assemble the same checked bridge helpers for desktop and maintenance boots."""
    boot_image = output / "INITRD.IMG"
    compiled_helpers = {}
    bridge_flags = []
    bridge_objects = []
    if operator_input is not None:
        vendor, bridge_objects = build_bridge_objects(build)
        bridge_flags = ['-DBROOK_BRIDGE_V3', f'-DBROOK_BRIDGE_V3_POLICY_SHA256="{sha(operator_input)}"', '-I', vendor]
        run(['mcopy', '-o', '-i', boot_image, operator_input, '::/ETC/bridge-v3-operators'])
    cc = os.environ['MUSL_CC']
    cxx = os.environ.get('MUSL_CXX') or cc.removesuffix('gcc') + 'g++'
    common = ['-static', '-O2', '-Wall', '-Wextra', '-Werror', *bridge_flags]

    def helper(name, compiler, flags, sources, libraries=()):
        binary = output / name
        run([compiler, *common, *flags, *[ROOT / source for source in sources],
             *bridge_objects, *libraries, '-o', binary])
        run(['mcopy', '-o', '-i', boot_image, binary, '::/BOOT/' + name])
        if subprocess.check_output(['mtype', '-i', boot_image, '::/BOOT/' + name]) != binary.read_bytes():
            sys.exit(name + ' readback mismatch')
        compiled_helpers[name] = sha(binary)

    helper('HWBULK.ELF', cc, [], ['tools/hardware_bulk.c'])
    helper('HWUPDATE.ELF', cc, [], ['tools/hardware_update.c'])
    helper('HWUPSYS.ELF', cc, ['-DBROOK_UPDATE_SYSTEM'], ['tools/hardware_update.c'])
    if operator_input is not None:
        zlib_flags, zlib_archive = bridge_compression()
        helper('HWSTAGE.ELF', cc, ['-DBROOK_BULK_INSTALL_MEDIA'], ['tools/hardware_bulk.c'])
        helper('HWBULKZ.ELF', cc, zlib_flags, ['tools/hardware_bulk.c'], [zlib_archive])
        helper('HWSTORE.ELF', cxx, ['-std=c++17', '-Wno-misleading-indentation'],
               ['tools/hardware_store_receiver.cpp', 'tools/hardware_store_transaction.cpp',
                'tools/hardware_store_validate.cpp'])
    return compiled_helpers


def build_provenance(commit, dirty, source_date_epoch):
    if not re.fullmatch(r'(?:[0-9a-f]{40}|[0-9a-f]{64})', commit):
        raise ValueError('expected a full Git commit for initrd assembly')
    source = 'clock'
    if source_date_epoch is None:
        stamp = datetime.now(timezone.utc)
    else:
        if not re.fullmatch(r'[0-9]+', source_date_epoch):
            raise ValueError('SOURCE_DATE_EPOCH must be a non-negative integer')
        try:
            stamp = datetime.fromtimestamp(int(source_date_epoch), timezone.utc)
        except (ValueError, OverflowError, OSError) as error:
            raise ValueError('SOURCE_DATE_EPOCH is outside the supported date range') from error
        source = 'source-date-epoch'
    timestamp = stamp.replace(microsecond=0).isoformat().replace('+00:00', 'Z')
    marker = f"BROOK_BUILD_V1\n{commit}\n{timestamp}\n{source}\n{'dirty' if dirty else 'clean'}\n"
    fields = {'assembly_commit': commit, 'assembled_utc': timestamp, 'time_source': source, 'dirty': dirty}
    return marker.encode('ascii'), fields


def build_boot_services():
    # Share one pinned package set across both builds and Wayland's dependencies.
    packages = """
        let pkgs = import ./nix/nixpkgs.nix {};
        in {
            compositor = import ./tools/vulkan-compositor-pkg { inherit pkgs; };
            waylandd = pkgs.callPackage ./tools/waylandd-pkg {
                enableVulkanCompositor = true;
                vulkanHeaders = pkgs.vulkan-headers;
                vulkanLoader = pkgs.vulkan-loader;
            };
        }
    """
    result = subprocess.run(['nix-build', '--no-out-link', '-E', packages,
                             '-A', 'compositor', '-A', 'waylandd'],
                            cwd=ROOT, capture_output=True, text=True)
    if result.returncode:
        sys.exit('Nix boot service build failed:\n' + result.stderr)
    compositor, waylandd = map(Path, result.stdout.splitlines())
    return compositor, waylandd


def runtime_paths(elf):
    """Store paths an embedded dynamic ELF needs on the target: interpreter and RUNPATH."""
    text = subprocess.run(['readelf', '-d', '-p', '.interp', str(elf)], capture_output=True, text=True).stdout
    paths = set()
    for line in text.splitlines():
        if 'RUNPATH' in line or 'RPATH' in line:
            for p in line.split('[', 1)[1].rstrip(']').split(':'):
                paths.add('/'.join(p.split('/')[:4]))
        elif '/nix/store/' in line:
            p = line[line.index('/nix/store/'):].strip()
            paths.add('/'.join(p.split('/')[:4]))
    return sorted(paths)


def module_abi():
    for line in MODULE_ABI_HEADER.read_text().splitlines():
        if 'MODULE_ABI_VERSION =' in line:
            return int(line.split('=')[1].strip().rstrip(';'))
    raise RuntimeError('MODULE_ABI_VERSION not found')


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument('--payload-id', required=True)
    p.add_argument('--tag', default='', help='Optional human-readable boot catalog tag')
    p.add_argument('--output', type=Path, required=True, help='new pair directory (must not exist)')
    p.add_argument('--app-selection-config', type=Path,
                   help='host-side app selection JSON from brook_image.py')
    p.add_argument('--shared', type=Path, default=DEFAULT_SHARED, help='private Dell asset directory')
    p.add_argument('--kernel-slot-mib', type=int, choices=(8, 16), default=8,
                   help='16 requires a separately verified 16 MiB loader; default preserves legacy compatibility')
    p.add_argument('--kernel-build', type=Path, default=ROOT / 'build/dell/kernel')
    p.add_argument('--kernel-option', action='append', default=[], metavar='NAME=ON|OFF',
                   help='override one kernel option (repeatable)')
    p.add_argument('--supervisor', default='brook-desktop-supervisor-serial',
                   help='supervisor variant from the vulkan-compositor package')
    p.add_argument('--clearwater-shell', action='store_true', help='build and start the supervised Clearwater shell')
    p.add_argument('--show-kernel-console', action='store_true',
                   help='keep the source startup script\'s Kernel Console window (hidden by default; '
                        'otherwise it opens from Apps > Kernel Console)')
    p.add_argument('--bridge-v3-operators', type=Path,
                   help='LF-terminated allowlist of up to two lowercase Ed25519 public keys')
    p.add_argument('--source-date-epoch', help='explicit Unix timestamp for reproducible assembly metadata; '
                   'pass the desired SOURCE_DATE_EPOCH value here')
    p.add_argument('--keyboard-layout', choices=('gb', 'us'), default='gb')
    p.add_argument('--allow-dirty', action='store_true', help='permit uncommitted changes (recorded)')
    p.add_argument('--ssd-trim', metavar='MARKER',
                   help='one-boot maintenance pair: write /etc/ssd-trim with this marker (e.g. "dry-run", '
                        '"run 1 16"; see docs/ssd-trim.md). Never use it for the default pair')
    p.add_argument('--boot-compression-seed', type=Path,
                   help='also build a signed LZ4 pair for a compression-aware guarded loader')
    p.add_argument('--qemu-check', action='store_true',
                   help='then run scripts/check_dell_image_qemu.py on the pair (results in <output>/qemu-check)')
    a = p.parse_args()
    if a.tag and not re.fullmatch(r"[A-Za-z0-9._-]{1,31}", a.tag):
        p.error("--tag must use 1–31 letters, digits, dots, underscores or hyphens")
    a.output, a.shared = a.output.resolve(), a.shared.resolve()

    if 'HOST_CC' not in os.environ:
        sys.exit('Run inside the pinned dev shell: nix-shell --run "python3 scripts/build_dell_image.py ..."')
    if a.output.exists():
        sys.exit(f'{a.output} already exists; pairs are never overwritten')
    if a.ssd_trim is not None and not re.fullmatch(r'(dry-run|run)( \d{1,6} \d{1,7})?', a.ssd_trim):
        sys.exit('--ssd-trim expects "dry-run" or "run", optionally followed by MIN_MiB MAX_MiB')
    commit = subprocess.run(['git', '-C', ROOT, 'rev-parse', 'HEAD'], capture_output=True, text=True, check=True).stdout.strip()
    dirty = bool(subprocess.run(['git', '-C', ROOT, 'status', '--porcelain', '--untracked-files=no'],
                                capture_output=True, text=True, check=True).stdout.strip())
    if dirty and not a.allow_dirty:
        sys.exit('Working tree has uncommitted changes; commit them or pass --allow-dirty')

    source = a.shared / SOURCE_INITRD
    if sha(source) != SOURCE_INITRD_SHA:
        sys.exit(f'{source} does not match the pinned source initrd')

    options = dict(KERNEL_OPTIONS)
    for item in a.kernel_option:
        name, _, value = item.partition('=')
        if value not in ('ON', 'OFF') or not name.startswith('BROOK_'):
            sys.exit(f'bad --kernel-option {item}')
        options[name] = value

    # 1. Kernel (fresh worktrees have no submodules; only these two are needed)
    if not (ROOT / 'src/third_party/fatfs/source/ff.c').exists() or \
       not (ROOT / 'vendor/uefi-headers/Include/Uefi.h').exists():
        run(['git', '-C', ROOT, 'submodule', 'update', '--init', '--recursive', '--',
             'vendor/uefi-headers', 'src/third_party/fatfs'])
    build = a.kernel_build.resolve()
    operator_policy = None
    operator_input = None
    if a.bridge_v3_operators is not None:
        operator_policy = a.bridge_v3_operators.read_bytes()
        validate_operator_policy(operator_policy)
        build.mkdir(parents=True, exist_ok=True)
        operator_input = build / 'bridge-v3-operators.pub'
        operator_input.write_bytes(operator_policy)
        options['BROOK_BRIDGE_V3'] = 'ON'
    elif options.get('BROOK_BRIDGE_V3') == 'ON':
        p.error('Use --bridge-v3-operators to supply the operator policy')
    else:
        options['BROOK_BRIDGE_V3'] = 'OFF'
    signer = None
    if a.boot_compression_seed:
        from boot_compression import INITRD, KERNEL, compress, read_signer
        signer = read_signer(a.boot_compression_seed, validate_operator_policy(operator_policy or b''))
    if options.get('BROOK_QEMU_LEGACY_OUTBOUND_DEBUG') == 'ON':
        p.error('Legacy outbound debugging is unavailable in guarded pairs')
    options['BROOK_QEMU_LEGACY_OUTBOUND_DEBUG'] = 'OFF'
    configure = ['cmake', '-S', ROOT / 'src/kernel', '-B', build, '-G', 'Ninja', '-DCMAKE_BUILD_TYPE=Release', '-DCMAKE_EXPORT_COMPILE_COMMANDS=ON',
                 f'-DCMAKE_TOOLCHAIN_FILE={ROOT}/cmake/toolchains/kernel-x86_64-clang.cmake']
    configure += [f'-D{k}:BOOL={v}' for k, v in sorted(options.items())]
    if operator_input is not None:
        configure.append(f'-DBROOK_BRIDGE_V3_OPERATOR_KEYS_FILE:FILEPATH={operator_input}')
    # The panic scanner's address is local, private configuration.
    panic_url = os.environ.get('BROOK_PANIC_INGEST_URL') or \
        ((a.shared / 'panic-ingest-url').read_text().strip() if (a.shared / 'panic-ingest-url').exists() else '')
    if panic_url:
        configure.append(f'-DBROOK_PANIC_INGEST_URL={panic_url}')
    archive = a.shared / 'uacpi-6.1.0.tar.gz'
    if archive.exists():
        configure.append(f'-DBROOK_UACPI_ARCHIVE={archive}')
    run(configure)
    run(['cmake', '--build', build])
    kernel = build / 'BROOK.elf'
    if a.app_selection_config:
        from image_profile import evaluate
        from kernel_capabilities import read_kernel_capabilities, require_kernel_capabilities
        config = json.loads(a.app_selection_config.read_text())
        if config.get("target") != "dell-pair":
            p.error("Selection target does not match the Dell pair")
        selection = evaluate(config)
        require_kernel_capabilities(read_kernel_capabilities(kernel),
                                    selection['manifest']['requiredCapabilities'])

    # 2. Userspace boot services
    compositor, waylandd = build_boot_services()
    supervisor = compositor / 'bin' / a.supervisor
    renderer = compositor / 'bin/brook-desktop-renderer'
    provider = waylandd / 'bin/waylandd'
    packages = {'vulkan_compositor': str(compositor), 'waylandd_vulkan': str(waylandd)}
    boot_services = {'VKSUP.ELF': supervisor, 'VKRENDER.ELF': renderer, 'INTLWL.ELF': provider}
    from check_wire_schema import require_matching_wires
    require_matching_wires(kernel, {'VKRENDER.ELF': renderer})  # desktop wire, same tree as the kernel
    clearwater_stage = []
    clearwater_verify = []
    if a.clearwater_shell:
        for filename, option, nix_path in (
            ('CWSUP.ELF', 'clearwater-supervisor', 'tools/vulkan-compositor-pkg/clearwater-supervisor.nix'),
            ('CWSHELL.ELF', 'clearwater-shell', 'tools/clearwater-shell-pkg/default.nix'),
        ):
            result = run(['nix-build', '--no-out-link', ROOT / nix_path], cwd=ROOT,
                         stdout=subprocess.PIPE, text=True)
            package = Path(result.stdout.strip())
            executable = package / 'bin' / filename
            packages[option.replace('-', '_')] = str(package)
            boot_services[filename] = executable
            clearwater_stage.extend(['--' + option, executable])
            clearwater_verify.extend(['--expected-' + option, sha(executable)])
        # The shell talks to this kernel over a versioned wire: both come from
        # this tree, and the build refuses a mismatched pair.
        from check_wire_schema import require_matching_wires
        require_matching_wires(kernel, {'CWSHELL.ELF': boot_services['CWSHELL.ELF']})

    # 3. Prepare the pair
    abi = module_abi()
    run([sys.executable, ROOT / 'scripts/prepare_hardware_kernel_pair.py', '--source-initrd', source,
         '--build', build, '--abi', abi, '--payload-id', a.payload_id, '--output', a.output,
         '--expected-kernel-sha256', sha(kernel), '--kernel-slot-mib', a.kernel_slot_mib, '--include-dell-ps2',
         '--enable-efi-poweroff', '--enable-usb-boot-poweroff',
         '--enable-dell-acpi-monitor', '--enable-ac-loss-poweroff', '--enable-vulkan-desktop',
         '--enable-vulkan-async-partial', '--enable-dell-bcs-present', '--vulkan-supervisor', supervisor,
         '--vulkan-renderer', renderer, '--gpu-source-provider', provider]
        + clearwater_stage + ([] if a.show_kernel_console else ['--hide-kernel-console']), cwd=ROOT / 'scripts')

    # 3b. Verify the shipped helpers individually, including v3 compressed
    # bulk and store, which would otherwise come from the source image.
    compiled_helpers = embed_update_helpers(a.output, build, operator_input)

    # Record assembly provenance inside the initrd and check the exact bytes
    # before hashing the completed image. These fields describe the builder.
    # nix-shell exports an epoch even when the caller wants the build clock.
    # Use only the explicit argument to override the current UTC time.
    provenance, assembly = build_provenance(commit, dirty, a.source_date_epoch)
    image = a.output / 'INITRD.IMG'
    run(['mcopy', '-o', '-i', image, '-', '::/ETC/keyboard-layout'], input=(a.keyboard_layout + '\n').encode())
    # The pinned Dell profile uses xHCI. Enable the existing port and hub
    # watcher so an authenticator inserted after boot gets a device node.
    run(['mcopy', '-o', '-i', image, '-', '::/ETC/usb-hotplug'], input=b'1\n')
    run(['mcopy', '-o', '-i', image, '-', '::/ETC/build-provenance'], input=provenance)
    if subprocess.check_output(['mtype', '-i', str(image), '::/ETC/build-provenance']) != provenance:
        sys.exit('initrd build provenance readback mismatch')
    # NSS (Firefox) trusts roots through p11-kit, which reads only the
    # standard system paths and ignores SSL_CERT_FILE. The pinned source
    # initrd has no /etc/ssl, so every HTTPS page in Firefox failed with
    # "insecure certificate" (nssBadCert). make_initrd.sh packs the same file.
    ca_bundle = Path(os.environ.get('BROOK_CA_BUNDLE') or os.environ.get('SSL_CERT_FILE') or '')
    if not ca_bundle.is_file():
        sys.exit('no CA bundle: set BROOK_CA_BUNDLE or SSL_CERT_FILE (nix-shell sets it)')
    for directory in ('::/ETC/SSL', '::/ETC/SSL/CERTS'):
        if subprocess.run(['mdir', '-i', str(image), directory], capture_output=True).returncode:
            run(['mmd', '-i', image, directory])
    run(['mcopy', '-o', '-i', image, ca_bundle, '::/ETC/SSL/CERTS/ca-certificates.crt'])
    if subprocess.check_output(['mtype', '-i', str(image), '::/ETC/SSL/CERTS/ca-certificates.crt']) != ca_bundle.read_bytes():
        sys.exit('initrd CA bundle readback mismatch')
    if a.ssd_trim is not None:
        # Maintenance-only: the guarded pre-mount TRIM pass (docs/ssd-trim.md)
        # runs only when the boot initrd carries this marker.
        marker = (a.ssd_trim + '\n').encode()
        run(['mcopy', '-o', '-i', image, '-', '::/ETC/ssd-trim'], input=marker)
        if subprocess.check_output(['mtype', '-i', str(image), '::/ETC/ssd-trim']) != marker:
            sys.exit('initrd ssd-trim marker readback mismatch')

    validate_initrd(image)

    # 4. Independent verification
    verify = [sys.executable, ROOT / 'scripts/verify_guarded_desktop_candidate.py', '--candidate', a.output,
              '--source', source, '--reference', source, '--build', build, '--expected-kernel', sha(kernel),
              '--kernel-slot-mib', a.kernel_slot_mib,
              '--expected-source', SOURCE_INITRD_SHA, '--expected-reference', SOURCE_INITRD_SHA, '--abi', abi,
              '--expect-dell-ps2',
              '--allow-vulkan-desktop', '--allow-vulkan-async-partial', '--allow-dell-bcs-present',
              '--allow-ac-loss-poweroff', '--expected-vulkan-supervisor', sha(supervisor),
              '--expected-vulkan-renderer', sha(renderer), '--expected-gpu-provider', sha(provider)]
    verify += clearwater_verify
    for name, digest in compiled_helpers.items():
        verify.extend(['--expected-update-helper', name, digest])
    if operator_input is not None:
        verify.extend(['--expected-bridge-policy', sha(operator_input)])
    verify += [flag for name, flag in VERIFY_ALLOW.items() if options.get(name) == 'ON']
    if not a.show_kernel_console:
        verify.append('--allow-hidden-kernel-console')
    result = subprocess.run([str(x) for x in verify], cwd=ROOT / 'scripts', capture_output=True, text=True)
    if result.returncode:
        sys.exit('verification failed:\n' + result.stdout[-2000:] + result.stderr[-4000:])
    (a.output / 'verify.json').write_text(result.stdout)

    # 5. Manifest
    manifest = {
        'payload_id': a.payload_id, 'commit': commit, 'dirty': dirty, 'module_abi': abi,
        'kernel_slot_mib': a.kernel_slot_mib,
        'tag': a.tag, 'build_time': int(datetime.fromisoformat(assembly['assembled_utc'].replace('Z', '+00:00')).timestamp()),
        'kernel_options': options, 'kernel_console_hidden': not a.show_kernel_console, 'kernel_sha256': sha(a.output / 'kernel.elf'),
        'initrd_sha256': sha(a.output / 'INITRD.IMG'), 'source_initrd_sha256': SOURCE_INITRD_SHA,
        'initrd_assembly': assembly, 'packages': packages,
        'keyboard_layout': a.keyboard_layout,
        'bulk_helper': {'source': 'tools/hardware_bulk.c', 'sha256': compiled_helpers['HWBULK.ELF']},
        'update_helpers': {name: {'source': 'tools/hardware_update.c', 'sha256': compiled_helpers[name]}
                           for name in ('HWUPDATE.ELF', 'HWUPSYS.ELF')},
        'boot_services': {name: {'source': str(path), 'sha256': sha(path), 'runtime_store_paths': runtime_paths(path)}
                          for name, path in boot_services.items()},
    }
    if a.ssd_trim is not None:
        manifest['maintenance'] = {'ssd_trim': a.ssd_trim}
    if operator_input is not None:
        info = (build / 'build_info_generated.cpp').read_text()
        build_id = re.search(r'BuildGitHash\(\) \{ return "([0-9a-f+]+)"; \}', info)
        if not build_id or not commit.startswith(build_id[1].split('+')[0]):
            sys.exit('Kernel build information does not match the candidate source')
        manifest['build_id'] = build_id[1]
        manifest['bridge_v3'] = {'version': 3, 'suite': 1, 'policy_sha256': sha(operator_input),
                                 'helpers_sha256': compiled_helpers}
    if signer is not None:
        stored = a.output / 'boot-compressed'
        stored.mkdir()
        entries = {}
        for name, kind, maximum in (('kernel.elf', KERNEL, kernel_capacity(a.kernel_slot_mib)), ('INITRD.IMG', INITRD, INITRD_MAX)):
            data = compress((a.output / name).read_bytes(), kind, signer, maximum)
            (stored / name).write_bytes(data)
            entries[name] = {'bytes': len(data), 'sha256': sha(stored / name)}
        manifest['boot_compression'] = {
            'codec': 'lz4', 'directory': stored.name, 'public_key': signer.verify_key.encode().hex(),
            'files': entries,
        }
    (a.output / 'build-manifest.json').write_text(json.dumps(manifest, indent=2) + '\n')
    print(json.dumps({k: manifest[k] for k in ('payload_id', 'commit', 'dirty', 'kernel_sha256', 'initrd_sha256')}, indent=2))

    # 6. Optional guarded recovery-to-desktop QEMU/KVM check of the exact pair
    if a.qemu_check:
        check = subprocess.run([sys.executable, ROOT / 'scripts/check_dell_image_qemu.py', '--pair', a.output,
                                '--kernel-build', build, '--shared', a.shared])
        if check.returncode:
            sys.exit(f'QEMU check failed; see {a.output}/qemu-check/verdict.json')


if __name__ == '__main__':
    main()
