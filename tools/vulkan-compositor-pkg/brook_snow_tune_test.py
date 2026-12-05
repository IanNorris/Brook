"""Exercise the real command using only a private ordinary-file directory."""
import os
from pathlib import Path
import stat
import subprocess
import sys
import tempfile


command = Path(sys.argv[1]).resolve(strict=True)
with tempfile.TemporaryDirectory(prefix="brook-snow-tune-") as folder:
    root = Path(folder)
    config = root / "snow-params"
    env = dict(os.environ, BROOK_SNOW_PARAMS=str(config))

    def run(*args, code=0):
        result = subprocess.run([command, *args], env=env, capture_output=True, text=True, timeout=5)
        assert result.returncode == code, result
        return result

    def values():
        return dict(line.split("=", 1) for line in run("get").stdout.splitlines())

    defaults = values()
    assert len(defaults) == 15 and defaults.pop("front") == "0"
    assert all(value == "1" for value in defaults.values()) and not config.exists()
    keys = run("keys").stdout
    assert "front        0-1 (default 0)" in keys
    assert "Phase 2 cursor brush" in keys

    run("set", "speed=0.5", "density=1.5", "brush=0")
    original = config.read_bytes()
    assert values()["speed"] == "0.5"
    assert stat.S_IMODE(config.stat().st_mode) == 0o644
    for item in ("invalid=2", "size=nan", "speed=1e999", "gravity=1foo"):
        run("set", "speed=2", item, code=2)
        assert config.read_bytes() == original

    with config.open("rb") as old:
        old_stat = os.fstat(old.fileno())
        assert "front clamped to 1" in run("set", "front=9").stderr
        assert config.stat().st_ino != old_stat.st_ino and old.read() == original
    assert values()["density"] == "1.5" and values()["brush"] == "0" and values()["front"] == "1"
    assert list(root.iterdir()) == [config]
    config.write_text("speed=2\nwind=0.5\n" + "#" * 2048)
    before = config.read_bytes()
    run("set", "near=0.5", code=1)
    assert config.read_bytes() == before
    run("reset")
    run("reset")
    assert not config.exists() and values()["front"] == "0"
    config.symlink_to("missing")
    run("set", "wind=1", code=1)
    assert config.is_symlink()
    run("reset")
    assert not config.is_symlink()

print("SNOW_TUNE_CLI_PASS merge, clamp, invalid-input no-op, atomic replace, reset and symlink refusal")
