#!/usr/bin/env python3
"""QEMU acceptance for volume and media keys; run inside nix-shell after
building the kernel.

Injects keys with QMP into two disposable boots:
  ps2  the i8042 keyboard: E0 30/2E/20 volume keys and E0 22/19/10/24 media keys
  usb  a usb-kbd behind xHCI: HID keyboard-page Volume Up/Down/Mute usages
       (QEMU's usb-kbd has no Consumer Control interface; that report parser is
       covered by test_media_keys on the host)
Checks the master volume steps 5% (up unmutes), mute toggles, the result is
saved to ~/.config/brook/audio.json, and media keys reach client delivery.
"""
import argparse, json, os, re, shutil, socket, subprocess, tempfile, time
from pathlib import Path

root = Path(__file__).resolve().parents[1]
parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument('--output', type=Path, required=True)
parser.add_argument('--accelerator', choices=('kvm', 'tcg'), default='kvm')
args = parser.parse_args()
base = args.output.resolve(); base.mkdir(parents=True, exist_ok=False)
cpu = 'host' if args.accelerator == 'kvm' else 'max,+rdrand'


def run(*argv): subprocess.run(list(map(str, argv)), check=True)


class Qmp:
    def __init__(self, path):
        self.s = socket.socket(socket.AF_UNIX); self.s.settimeout(10); self.s.connect(str(path))
        self.f = self.s.makefile('rwb', buffering=0); self.f.readline(); self.call('qmp_capabilities')

    def call(self, cmd, arguments=None):
        self.f.write((json.dumps(dict(execute=cmd, **({'arguments': arguments} if arguments else {}))) + '\n').encode())
        while True:
            r = json.loads(self.f.readline())
            if 'return' in r: return r['return']
            if 'error' in r: raise RuntimeError(r)

    def close(self): self.f.close(); self.s.close()


run(os.environ['MUSL_CC'], '-static', '-Wall', '-Wextra', '-Werror', '-O2',
    root / 'src/tests/test_media_keys_guest/main.c', '-o', base / 'MEDIAKEY.ELF')
probe = base / 'probe'
run('python3', root / 'scripts/make_uefi_probe.py', '--output', probe, '--driver', 'intel_hda', '--driver', 'xhci',
    '--usb-read-only', '--display-width', '800', '--display-height', '600')

VOLUME = [('volumeup', 35), ('volumeup', 40), ('volumedown', 35), ('audiomute', 256 | 35),
          ('volumeup', 40), ('audiomute', 256 | 40), ('audiomute', 40)]
MEDIA = [('audioplay', 164), ('audionext', 163), ('audioprev', 165), ('audiostop', 166)]
results = []
for mode in ('ps2', 'usb'):
    d = base / mode; d.mkdir()
    media = d / 'probe.raw'; subprocess.run(['cp', '--reflink=auto', str(probe / 'probe.raw'), str(media)], check=True)
    initrd = d / 'INITRD.IMG'; shutil.copy2(probe / 'payload/INITRD.IMG', initrd)
    run('mcopy', '-i', initrd, base / 'MEDIAKEY.ELF', '::BOOT/MEDIAKEY.ELF')
    rc = d / 'TEST.RC'; rc.write_text('set wm\nset vfb none\nkconsole\nrun --console --uid 0 /boot/MEDIAKEY.ELF\n')
    run('mcopy', '-o', '-i', initrd, rc, '::BOOT/INIT.RC')
    run('mcopy', '-o', '-i', f'{media}@@1048576', initrd, '::INITRD.IMG')
    tree = d / 'tree'; tree.mkdir(); (tree / 'BROOK.MNT').write_text('/data\n')
    disk = d / 'data.raw'
    with disk.open('xb') as stream: stream.truncate(64 << 20)
    run('mke2fs', '-q', '-F', '-b', '4096', '-I', '128', '-O', 'none,filetype,sparse_super,large_file', '-d', tree, disk)
    variables = d / 'VARS.fd'; shutil.copy2(os.environ['OVMF_VARS'], variables); variables.chmod(0o600)
    qmp_dir = tempfile.TemporaryDirectory(prefix='brook-qmp-'); qmp_path = Path(qmp_dir.name) / 'qmp.sock'
    serial_path = d / 'serial.log'
    argv = ['qemu-system-x86_64', '-machine', 'q35', '-accel', args.accelerator, '-cpu', cpu, '-smp', '4', '-m', '2048',
            '-nodefaults', '-drive', 'if=pflash,format=raw,readonly=on,file=' + os.environ['OVMF_CODE'],
            '-drive', f'if=pflash,format=raw,file={variables}', '-device', 'VGA', '-device', 'qemu-xhci,id=usbc',
            '-drive', f'if=none,id=stick,format=raw,readonly=on,file={media}',
            '-device', 'usb-storage,bus=usbc.0,drive=stick,bootindex=1',
            '-drive', f'if=none,id=data,format=raw,cache=none,file={disk}', '-device', 'virtio-blk-pci,drive=data',
            '-audiodev', 'none,id=sound', '-device', 'ich9-intel-hda', '-device', 'hda-output,audiodev=sound',
            '-display', 'none', '-serial', f'file:{serial_path}', '-qmp', f'unix:{qmp_path},server=on,wait=off',
            '-no-reboot', '-nic', 'none']
    if mode == 'usb':
        argv[argv.index('q35')] = 'q35,i8042=off'
        argv += ['-device', 'usb-kbd,id=ukbd,bus=usbc.0']
    (d / 'argv.json').write_text(json.dumps(argv, indent=2))
    log = (d / 'qemu.log').open('x'); vm = subprocess.Popen(argv, stdout=log, stderr=subprocess.STDOUT); q = None

    def serial(): return serial_path.read_text(errors='replace') if serial_path.exists() else ''

    def wait_for(pattern, timeout=30):
        end = time.monotonic() + timeout
        while time.monotonic() < end:
            assert vm.poll() is None, 'QEMU ended early'
            text = serial(); assert 'PANIC_HEX:' not in text
            if re.search(pattern, text): return text
            time.sleep(.05)
        raise TimeoutError(f'{pattern}: {serial()[-2000:]}')

    def press(qcode):
        # usb mode runs without an i8042 (q35,i8042=off): usb-kbd is the only keyboard.
        q.call('send-key', {'keys': [{'type': 'qcode', 'data': qcode}], 'hold-time': 50})
    try:
        end = time.monotonic() + 60
        while not q:
            assert vm.poll() is None and time.monotonic() < end, 'no QMP'
            if qmp_path.exists(): q = Qmp(qmp_path)
            else: time.sleep(.05)
        wait_for(r'MEDIA_KEYS_READY control=30\b', 120)
        if mode == 'usb': wait_for(r'USB keyboard registered as input device')
        seen = []
        for qcode, expected in VOLUME:
            count = serial().count('MEDIA_KEYS_CONTROL')
            press(qcode)
            end = time.monotonic() + 10
            while serial().count('MEDIA_KEYS_CONTROL') == count:
                assert time.monotonic() < end, (qcode, serial()[-1500:])
                time.sleep(.05)
            value = int(re.findall(r'MEDIA_KEYS_CONTROL (\d+)', serial())[-1])
            seen.append((qcode, value))
            assert value == expected, (qcode, value, expected)
        wait_for(r'audio: saved volume 40\n', 10)
        if mode == 'ps2':
            for qcode, code in MEDIA:
                press(qcode)
                wait_for(rf'WM: media key {code} to window', 10)
        text = serial()
        q.call('quit'); vm.wait(timeout=20)
        # Volume keys never reach client delivery; media keys never change the volume.
        assert not re.search(r'WM: media key 11[345] ', text)
        result = dict(mode=mode, passed=True, volume=seen,
                      media=[l for l in text.splitlines() if 'WM: media key' in l],
                      saves=[l for l in text.splitlines() if 'audio: saved volume' in l])
        (d / 'result.json').write_text(json.dumps(result, indent=2) + '\n'); results.append(result)
        print('MEDIA_KEYS_QEMU_PASS', mode, flush=True)
    finally:
        if vm.poll() is None:
            try:
                if q: q.call('quit')
                vm.wait(timeout=20)
            except BaseException:
                vm.terminate(); vm.wait(timeout=20)
        if q: q.close()
        log.close(); qmp_dir.cleanup()
(base / 'result.json').write_text(json.dumps(dict(passed=True, modes=results), indent=2) + '\n')
print('MEDIA_KEYS_QEMU_ALL_PASS', flush=True)
