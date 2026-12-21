import os
from pathlib import Path
import signal
import subprocess
import sys
import tempfile
import time

with tempfile.TemporaryDirectory(prefix="brook-supervisor-test-") as tmp:
    root = Path(tmp)
    child = root / "renderer"
    child.write_text("#!/bin/sh\n"
                     "echo x >> \"$BROOK_TEST_STARTS\"\n"
                     "test \"$(wc -l < \"$BROOK_TEST_STARTS\")\" -gt 1 || exit 7\n"
                     "echo $$ > \"$BROOK_TEST_PID\"\n"
                     "exec sleep 30\n")
    child.chmod(0o755)
    env = dict(os.environ, BROOK_TEST_STARTS=str(root / "starts"), BROOK_TEST_PID=str(root / "pid"))
    proc = subprocess.Popen([sys.argv[1], str(child)], env=env, stdout=subprocess.DEVNULL, stderr=subprocess.PIPE)
    try:
        deadline = time.monotonic() + 8
        while time.monotonic() < deadline and not (root / "pid").exists():
            if proc.poll() is not None:
                raise AssertionError("supervisor exited before restart")
            time.sleep(0.05)
        assert (root / "pid").exists(), "renderer was not restarted"
        pid = int((root / "pid").read_text())
        proc.send_signal(signal.SIGTERM)
        assert proc.wait(timeout=5) == 0
        try:
            os.kill(pid, 0)
        except ProcessLookupError:
            pass
        else:
            raise AssertionError("renderer survived supervisor shutdown")
    finally:
        if proc.poll() is None:
            proc.kill()
            proc.wait()
        proc.stderr.close()
print("DESKTOP_SUPERVISOR_RESTART_PASS")

with tempfile.TemporaryDirectory(prefix="brook-supervisor-weather-") as tmp:
    root = Path(tmp)
    child = root / "renderer"
    seen = root / "seen"
    child.write_text('#!/bin/sh\nprintf "%s %s\\n" "$BROOK_RENDER_SNOW" "$BROOK_RENDER_RAIN" > "$BROOK_TEST_SEEN"\n'
                     'exec sleep 10\n')
    child.chmod(0o755)
    # glass-snow is a kill switch (9 Dec): without the NVIDIA Glass compositor an unset or empty
    # value keeps Snow off (the Intel lite tier is not shipped); "1" still opts in.
    for request, expected in ((None,"0"), ("","0"), ("0","0"), ("1","1"), ("invalid","0")):
        env = dict(os.environ, BROOK_TEST_SEEN=str(seen), BROOK_RENDER_SNOW="1", BROOK_GLASS_RAIN="0")
        env.pop("BROOK_GLASS_SNOW",None)
        if request is not None:
            env["BROOK_GLASS_SNOW"]=request
        proc = subprocess.Popen([sys.argv[1],str(child)],env=env,stderr=subprocess.PIPE)
        try:
            deadline=time.monotonic()+5
            while time.monotonic()<deadline and (not seen.exists() or not seen.stat().st_size):
                time.sleep(0.05)
            assert seen.read_text().strip()==expected+" 0"
            proc.send_signal(signal.SIGTERM)
            assert proc.wait(timeout=5)==0
        finally:
            if proc.poll() is None:proc.kill();proc.wait()
            proc.stderr.close()
        seen.unlink()
print("DESKTOP_SUPERVISOR_WEATHER_DEFAULT_OFF_PASS")

with tempfile.TemporaryDirectory(prefix="brook-supervisor-partial-") as tmp:
    root=Path(tmp);child=root/"renderer";seen=root/"seen"
    child.write_text('#!/bin/sh\nprintf "%s\\n" "$BROOK_RENDER_PARTIAL" > "$BROOK_TEST_SEEN"\nexec sleep 30\n')
    child.chmod(0o755)
    proc=subprocess.Popen([sys.argv[1],"--partial",str(child)],env=dict(os.environ,BROOK_TEST_SEEN=str(seen)),stderr=subprocess.PIPE)
    try:
        deadline=time.monotonic()+5
        while time.monotonic()<deadline and not seen.exists():time.sleep(0.05)
        assert seen.read_text().strip()=="1"
        proc.send_signal(signal.SIGTERM);assert proc.wait(timeout=5)==0
    finally:
        if proc.poll() is None:proc.kill();proc.wait()
        proc.stderr.close()
print("DESKTOP_SUPERVISOR_PARTIAL_PASS")

with tempfile.TemporaryDirectory(prefix="brook-supervisor-async-") as tmp:
    root=Path(tmp);child=root/"renderer";seen=root/"seen"
    child.write_text('#!/bin/sh\nprintf "%s %s %s\\n" "$BROOK_RENDER_ASYNC_PARTIAL" "$BROOK_RENDER_BUFFER_COUNT" "$BROOK_RENDER_ASYNC_PARTIAL_GRACE" > "$BROOK_TEST_SEEN"\nexec sleep 30\n')
    child.chmod(0o755)
    env = dict(os.environ, BROOK_TEST_SEEN=str(seen), BROOK_RENDER_BUFFER_COUNT="3")
    env.pop("BROOK_RENDER_ASYNC_PARTIAL_GRACE", None)
    cases = (("1", env), ("0", dict(env, BROOK_RENDER_ASYNC_PARTIAL_GRACE="0")))
    for expected_grace, child_env in cases:
        proc = subprocess.Popen([sys.argv[1], "--async-partial", str(child)], env=child_env, stderr=subprocess.PIPE)
        try:
            deadline = time.monotonic()+5
            while time.monotonic()<deadline and not seen.exists():
                time.sleep(0.05)
            assert seen.read_text().strip() == "1 2 " + expected_grace
            proc.send_signal(signal.SIGTERM)
            assert proc.wait(timeout=5) == 0
        finally:
            if proc.poll() is None:
                proc.kill()
                proc.wait()
            proc.stderr.close()
        seen.unlink()
assert subprocess.run([sys.argv[1],"--async-partial","--partial","/bin/true"],capture_output=True).returncode==2
print("DESKTOP_SUPERVISOR_ASYNC_PARTIAL_PASS")

# The boot (serial) supervisor passes BROOK_RENDER_PIPELINE through, so a
# live A/B needs only a restart with a different environment.
if len(sys.argv)>2:
    with tempfile.TemporaryDirectory(prefix="brook-supervisor-pipeline-") as tmp:
        root=Path(tmp);child=root/"renderer";seen=root/"seen"
        child.write_text('#!/bin/sh\nprintf "%s %s %s\\n" "$BROOK_RENDER_PIPELINE" "$BROOK_RENDER_ASYNC_PARTIAL_SERIAL" "$BROOK_RENDER_BUFFER_COUNT" > "$BROOK_TEST_SEEN"\nexec sleep 30\n')
        child.chmod(0o755)
        base=dict(os.environ,BROOK_TEST_SEEN=str(seen));base.pop("BROOK_RENDER_PIPELINE",None)
        proc=subprocess.Popen([sys.argv[2],"--async-partial",str(child)],env=dict(base,BROOK_RENDER_PIPELINE="2"),stderr=subprocess.PIPE)
        try:
            deadline=time.monotonic()+5
            while time.monotonic()<deadline and not seen.exists():time.sleep(0.05)
            assert seen.read_text().strip()=="2 1 2"
            proc.send_signal(signal.SIGTERM);assert proc.wait(timeout=5)==0
        finally:
            if proc.poll() is None:proc.kill();proc.wait()
            proc.stderr.close()
        seen.unlink()
        proc=subprocess.Popen([sys.argv[2],"--async-partial","--pipeline",str(child)],env=base,stderr=subprocess.PIPE)
        try:
            deadline=time.monotonic()+5
            while time.monotonic()<deadline and not seen.exists():time.sleep(0.05)
            assert seen.read_text().strip()=="2 1 2"
            proc.send_signal(signal.SIGTERM);assert proc.wait(timeout=5)==0
        finally:
            if proc.poll() is None:proc.kill();proc.wait()
            proc.stderr.close()
    assert subprocess.run([sys.argv[2],"--pipeline","/bin/true"],capture_output=True).returncode==2
    print("DESKTOP_SUPERVISOR_PIPELINE_ENV_PASS")

with tempfile.TemporaryDirectory(prefix="brook-supervisor-source-") as tmp:
    root=Path(tmp);child=root/"renderer";seen=root/"seen"
    child.write_text('#!/bin/sh\nprintf "%s %s %s %s\\n" "$BROOK_RENDER_PARTIAL" "$BROOK_DESKTOP_GPU_SOCKET" "$BROOK_RENDER_SELECTIVE_CAPTURE" "$BROOK_RENDER_GPU_SOURCE_TRACE" > "$BROOK_TEST_SEEN"\nexec sleep 30\n')
    child.chmod(0o755)
    proc=subprocess.Popen([sys.argv[1],"--partial","--gpu-source","/tmp/test.sock","--trace-gpu-source",str(child)],env=dict(os.environ,BROOK_TEST_SEEN=str(seen)),stderr=subprocess.PIPE)
    try:
        deadline=time.monotonic()+5
        while time.monotonic()<deadline and not seen.exists():time.sleep(0.05)
        assert seen.read_text().strip()=="1 /tmp/test.sock 1 1"
        proc.send_signal(signal.SIGTERM);assert proc.wait(timeout=5)==0
    finally:
        if proc.poll() is None:proc.kill();proc.wait()
        proc.stderr.close()
assert subprocess.run([sys.argv[1],"--gpu-source","relative","/bin/true"],capture_output=True).returncode==2
assert subprocess.run([sys.argv[1],"--trace-gpu-source","/bin/true"],capture_output=True).returncode==2
print("DESKTOP_SUPERVISOR_SOURCE_PASS")

with tempfile.TemporaryDirectory(prefix="brook-supervisor-kernel-restart-") as tmp:
    root = Path(tmp)
    starts = root / "starts"
    child = root / "renderer"
    child.write_text('#!/bin/sh\n'
                     'echo x >> "$BROOK_TEST_STARTS"\n'
                     'case "$(wc -l < "$BROOK_TEST_STARTS")" in\n'
                     '  1|4) kill -KILL "$$";;\n'
                     '  2) exit 7;;\n'
                     '  3) kill -USR2 "$$";;\n'
                     'esac\n'
                     'exec sleep 30\n')
    child.chmod(0o755)
    env = dict(os.environ, BROOK_TEST_STARTS=str(starts))
    proc = subprocess.Popen([sys.argv[1], str(child)], env=env, stderr=subprocess.PIPE)
    try:
        deadline = time.monotonic() + 12
        while time.monotonic() < deadline:
            if starts.exists() and len(starts.read_text().splitlines()) >= 5:
                break
            assert proc.poll() is None
            time.sleep(0.05)
        assert starts.read_text().splitlines() == ["x"] * 5
        proc.send_signal(signal.SIGTERM)
        _, stderr = proc.communicate(timeout=5)
        assert proc.returncode == 0
        exited = [line for line in stderr.decode().splitlines() if "SUPERVISOR_EXIT" in line]
        assert exited == [
            f"DESKTOP_SUPERVISOR_EXIT status={signal.SIGKILL} retry_s=1",
            "DESKTOP_SUPERVISOR_EXIT status=1792 retry_s=2",
            f"DESKTOP_SUPERVISOR_EXIT status={signal.SIGUSR2} retry_s=1",
            f"DESKTOP_SUPERVISOR_EXIT status={signal.SIGKILL} retry_s=4",
        ], exited
    finally:
        if proc.poll() is None:
            proc.send_signal(signal.SIGTERM)
            proc.wait(timeout=5)
        proc.stderr.close()
print("DESKTOP_SUPERVISOR_KERNEL_RESTART_PASS")

with tempfile.TemporaryDirectory(prefix="brook-supervisor-nv-glass-") as tmp:
    root = Path(tmp)
    child = root / "renderer"
    seen = root / "seen"
    icd = root / "nouveau_icd.json"
    icd.touch()
    child.write_text(
        "#!/bin/sh\n"
        'printf "%s\\n" "$VK_DRIVER_FILES" "$BROOK_RENDER_NV_GLASS" "$BROOK_RENDER_BLUR" '
        '"$BROOK_RENDER_PIPELINE" "$BROOK_RENDER_PARTIAL" "$BROOK_RENDER_ASYNC_PARTIAL" '
        '"$BROOK_DESKTOP_GPU_SOCKET" >> "$BROOK_TEST_SEEN"\n'
        "exit 78\n"
    )
    child.chmod(0o755)
    env = dict(os.environ, BROOK_TEST_SEEN=str(seen), VK_DRIVER_FILES="/wrong.json",
               BROOK_RENDER_PIPELINE="2", BROOK_RENDER_PARTIAL="1", BROOK_RENDER_ASYNC_PARTIAL="1",
               BROOK_DESKTOP_GPU_SOCKET="/unwanted.sock",
               BROOK_SUPERVISOR_NV_MARKER_DIR=str(root / "markers"))
    (root / "markers").mkdir()
    env.pop("BROOK_RENDER_BLUR", None)
    env.pop("NVK_BROOK_LARGE_VA", None)
    argv = [sys.argv[1], "--nv-glass", str(icd), str(child)]
    fallback = subprocess.run(argv, env=env, capture_output=True, timeout=5, check=True)
    assert b"DESKTOP_SUPERVISOR_NV_FALLBACK renderer declined" in fallback.stderr
    assert seen.read_text().splitlines() == [str(icd), "1", "1", "1", "", "", ""]
    seen.unlink()
    subprocess.run(argv + ["--nv-glass-no-blur"], env=dict(env, BROOK_RENDER_BLUR="1"),
                   capture_output=True, timeout=5, check=True)
    assert seen.read_text().splitlines() == [str(icd), "1", "0", "1", "", "", ""]
    seen.unlink()
    # Boot feature nv-glass-blur=off (BROOK_NV_GLASS_BLUR=0 from the shell) turns blur off;
    # "1" (the default) keeps it on.
    subprocess.run(argv, env=dict(env, BROOK_NV_GLASS_BLUR="0", BROOK_RENDER_BLUR="1"),
                   capture_output=True, timeout=5, check=True)
    assert seen.read_text().splitlines() == [str(icd), "1", "0", "1", "", "", ""]
    seen.unlink()
    subprocess.run(argv, env=dict(env, BROOK_NV_GLASS_BLUR="1"), capture_output=True, timeout=5, check=True)
    assert seen.read_text().splitlines() == [str(icd), "1", "1", "1", "", "", ""]
    seen.unlink()
    # Large-VA NVK pages for Glass: only /etc/nv-glass-large-va (absent on the build host) or the
    # shell's own NVK_BROOK_LARGE_VA turns them on; the supervisor never invents the variable.
    child.write_text('#!/bin/sh\nprintf "<%s>\\n" "${NVK_BROOK_LARGE_VA-unset}" >> "$BROOK_TEST_SEEN"\nexit 78\n')
    if not os.path.exists("/etc/nv-glass-large-va"):
        for request, expected in ((None,"<unset>"), ("0","<0>"), ("1","<1>")):
            vaEnv = dict(env)
            vaEnv.pop("NVK_BROOK_LARGE_VA", None)
            if request is not None: vaEnv["NVK_BROOK_LARGE_VA"] = request
            subprocess.run(argv, env=vaEnv, capture_output=True, timeout=5, check=True)
            assert seen.read_text().splitlines() == [expected], (request, seen.read_text())
            seen.unlink()
        # T36 runtime marker <dir>/brook-nv-glass-large-va: on for Glass, but the shell still wins.
        marker = root / "markers" / "brook-nv-glass-large-va"
        marker.touch()
        for request, expected in ((None,"<1>"), ("0","<0>")):
            vaEnv = dict(env)
            if request is not None: vaEnv["NVK_BROOK_LARGE_VA"] = request
            subprocess.run(argv, env=vaEnv, capture_output=True, timeout=5, check=True)
            assert seen.read_text().splitlines() == [expected], (request, seen.read_text())
            seen.unlink()
        marker.unlink()
    # T36 runtime ICD override <dir>/brook-nv-glass-icd. A renderer on the override that exits
    # within its trial disables the override, and the next start uses --nv-glass's ICD again
    # (here the stub then declines, which is the normal fallback path).
    child.write_text('#!/bin/sh\nprintf "%s\\n" "$VK_DRIVER_FILES" >> "$BROOK_TEST_SEEN"\nexit 78\n')
    alternative = root / "large_va_icd.json"
    alternative.touch()
    override = root / "markers" / "brook-nv-glass-icd"
    override.write_text(str(alternative) + "\n")
    trial = subprocess.run(argv, env=env, capture_output=True, timeout=10, check=True)
    assert seen.read_text().splitlines() == [str(alternative), str(icd)], seen.read_text()
    assert b"DESKTOP_SUPERVISOR_NV_ICD icd=" + str(alternative).encode() in trial.stderr
    assert b"DESKTOP_SUPERVISOR_NV_ICD_OVERRIDE_FAILED" in trial.stderr
    assert b"DESKTOP_SUPERVISOR_NV_FALLBACK renderer declined" in trial.stderr
    seen.unlink()
    # An unreadable or relative override is ignored: the boot ICD is used from the first start.
    for bad in (str(root / "missing.json"), "relative.json", str(root / "renderer")):
        override.write_text(bad + "\n")
        ignored = subprocess.run(argv, env=env, capture_output=True, timeout=5, check=True)
        assert seen.read_text().splitlines() == [str(icd)], (bad, seen.read_text())
        assert b"DESKTOP_SUPERVISOR_NV_ICD_OVERRIDE_IGNORED" in ignored.stderr, bad
        seen.unlink()
    override.unlink()
    # glass-snow on the NVIDIA Glass compositor: unset/empty is the RTX image default (on, a kill
    # switch); only an explicit "0" (Features off) withholds Snow from the renderer.
    child.write_text('#!/bin/sh\nprintf "%s\\n" "$BROOK_RENDER_SNOW" >> "$BROOK_TEST_SEEN"\nexit 78\n')
    for request, expected in ((None,"1"), ("","1"), ("1","1"), ("0","0"), ("invalid","0")):
        snowEnv = dict(env, BROOK_RENDER_SNOW="1" if expected=="0" else "0")
        snowEnv.pop("BROOK_GLASS_SNOW", None)
        if request is not None:
            snowEnv["BROOK_GLASS_SNOW"] = request
        subprocess.run(argv, env=snowEnv, capture_output=True, timeout=5, check=True)
        assert seen.read_text().splitlines() == [expected], (request, seen.read_text())
        seen.unlink()
    child.write_text(
        "#!/bin/sh\n"
        'printf "attempt\\n" >> "$BROOK_TEST_SEEN"\n'
        'case $(wc -l < "$BROOK_TEST_SEEN") in 1|2) exit 75;; *) exit 78;; esac\n'
    )
    recovery = subprocess.run(argv, env=env, capture_output=True, timeout=8, check=True)
    assert seen.read_text().splitlines() == ["attempt"] * 3
    assert [line for line in recovery.stderr.splitlines() if b"NV_REARM" in line] == [
        b"DESKTOP_SUPERVISOR_NV_REARM retry_s=1",
        b"DESKTOP_SUPERVISOR_NV_REARM retry_s=2",
    ]
    assert b"DESKTOP_SUPERVISOR_NV_FALLBACK renderer declined" in recovery.stderr
    seen.unlink()
    icd.unlink()
    unavailable = subprocess.run(argv, env=env, capture_output=True, timeout=5, check=True)
    assert b"DESKTOP_SUPERVISOR_NV_FALLBACK ICD unavailable" in unavailable.stderr
    assert not seen.exists()
    for incompatible in (["--partial"], ["--async-partial"], ["--gpu-source", "/tmp/source"]):
        bad = subprocess.run(argv + incompatible, env=env, capture_output=True, timeout=5, check=False)
        assert bad.returncode == 2
print("DESKTOP_SUPERVISOR_NV_GLASS_PASS")

# Boot feature glass-rain=off (BROOK_GLASS_RAIN=0 from the shell) turns the rain off;
# "1" (the default) or no value leaves the renderer's own default (on).
for feature, want in (("0", "0"), ("1", "unset"), (None, "unset")):
    with tempfile.TemporaryDirectory(prefix="brook-supervisor-glass-rain-") as tmp:
        root=Path(tmp);child=root/"renderer";seen=root/"seen"
        child.write_text('#!/bin/sh\nprintf "%s\\n" "${BROOK_RENDER_RAIN-unset}" > "$BROOK_TEST_SEEN"\nexec sleep 30\n')
        child.chmod(0o755)
        env=dict(os.environ,BROOK_TEST_SEEN=str(seen));env.pop("BROOK_RENDER_RAIN",None)
        if feature is not None:env["BROOK_GLASS_RAIN"]=feature
        proc=subprocess.Popen([sys.argv[1],str(child)],env=env,stderr=subprocess.PIPE)
        try:
            deadline=time.monotonic()+5
            while time.monotonic()<deadline and not (seen.exists() and seen.read_text()):time.sleep(0.05)
            assert seen.read_text().strip()==want,(feature,seen.read_text())
            proc.send_signal(signal.SIGTERM);assert proc.wait(timeout=5)==0
        finally:
            if proc.poll() is None:proc.kill();proc.wait()
            proc.stderr.close()
print("DESKTOP_SUPERVISOR_GLASS_RAIN_PASS")
