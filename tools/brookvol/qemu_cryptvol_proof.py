#!/usr/bin/env python3
"""QEMU + swtpm proof for BRKVOL1 data volumes and TPM slots (host only).

qemu_cryptvol_proof.py KERNEL OUT [--set FILES_DIR] [--tpm-only-cycles N]

KERNEL is a BROOK_VOLUME_ENCRYPTION + BROOK_CRYPTVOL_QEMU_TEST kernel (flags on,
test secrets read from initrd files). One disposable virtio data disk carries a
GPT partition formatted by brkvolctl (passphrase + recovery slots, an ext2
payload with proof.txt). One swtpm state directory persists for the whole run;
swtpm is restarted per boot with auto-shutdown disabled, like a TPM that stays
powered across platform resets. Phases:

  enrol      passphrase unlock, then `cryptvol enroll tpm-only` and `tpm-pin`
  tpm-only   N boots, no secrets: TPM-only unlock every time
  tpm-pin    TPM+PIN unlock; then a wrong PIN (falls back to TPM-only)
  pcr12      a different update signer in the initrd: PCR 12 differs, the
             PolicyGetDigest check refuses, Unseal is never sent
  loader     one string byte of the Brook loader changed: PCR 4 differs
  again      original media: TPM-only unlock works again
Every boot runs `tpminfo`; lockoutCounter must stay flat. Run under
flock /tmp/brook-qemu.lock with free memory checked first. Never on hardware.
"""
import argparse, json, os, re, shutil, subprocess, sys, time
from pathlib import Path

TREE = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(TREE / 'scripts'))
from build_rtx_smoke_files import build_image, fat_write, stick_set, sha  # noqa: E402
import build_rtx_smoke_files as smoke  # noqa: E402

SET = Path('/data/Programming/Codex/Brook/build/rtx-glass-ce-reacquire-10dec/build/sets/'
           'files-4b40ce07-rtx-trial2d-a-on-triple-prime-unsigned')
SHIM = Path('/data/Programming/Codex/Brook/build/brook-affinity-tpm-batch/build/proof/ready-shim.efi')
SWTPM = '/nix/store/s1f5981r0rhfhmh6gn8i81kbksqxr1gg-swtpm-0.10.1/bin/swtpm'
FV = Path('/nix/store/w0ib58whh6v57v3ijrxxsv6mq5dzcb7h-OVMF-202602-fd/FV')  # OVMF with TPM support
NAMES = ['EFI/BOOT/BOOTX64.EFI', 'BROOK.CFG', 'KERNEL/BROOK.ELF', 'INITRD.IMG', 'SET.BIN']
PASSPHRASE = b'qemu proof passphrase'
PIN = b'2468'

p = argparse.ArgumentParser()
p.add_argument('kernel', type=Path)
p.add_argument('out', type=Path)
p.add_argument('--set', type=Path, default=SET)
p.add_argument('--brkvolctl', type=Path, required=True)
p.add_argument('--tpm-only-cycles', type=int, default=10)
p.add_argument('--only', help='comma-separated phases (debugging)')
a = p.parse_args()
out = a.out.absolute()
out.mkdir(parents=True, exist_ok=False)
env = {k: v for k, v in os.environ.items() if k not in ('WAYLAND_DISPLAY', 'DISPLAY')}


def run(*args, **kw):
    kw.setdefault('env', env)
    return subprocess.run([str(x) for x in args], check=True, **kw)


# ---- Disposable data disk: GPT, one partition, BRKVOL1 with an ext2 payload ----
data = out / 'data.img'
part_offset, part_mib = 1 << 20, 64
with data.open('xb') as f:
    f.truncate(part_offset + part_mib * (1 << 20) + (1 << 20))
run('sfdisk', '--no-reread', '--no-tell-kernel', data,
    input=f'label: gpt\nunit: sectors\n\nstart=2048,size={part_mib * 2048},type=L,name="BROOK_DATA"\n', text=True)
payload_dir = out / 'payload'
payload_dir.mkdir()
(payload_dir / 'proof.txt').write_text('brkvol1 qemu proof: decrypted through XTS in the Brook kernel\n')
payload = out / 'payload.ext2'
data_mib = part_mib - 16  # default 16 MiB header area
run('mkfs.ext2', '-q', '-F', '-b', '4096', '-I', '128', '-m', '0', '-d', payload_dir, payload, f'{data_mib}M')
fmt = run(a.brkvolctl, 'format', data, '--offset', part_offset, '--size-mib', data_mib, '--argon', '65536,3,1',
          '--ext2', payload, capture_output=True, text=True,
          env={**env, 'BROOKVOL_PASSPHRASE': PASSPHRASE.decode()})
(out / 'format.txt').write_text(fmt.stdout)   # includes the disposable recovery key
payload.unlink()

# ---- Boot media per phase ----
signer_alt = ('ab' * 32 + '\n').encode()


def make_stick(phase, files, init_rc, patch_loader=False):
    bundle = out / phase / 'set'
    for n in sorted(set(NAMES) | set(smoke.NAMES) | {'manifest.json'}):
        (bundle / n).parent.mkdir(parents=True, exist_ok=True)
        shutil.copyfile(a.set / n, bundle / n)
    shutil.copyfile(a.kernel, bundle / 'KERNEL/BROOK.ELF')
    initrd = bundle / 'INITRD.IMG'
    run('mdel', '-i', initrd, '::/ETC/usb-system')  # no BROOK_SYSTEM in QEMU: admit the local INIT.RC
    fat_write(initrd, 'BOOT/INIT.RC', init_rc.encode())
    for path, content in files.items():
        fat_write(initrd, path, content)
    manifest = json.loads((bundle / 'manifest.json').read_text())
    manifest['payload_id'] = 'cryptvol-' + phase
    (bundle / 'SET.BIN').write_bytes(stick_set((bundle / 'KERNEL/BROOK.ELF').read_bytes(), initrd.read_bytes(),
                                               manifest['payload_id']))
    manifest['fixture_only'] = 'cryptvol-qemu-proof'
    for n in sorted(set(NAMES) | set(smoke.NAMES)):
        manifest['files'][n] = {'sha256': sha(bundle / n), 'bytes': (bundle / n).stat().st_size}
    (bundle / 'manifest.json').write_text(json.dumps(manifest, indent=2))
    disk = out / phase / 'stick.raw'
    build_image(bundle, manifest['files'], disk)
    image = f'{disk}@@1048576'
    loader = bundle / 'EFI/BOOT/BOOTX64.EFI'
    if patch_loader:
        raw = loader.read_bytes()
        old, new = 'Memory map built'.encode('utf-16-le'), 'Memory map BUILT'.encode('utf-16-le')
        assert raw.count(old) == 1  # a CHAR16 log string: changes the image hash only
        patched = out / phase / 'ORIG.EFI'
        patched.write_bytes(raw.replace(old, new))
        loader = patched
    # CRB through the ready-shim (leaves the CRB in Ready like the RTX PTT).
    run('mcopy', '-i', image, loader, '::/EFI/BOOT/ORIG.EFI')
    run('mcopy', '-o', '-i', image, SHIM, '::/EFI/BOOT/BOOTX64.EFI')
    shutil.rmtree(bundle)
    return disk


variables = out / 'VARS.fd'
shutil.copyfile(FV / 'OVMF_VARS.fd', variables)
os.chmod(variables, 0o600)
state = out / 'tpmstate'
state.mkdir()
# sun_path is limited to 108 bytes: keep the socket in a short private directory.
import tempfile  # noqa: E402
sock_dir = Path(tempfile.mkdtemp(prefix='cvp-', dir=os.environ.get('BROOK_SOCK_DIR', '/tmp')))
sock = sock_dir / 'swtpm.sock'


def boot(phase, i, disk):
    if sock.exists():
        sock.unlink()
    emu = subprocess.Popen([SWTPM, 'socket', '--tpm2', '--tpmstate', f'dir={state}',
                            '--ctrl', f'type=unixio,path={sock},mode=0600', '--flags', 'disable-auto-shutdown',
                            '--log', f'file={out}/swtpm-{phase}-{i}.log,level=1'], env=env)
    for _ in range(100):
        if sock.exists():
            break
        time.sleep(0.1)
    serial = out / phase / f'serial-{i}.log'
    qemu = ['qemu-system-x86_64', '-machine', 'q35', '-accel', 'kvm', '-cpu', 'host', '-smp', '4', '-m', '4096',
            '-nodefaults', '-display', 'none', '-monitor', 'none', '-device', 'VGA', '-serial', f'file:{serial}',
            '-no-reboot', '-fw_cfg', 'name=opt/brook/power,string=q35-reset',
            '-drive', f'if=pflash,format=raw,readonly=on,file={FV}/OVMF_CODE.fd',
            '-drive', f'if=pflash,format=raw,file={variables}',
            '-drive', f'if=none,id=stick,format=raw,file={disk}', '-device', 'qemu-xhci,id=usbc',
            '-device', 'usb-storage,bus=usbc.0,drive=stick,bootindex=1',
            '-drive', f'if=none,id=data,format=raw,file={data}', '-device', 'virtio-blk-pci,drive=data',
            '-chardev', f'socket,id=chrtpm,path={sock}', '-tpmdev', 'emulator,id=tpm0,chardev=chrtpm',
            '-device', 'tpm-crb,tpmdev=tpm0']
    t0 = time.time()
    vm = subprocess.Popen(qemu, env=env, stdout=open(out / phase / f'qemu-{i}.log', 'wb'), stderr=subprocess.STDOUT)
    try:
        code = vm.wait(timeout=240)
    except subprocess.TimeoutExpired:
        vm.kill()
        vm.wait()
        code = 'timeout'
    emu.terminate()
    try:
        emu.wait(5)
    except subprocess.TimeoutExpired:
        emu.kill()
        emu.wait()
    log = serial.read_text(errors='replace')
    info = re.search(r'tpm: info reason=console result=(\S+) .*lockoutCounter=(-?\d+)', log)
    unlocked = re.search(r'cryptvol: volume 0 unlocked via (\S+) slot=(\d+) factors=(0x[0-9a-f]+)', log)
    cyc = {'phase': phase, 'boot': i, 'qemu_exit': code, 'secs': round(time.time() - t0, 1),
           'lockout_counter': info and int(info.group(2)),
           'unlocked_via': unlocked and unlocked.group(1), 'slot': unlocked and int(unlocked.group(2)),
           'factors': unlocked and unlocked.group(3),
           'proof_read': 'cryptvol: proof.txt: brkvol1 qemu proof' in log,
           'capped': 'cryptvol: PCR 12 capped' in log,
           'policy_mismatch': 'status=pcr-policy-mismatch' in log,
           'unseal_not_sent': 'TPM2_Unseal not sent' in log,
           'cryptvol': [l for l in log.splitlines() if l.startswith('cryptvol:')]}
    print(json.dumps({k: v for k, v in cyc.items() if k != 'cryptvol'}), flush=True)
    return cyc


base_rc = 'cryptvol status\n{extra}tpminfo\nreboot\n'
phases = [
    ('enrol', {'ETC/cryptvol-test-passphrase': PASSPHRASE + b'\n', 'ETC/cryptvol-enrol-pin': PIN + b'\n'},
     base_rc.format(extra='cryptvol enroll tpm-only\ncryptvol enroll tpm-pin /etc/cryptvol-enrol-pin\n'
                          'cryptvol status\n'), False, 1),
    ('tpm-only', {}, base_rc.format(extra=''), False, a.tpm_only_cycles),
    ('tpm-pin', {'ETC/cryptvol-test-pin': PIN + b'\n'}, base_rc.format(extra=''), False, 1),
    ('wrong-pin', {'ETC/cryptvol-test-pin': b'1357\n'}, base_rc.format(extra=''), False, 1),
    ('pcr12', {'ETC/rtx-update-signer': signer_alt}, base_rc.format(extra=''), False, 1),
    ('loader', {}, base_rc.format(extra=''), True, 1),
    ('again', {}, base_rc.format(extra=''), False, 1),
]
only = set(a.only.split(',')) if a.only else None
result = {'kernel_sha256': sha(a.kernel), 'boots': []}
for phase, files, rc, patch, count in phases:
    if only and phase not in only:
        continue
    disk = make_stick(phase, files, rc, patch)
    for i in range(count):
        cyc = boot(phase, i, disk)
        # OVMF occasionally fails to enumerate the USB stick ("BdsDxe: failed to
        # load Boot0002 ... Not Found") and never starts Brook; retry such a boot
        # once and keep the record of the firmware failure.
        log = (out / phase / f'serial-{i}.log').read_text(errors='replace')
        if 'cryptvol:' not in log and 'BdsDxe: failed to load' in log:
            (out / phase / f'serial-{i}.log').rename(out / phase / f'serial-{i}-firmware-miss.log')
            cyc = boot(phase, i, disk)
            cyc['firmware_retry'] = True
        result['boots'].append(cyc)
    disk.unlink()
result['lockout_counters'] = [b['lockout_counter'] for b in result['boots']]
(out / 'verdict.json').write_text(json.dumps(result, indent=2) + '\n')
data.unlink()
shutil.rmtree(sock_dir, ignore_errors=True)
print('LOCKOUT_COUNTERS', result['lockout_counters'])
