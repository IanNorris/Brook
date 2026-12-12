import subprocess, sys, time, shutil, tempfile, json, re
from pathlib import Path
sys.path.insert(0, "/data/Programming/Codex/Brook/build/dell-install-remote-debug-intent/scripts")
from plan_dell_generic_qemu import firmware_paths, qemu_command
w = Path(sys.argv[1]); disk = w / "installed-operators.raw"
code, template = firmware_paths()
variables, serial = w / "vars.fd", w / "serial.log"
shutil.copyfile(template, variables)
if serial.exists(): serial.unlink()
with tempfile.TemporaryDirectory(prefix="brook-prepair-kvm-", dir="/tmp") as t:
    argv = qemu_command(code, variables, disk, serial, Path(t) / "monitor.sock")
    argv[argv.index("-accel") + 1] = "kvm"; argv[argv.index("-cpu") + 1] = "host"; argv[argv.index("-m") + 1] = "4096"
    assert argv[argv.index("-nic") + 1] == "none" and any("snapshot=on" in a for a in argv)
    (w / "argv.json").write_text(json.dumps(argv, indent=1))
    p = subprocess.Popen(argv, stdout=subprocess.DEVNULL, stderr=open(w / "qemu.log", "wb"))
    done_at = None; deadline = time.monotonic() + 300
    try:
        while time.monotonic() < deadline and p.poll() is None:
            log = serial.read_bytes() if serial.exists() else b""
            if done_at is None and b"generic-startup: checked desktop script completed" in log:
                done_at = time.monotonic()
            if done_at and time.monotonic() - done_at > 30: break
            time.sleep(1)
    finally:
        p.terminate()
        try: p.wait(timeout=10)
        except subprocess.TimeoutExpired: p.kill(); p.wait()
log = serial.read_bytes()
print("desktop_completed", done_at is not None)
for line in log.splitlines():
    if re.search(rb"BRIDGE_V3_LOCAL|DEBUG_TCP|debug-pairing|pairing|Brook signed slot|generic-startup: (default|loading)|operator", line, re.I):
        print(line.decode(errors="replace")[:200])
