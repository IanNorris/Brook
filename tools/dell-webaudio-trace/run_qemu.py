"""Web Audio and HTML media on Brook with an emulated HDA sink."""
from pathlib import Path
from types import SimpleNamespace
import argparse
import json
import sys
import time

probe = Path(__file__).resolve().parent
parser = argparse.ArgumentParser(description=__doc__)
for name in ("checkout", "output", "bundle", "chromium", "store", "hda", "trace"):
    parser.add_argument("--" + name, required=True, type=Path)
parser.add_argument("--accel", choices=("tcg", "kvm"), default="kvm")
parser.add_argument("--web-first", action="store_true")
parser.add_argument("--alsa-default", action="store_true")
inputs = parser.parse_args()
checkout = inputs.checkout.resolve()
sys.path[:0] = [str(checkout / p) for p in ("scripts", "tools", "tools/vm_bridge")]
from build_rtx_smoke_files import fat_write
from test_xwayland_input_qemu import prepare_files
import test_usb_system_qemu as fixture

output = inputs.output.resolve()
output.mkdir(parents=True)
bundle = inputs.bundle.resolve()
chromium = str(inputs.chromium.resolve())
shell = (
    '#!/nix/profile/bin/bash\n'
    'export HOME=/data/home DISPLAY=:0; unset WAYLAND_DISPLAY\n'
    'sleep 4\n'
    'export LD_PRELOAD=/boot/bin/DSPTRACE.SO\n'
    f'exec {chromium} --ozone-platform=x11 --no-sandbox --disable-gpu --no-first-run '
    '--disable-background-networking --autoplay-policy=no-user-gesture-required '
    '--user-data-dir=/tmp/chromium-audio-probe --enable-logging=stderr '
    '--vmodule=alsa*=3,audio_manager_linux=3,audio_service=3,output_controller=3 '
    + ('--alsa-output-device=default ' if inputs.alsa_default else '')
    + 'file:///boot/AUDIO.HTM\n'
)
page = (probe / "probe.html").read_text().replace(
    'console.log("[brook-audio-probe]", line);',
    'console.log("[brook-audio-probe] " + JSON.stringify(line));'
)
page += ('''<script>
addEventListener("load", () => {
    setTimeout(() => document.getElementById("web").click(), 1000);
    setTimeout(() => document.getElementById("media").click(), 3500);
});
</script>
''' if inputs.web_first else '''<script>
addEventListener("load", () => {
    setTimeout(() => {
        document.getElementById("media").click();
        element.addEventListener("ended", () => {
            setTimeout(() => document.getElementById("web").click(), 1000);
        }, {once: true});
    }, 1000);
});
</script>
''')
# This local serial-only test never attaches or uses a bridge operator key.
seed_placeholder = output / "unused-key-placeholder"
seed_placeholder.touch(mode=0o600)
qemu = output / "qemu-hda"
qemu.write_text(
    '#!/bin/sh\nexec qemu-system-x86_64 "$@" '
    f'-audiodev wav,id=audio,path={output}/output.wav,out.frequency=44100,out.channels=2,out.format=s16 '
    '-device ich9-intel-hda -device hda-output,audiodev=audio,use-timer=on '
    '-fw_cfg name=opt/audio-staging-frames,string=4096\n'
)
qemu.chmod(0o700)
args = SimpleNamespace(
    files=bundle, output=output, probe=probe / "probe.html",
    store=inputs.store.resolve(),
    operator_seed=seed_placeholder, waylandd=None, xwm=None, qemu=str(qemu), accel=inputs.accel,
)
args.files = prepare_files(args, [
    ("BOOT/AUDIO.HTM", page.encode()),
    ("BOOT/BIN/CHRAUDIO", shell.encode()),
    ("BOOT/BIN/DSPTRACE.SO", inputs.trace.read_bytes()),
    ("DRIVERS/INTEL_HDA.MOD", inputs.hda.read_bytes()),
])
initrd = args.files / "INITRD.IMG"
manifest_file = args.files / "manifest.json"
manifest = json.loads(manifest_file.read_text())
rc = (
    "modload /drivers/INTEL_HDA.MOD\n" + manifest["init_rc"] +
    "\nrun --service --console --uid 1000 /nix/profile/bin/bash /boot/bin/CHRAUDIO\n"
)
fat_write(initrd, "BOOT/INIT.RC", rc.encode())
from build_rtx_smoke_files import sha, stick_set
set_file = args.files / "SET.BIN"
set_file.write_bytes(stick_set((args.files / "KERNEL/BROOK.ELF").read_bytes(),
                               initrd.read_bytes(), manifest["payload_id"]))
for member in (initrd, set_file):
    manifest["files"][member.name] = {"bytes": member.stat().st_size, "sha256": sha(member)}
manifest["init_rc"] = rc
manifest_file.write_text(json.dumps(manifest, indent=2) + "\n")
fixture.adopt_prebuilt(args.files)
system, fallback = fixture.make_disks(args)
guest = fixture.Guest(args, system, fallback, "guest")
try:
    guest.wait_log("USB_SYSTEM_READY", timeout=240)
    guest.wait_log('"kind":"web-result"', timeout=240)
    guest.wait_log('"kind":"media-ended"', timeout=240)
    time.sleep(2)
finally:
    guest.stop()
    system.unlink()
    fallback.unlink()
print("Chromium audio console results")
for line in guest.serial.read_text(errors="replace").splitlines():
    if "[brook-audio-probe]" in line or "BROOK_DSP " in line:
        print(line)
