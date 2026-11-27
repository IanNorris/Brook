#!/usr/bin/env python3
"""QEMU acceptance for persisted master volume and mute; run inside nix-shell
after building the kernel.

Three fresh QEMU processes share one disposable ext2 disk mounted at /data:
  first   no saved state: unmuted at 30% and audible (WAV capture); the guest
          mutes at 65% and the kernel saves ~/.config/brook/audio.json
  second  restored muted 65%; a burst of changes saves only the final 42%; the
          guest then tears the file
  corrupt the torn file falls back to unmuted 30%; a change rewrites it
QEMU's WAV backend captures output; no speakers or host devices are used.
"""
import argparse, array, collections, json, os, shutil, socket, subprocess, tempfile, time, wave
from pathlib import Path

root = Path(__file__).resolve().parents[1]
parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument('--output', type=Path, required=True, help='New directory for disposable images and captures')
parser.add_argument('--accelerator', choices=('kvm', 'tcg'), default='kvm')
args = parser.parse_args()
base = args.output.resolve(); base.mkdir(parents=True, exist_ok=False)
cpu = 'host' if args.accelerator == 'kvm' else 'max,+rdrand'


def run(*argv): subprocess.run(list(map(str, argv)), check=True)


class Qmp:
    def __init__(self, path):
        self.s = socket.socket(socket.AF_UNIX); self.s.settimeout(10); self.s.connect(str(path))
        self.f = self.s.makefile('rwb', buffering=0); self.f.readline(); self.call('qmp_capabilities')

    def call(self, cmd):
        self.f.write((json.dumps(dict(execute=cmd)) + '\n').encode())
        while True:
            r = json.loads(self.f.readline())
            if 'return' in r: return r['return']
            if 'error' in r: raise RuntimeError(r)

    def close(self): self.f.close(); self.s.close()


run(os.environ['MUSL_CC'], '-static', '-Wall', '-Wextra', '-Werror', '-O2',
    root / 'src/tests/test_audio_persist_guest/main.c', '-o', base / 'AUDIOPST.ELF')
probe = base / 'probe'
run('python3', root / 'scripts/make_uefi_probe.py', '--output', probe, '--driver', 'intel_hda',
    '--display-width', '800', '--display-height', '600')
tree = base / 'tree'; tree.mkdir(); (tree / 'BROOK.MNT').write_text('/data\n')
disk = base / 'data.raw'
with disk.open('xb') as stream: stream.truncate(64 << 20)
run('mke2fs', '-q', '-F', '-b', '4096', '-I', '128', '-O', 'none,filetype,sparse_super,large_file', '-d', tree, disk)

results = []
for phase in ('first', 'second', 'corrupt'):
    d = base / phase; d.mkdir()
    media = d / 'probe.raw'; subprocess.run(['cp', '--reflink=auto', str(probe / 'probe.raw'), str(media)], check=True)
    initrd = d / 'INITRD.IMG'; shutil.copy2(probe / 'payload/INITRD.IMG', initrd)
    run('mcopy', '-i', initrd, base / 'AUDIOPST.ELF', '::BOOT/AUDIOPST.ELF')
    rc = d / 'TEST.RC'; rc.write_text(f'set wm\nset vfb none\nkconsole\nrun --console --uid 0 /boot/AUDIOPST.ELF {phase}\n')
    run('mcopy', '-o', '-i', initrd, rc, '::BOOT/INIT.RC')
    run('mcopy', '-o', '-i', f'{media}@@1048576', initrd, '::INITRD.IMG')
    variables = d / 'VARS.fd'; shutil.copy2(os.environ['OVMF_VARS'], variables); variables.chmod(0o600)
    qmp_dir = tempfile.TemporaryDirectory(prefix='brook-qmp-'); qmp_path = Path(qmp_dir.name) / 'qmp.sock'
    serial_path = d / 'serial.log'
    argv = ['qemu-system-x86_64', '-machine', 'q35', '-accel', args.accelerator, '-cpu', cpu, '-smp', '4', '-m', '2048',
            '-nodefaults', '-drive', 'if=pflash,format=raw,readonly=on,file=' + os.environ['OVMF_CODE'],
            '-drive', f'if=pflash,format=raw,file={variables}', '-device', 'VGA', '-device', 'qemu-xhci,id=usbc',
            '-drive', f'if=none,id=stick,format=raw,readonly=on,file={media}',
            '-device', 'usb-storage,bus=usbc.0,drive=stick,bootindex=1',
            '-drive', f'if=none,id=data,format=raw,cache=none,file={disk}', '-device', 'virtio-blk-pci,drive=data',
            '-audiodev', f'wav,id=sound,path={d / "output.wav"},out.frequency=44100,out.channels=2,out.format=s16',
            '-device', 'ich9-intel-hda', '-device', 'hda-output,audiodev=sound,use-timer=' + ('on' if args.accelerator == 'kvm' else 'off'),
            '-display', 'none', '-serial', f'file:{serial_path}', '-qmp', f'unix:{qmp_path},server=on,wait=off',
            '-no-reboot', '-nic', 'none']
    (d / 'argv.json').write_text(json.dumps(argv, indent=2))
    log = (d / 'qemu.log').open('x'); vm = subprocess.Popen(argv, stdout=log, stderr=subprocess.STDOUT); q = None
    try:
        deadline = time.monotonic() + 150
        while time.monotonic() < deadline:
            assert vm.poll() is None, 'QEMU ended early'
            if not q and qmp_path.exists(): q = Qmp(qmp_path)
            serial = serial_path.read_text(errors='replace') if serial_path.exists() else ''
            assert 'AUDIO_PERSIST_FAIL' not in serial, serial[-2500:]
            assert 'PANIC_HEX:' not in serial
            if f'AUDIO_PERSIST_OK {phase}' in serial: break
            time.sleep(.1)
        else: raise TimeoutError(serial[-2500:])
        # Process kill after the guest's own fsync/sync: a restart, not a checked shutdown.
        q.call('quit'); assert vm.wait(timeout=20) == 0
        session = [l for l in serial.splitlines() if 'audio: session volume' in l or 'audio: saved volume' in l]
        result = dict(phase=phase, passed=True, log=session)
        expected = {'first': 'session volume 30 (default, no saved state)',
                    'second': 'session volume 65 muted (saved)',
                    'corrupt': 'session volume 30 (default, saved state corrupt)'}[phase]
        assert any(expected in l for l in session), session
        saves = [l for l in session if 'saved volume' in l]
        if phase == 'second':
            assert saves == [s for s in saves if 'saved volume 42' in s] and len(saves) == 1, ('burst not debounced', saves)
        if phase == 'first':
            with wave.open(str(d / 'output.wav')) as w:
                samples = array.array('h', w.readframes(w.getnframes()))
            counts = collections.Counter(abs(x) for x in samples)
            # 8000-amplitude tone at the 30% default: 2400, never louder.
            assert counts[2400] > 20000, counts.most_common(6)
            assert max(counts) <= 2400, max(counts)
            result['tone_samples_2400'] = counts[2400]
        (d / 'result.json').write_text(json.dumps(result, indent=2) + '\n'); results.append(result)
        print('AUDIO_PERSIST_QEMU_PASS', phase, flush=True)
    finally:
        if vm.poll() is None:
            try:
                if q: q.call('quit')
                vm.wait(timeout=20)
            except BaseException:
                vm.terminate(); vm.wait(timeout=20)
        if q: q.close()
        log.close(); qmp_dir.cleanup()
(base / 'result.json').write_text(json.dumps(dict(passed=True, phases=results), indent=2) + '\n')
print('AUDIO_PERSIST_QEMU_ALL_PASS', flush=True)
