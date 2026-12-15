"""Host check of the environment sourced by each brook-run launcher."""

import os
from pathlib import Path
import stat
import subprocess
from tempfile import TemporaryDirectory

SESSION_ENV = Path(__file__).resolve().parents[1] / "data/nix-wrappers/brook-session-env.sh"


def launch(root, cwd=None, script="exec env", **overrides):
    # NixOS wraps the host bash with desktop search paths. Inject the input
    # after startup so the test observes only the Brook wrapper. The Nix bash
    # wrapper also injects XDG_CONFIG_DIRS, so clear it the same way.
    data_dirs = overrides.pop("XDG_DATA_DIRS", "")
    config_dirs = overrides.pop("XDG_CONFIG_DIRS", "")
    return subprocess.run(
        ["bash", "-c", 'unset XDG_CONFIG_DIRS; [ -z "$5" ] || export XDG_CONFIG_DIRS="$5"; export XDG_DATA_DIRS="$4"; source "$1" "$2" "$3" || exit; ' + script, "brook-run",
         str(SESSION_ENV), str(root), str(root / "run/user"), data_dirs, config_dirs],
        env={"PATH": os.environ["PATH"], "HOME": "/data/home", **overrides},
        capture_output=True,
        text=True,
        cwd=cwd,
    )


with TemporaryDirectory(prefix="brook-session-test-") as temporary:
    root = Path(temporary)
    runtime = root / "run/user" / str(os.geteuid())
    runtime.mkdir(mode=0o700, parents=True)

    result = launch(root, XDG_RUNTIME_DIR=str(root), XDG_SESSION_TYPE="x11")
    assert result.returncode == 0, result.stderr
    env = dict(line.split("=", 1) for line in result.stdout.splitlines())
    assert env["XDG_SESSION_TYPE"] == "wayland"
    assert env["XDG_DATA_DIRS"].split(":") == [
        "/nix/profile/share", "/usr/share", "/var/lib/flatpak/exports/share",
    ] + (["/data/home/.local/share/flatpak/exports/share"] if os.geteuid() else [])
    assert env["XDG_CONFIG_DIRS"] == "/nix/profile/etc/xdg:/etc/xdg"
    assert env["GSETTINGS_SCHEMA_DIR"] == "/nix/profile/share/brook/gsettings"
    assert env["XDG_RUNTIME_DIR"] == str(runtime)
    assert env["WAYLAND_DISPLAY"] == "wayland-0"
    assert env["QT_QPA_PLATFORMTHEME"] == "kde" and env["KDE_SESSION_VERSION"] == "6"
    assert runtime.stat().st_uid == os.geteuid()
    assert stat.S_IMODE(runtime.stat().st_mode) == 0o700

    runtime.chmod(0o2755)
    result = launch(root, QT_QPA_PLATFORMTHEME="custom", XDG_CONFIG_DIRS="/test/xdg",
                    GSETTINGS_SCHEMA_DIR="/test/schemas",
                    XDG_DATA_DIRS="/custom/share:/var/lib/flatpak/exports/share",
                    FLATPAK_USER_DIR="/custom/installation")
    assert result.returncode == 0, result.stderr
    lines = result.stdout.splitlines()
    assert "QT_QPA_PLATFORMTHEME=custom" in lines
    assert "XDG_CONFIG_DIRS=/test/xdg" in lines
    assert "GSETTINGS_SCHEMA_DIR=/test/schemas" in lines
    expected_dirs = "XDG_DATA_DIRS=/nix/profile/share:/custom/share:/var/lib/flatpak/exports/share"
    if os.geteuid():
        expected_dirs += ":/custom/installation/exports/share"
    assert expected_dirs in lines
    assert stat.S_IMODE(runtime.stat().st_mode) == 0o700

    runtime.rmdir()
    target = root / "target"
    target.mkdir()
    target.chmod(0o755)
    runtime.symlink_to(target, target_is_directory=True)
    result = launch(root)
    assert result.returncode != 0 and "private runtime directory" in result.stderr
    assert stat.S_IMODE(target.stat().st_mode) == 0o755
    assert not result.stdout

    runtime.unlink()
    result = launch(root)
    assert result.returncode == 0, result.stderr
    env = dict(line.split("=", 1) for line in result.stdout.splitlines())
    assert env["WAYLAND_DISPLAY"] == str(root / "wayland-0")
    legacy = root / f"brook-{os.geteuid()}"
    assert env["XDG_RUNTIME_DIR"] == str(legacy)
    assert stat.S_IMODE(legacy.stat().st_mode) == 0o700

    # Apps launched from / (or the boot volume) start in HOME, so GTK Save As
    # opens there; any other working directory is the caller's choice.
    home = root / "home"
    home.mkdir()
    result = launch(root, cwd="/", script="pwd", HOME=str(home))
    assert result.returncode == 0, result.stderr
    assert result.stdout.strip() == str(home)
    result = launch(root, cwd=str(root), script="pwd", HOME=str(home))
    assert result.returncode == 0, result.stderr
    assert result.stdout.strip() == str(root)
    result = launch(root, cwd="/", script="pwd", HOME=str(root / "missing"))
    assert result.returncode == 0, result.stderr
    assert result.stdout.strip() == "/"
