#!/usr/bin/env python3
"""QEMU check: Intel HDA playback stays gap-free while every vCPU is saturated.

Run inside nix-shell after building build/release, under the host QEMU lock:
  flock /tmp/brook-qemu.lock python3 scripts/test_audio_load_qemu.py --output DIR
One QEMU (4 vCPUs, 2 GiB). The guest (src/tests/test_audio_load_guest) plays a
square wave on an idle machine, then with busy processes on every vCPU. QEMU's
WAV backend records the HDA output; no host audio device is used. Gaps are
runs of exact zero samples of 10 ms or more inside each phase's tone span.
This exercises the mixer thread and the generic intel_hda driver only; the
Dell runtime queue and its late-service policy are covered by host tests.
"""
import argparse, array, json, os, shutil, socket, subprocess, tempfile, time, wave
from pathlib import Path

root = Path(__file__).resolve().parents[1]
parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument('--output', type=Path, required=True, help='New directory for disposable images and captures')
parser.add_argument('--build', type=Path, default=root / 'build/release')
parser.add_argument('--spinners', type=int, default=12)
parser.add_argument('--seconds', type=float, default=10)
parser.add_argument('--max-gap-ms', type=float, default=50, help='Largest tolerated single gap in the loaded phase')
args = parser.parse_args()
base = args.output.resolve(); base.mkdir(parents=True, exist_ok=False)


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


def phase_stats(samples, amplitude):
    """Left channel only. Span = first..last sample at +/-amplitude."""
    left = samples[0::2]
    hits = [i for i, x in enumerate(left) if abs(x) == amplitude]
    if not hits: return None
    first, last = hits[0], hits[-1]
    gaps, run = [], 0
    for x in left[first:last + 1]:
        if x == 0: run += 1
        else:
            if run >= 441: gaps.append(run)
            run = 0
    return dict(span_ms=round((last - first) / 44.1, 1), tone_frames=len(hits),
                gaps=len(gaps), gap_ms_total=round(sum(gaps) / 44.1, 1),
                gap_ms_max=round(max(gaps) / 44.1, 1) if gaps else 0.0)


run(os.environ['MUSL_CC'], '-static', '-Wall', '-Wextra', '-Werror', '-O2',
    root / 'src/tests/test_audio_load_guest/main.c', '-o', base / 'AUDLOAD.ELF')
probe = base / 'probe'
run('python3', root / 'scripts/make_uefi_probe.py', '--build', args.build, '--output', probe, '--driver', 'intel_hda',
    '--display-width', '800', '--display-height', '600')
# A /data disk unmutes the boot default (30%, as test_audio_persist_qemu.py).
tree = base / 'tree'; tree.mkdir(); (tree / 'BROOK.MNT').write_text('/data\n')
disk = base / 'data.raw'
with disk.open('xb') as stream: stream.truncate(64 << 20)
run('mke2fs', '-q', '-F', '-b', '4096', '-I', '128', '-O', 'none,filetype,sparse_super,large_file', '-d', tree, disk)
media = base / 'probe.raw'; subprocess.run(['cp', '--reflink=auto', str(probe / 'probe.raw'), str(media)], check=True)
initrd = base / 'INITRD.IMG'; shutil.copy2(probe / 'payload/INITRD.IMG', initrd)
run('mcopy', '-i', initrd, base / 'AUDLOAD.ELF', '::BOOT/AUDLOAD.ELF')
rc = base / 'TEST.RC'
rc.write_text(f'set wm\nset vfb none\nkconsole\nrun --console --uid 0 /boot/AUDLOAD.ELF {args.spinners} {args.seconds}\n')
run('mcopy', '-o', '-i', initrd, rc, '::BOOT/INIT.RC')
run('mcopy', '-o', '-i', f'{media}@@1048576', initrd, '::INITRD.IMG')
variables = base / 'VARS.fd'; shutil.copy2(os.environ['OVMF_VARS'], variables); variables.chmod(0o600)
qmp_dir = tempfile.TemporaryDirectory(prefix='brook-qmp-'); qmp_path = Path(qmp_dir.name) / 'qmp.sock'
serial_path = base / 'serial.log'; wav = base / 'output.wav'
argv = ['qemu-system-x86_64', '-machine', 'q35', '-accel', 'kvm', '-cpu', 'host', '-smp', '4', '-m', '2048',
        '-nodefaults', '-drive', 'if=pflash,format=raw,readonly=on,file=' + os.environ['OVMF_CODE'],
        '-drive', f'if=pflash,format=raw,file={variables}', '-device', 'VGA', '-device', 'qemu-xhci,id=usbc',
        '-drive', f'if=none,id=stick,format=raw,readonly=on,file={media}',
        '-device', 'usb-storage,bus=usbc.0,drive=stick,bootindex=1',
        '-drive', f'if=none,id=data,format=raw,cache=none,file={disk}', '-device', 'virtio-blk-pci,drive=data',
        '-audiodev', f'wav,id=sound,path={wav},out.frequency=44100,out.channels=2,out.format=s16',
        '-device', 'ich9-intel-hda', '-device', 'hda-output,audiodev=sound,use-timer=on',
        '-display', 'none', '-serial', f'file:{serial_path}', '-qmp', f'unix:{qmp_path},server=on,wait=off',
        '-no-reboot', '-nic', 'none']
(base / 'argv.json').write_text(json.dumps(argv, indent=2))
env = {k: v for k, v in os.environ.items() if k not in ('WAYLAND_DISPLAY', 'DISPLAY')}
log = (base / 'qemu.log').open('x'); vm = subprocess.Popen(argv, stdout=log, stderr=subprocess.STDOUT, env=env); q = None
try:
    deadline = time.monotonic() + 180
    while time.monotonic() < deadline:
        assert vm.poll() is None, 'QEMU ended early'
        if not q and qmp_path.exists(): q = Qmp(qmp_path)
        serial = serial_path.read_text(errors='replace') if serial_path.exists() else ''
        assert 'AUDIO_LOAD_FAIL' not in serial, serial[-2500:]
        assert 'PANIC_HEX:' not in serial, serial[-2500:]
        if 'AUDIO_LOAD_OK' in serial: break
        time.sleep(.2)
    else: raise TimeoutError(serial[-2500:])
    time.sleep(1); q.call('quit'); vm.wait(timeout=20)
finally:
    if vm.poll() is None:
        try:
            if q: q.call('quit')
            vm.wait(timeout=20)
        except BaseException:
            vm.terminate(); vm.wait(timeout=20)
    if q: q.close()
    log.close(); qmp_dir.cleanup()
with wave.open(str(wav)) as w:
    samples = array.array('h', w.readframes(w.getnframes()))
serial = serial_path.read_text(errors='replace')
# The default master volume is 30%: 4000 -> 1200 (idle), 8000 -> 2400 (loaded).
idle, loaded = phase_stats(samples, 1200), phase_stats(samples, 2400)
audio_lines = [l for l in serial.splitlines() if l.startswith('audio:') or 'HDA' in l][-40:]
result = dict(spinners=args.spinners, seconds=args.seconds, idle=idle, loaded=loaded,
              mixer_thread=[l for l in serial.splitlines() if 'mixer thread started' in l], audio_log=audio_lines)
ok = bool(idle and loaded and loaded['span_ms'] >= args.seconds * 1000 * 0.9 and loaded['gap_ms_max'] <= args.max_gap_ms)
result['passed'] = ok
(base / 'result.json').write_text(json.dumps(result, indent=2) + '\n')
print(json.dumps(result, indent=2))
print('AUDIO_LOAD_QEMU_' + ('PASS' if ok else 'FAIL'), flush=True)
raise SystemExit(0 if ok else 1)
