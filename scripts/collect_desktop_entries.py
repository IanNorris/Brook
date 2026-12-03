#!/usr/bin/env python3
"""Collect freedesktop .desktop entries and convert icons for Brook OS launcher.

Scans Nix store closures for .desktop files, extracts metadata (Name, Exec,
Icon, Categories), finds matching icons from hicolor icon themes, converts
them to Brook's raw RGBA format, and outputs:

  - applications.idx: text manifest (one entry per line, tab-separated)
  - icons/<name>.rgba: raw 24x24 little-endian ARGB (24*24*4 bytes)

Usage:
    python3 collect_desktop_entries.py <nix_disk_mount> <output_dir>

The script scans <nix_disk_mount>/store/*/share/applications/*.desktop
and <nix_disk_mount>/store/*/share/icons/hicolor/ for matching icons.

Output manifest format (applications.idx):
    Name<TAB>Exec<TAB>IconFile<TAB>Categories<TAB>AppId[<TAB>Comment[<TAB>StartupWMClass[<TAB>IconName]]]
    Qalculate!<TAB>qalculate-gtk<TAB>qalculate.rgba<TAB>Utility;Calculator;
"""

import os
import sys
import struct
import configparser
import glob
import io
import shlex
from pathlib import Path


ICON_SIZE = 24  # Target icon size in pixels

# Brook-specific launch wrappers for GL games. The upstream .desktop Exec runs
# the raw nix binary, but these games need a per-app play wrapper on the nix
# disk that adds the writable HOME/XDG cache redirect (ext2 /data) and audio
# settings. The global virgl GL env now lives in the kernel default env, so the
# wrapper is only needed for those per-app concerns. Keyed on the raw Exec's
# first token (binary basename).
EXEC_OVERRIDE = {
    'supertuxkart': '--uid 1000 /nix/stk-play.sh',
}

# Games that ship NO .desktop file but have a Brook play wrapper. Each is added
# to the launcher only if its probe binary is present in the store.
# (Name, WrapperExec, IconFile, Categories, ProbeBinaryBasename)
EXTRA_ENTRIES = [
    ('GLtron', '/nix/gltron-play.sh', '', 'Game;ArcadeGame;', 'gltron'),
]


def icon_identity(value):
    if 0 < len(value) < 128 and value.isascii() and all(c.isalnum() or c in '._-' for c in value):
        return value
    return ""


def parse_desktop_file(path):
    """Parse a .desktop file and return its launcher fields or None."""
    cp = configparser.ConfigParser(interpolation=None)
    cp.read(path, encoding='utf-8')

    if not cp.has_section('Desktop Entry'):
        return None

    entry = cp['Desktop Entry']

    # Skip entries that are hidden or not applications
    if entry.get('Hidden', 'false').lower() == 'true':
        return None
    if entry.get('NoDisplay', 'false').lower() == 'true':
        return None
    entry_type = entry.get('Type', 'Application')
    if entry_type != 'Application':
        return None

    name = entry.get('Name', '').strip()
    exec_cmd = entry.get('Exec', '').strip()
    icon = entry.get('Icon', '').strip()
    categories = entry.get('Categories', '').strip()
    # An index field cannot contain literal tabs, line breaks or other controls.
    comment = ' '.join(entry.get('Comment', '').split())
    comment = ''.join(ch for ch in comment if ch.isprintable())
    comment = comment.encode('utf-8')[:63].decode('utf-8', errors='ignore')

    if not name or not exec_cmd:
        return None

    # Strip field codes from Exec (%f, %F, %u, %U, etc.)
    exec_parts = []
    for part in shlex.split(exec_cmd):
        if not part.startswith('%'):
            exec_parts.append(part)
    exec_cmd = shlex.join(exec_parts)

    return name, exec_cmd, icon, categories, comment, icon_identity(entry.get("StartupWMClass", "").strip())


def find_icon(store_root, icon_name, preferred_sizes=None, *, profile=None, desktop=None):
    """Find an icon file in hicolor icon themes within the nix store.

    Managed launchers resolve their icon from their active profile or the
    package owning the desktop file. Legacy callers may scan the whole store.
    """
    if not icon_name:
        return None

    # Desktop files may use an absolute guest path instead of a theme name.
    if icon_name.startswith('/nix/store/'):
        candidate = os.path.join(store_root, icon_name.removeprefix('/nix/store/'))
        return candidate if os.path.isfile(candidate) else None
    if profile is not None and icon_name.startswith('/nix/profile/'):
        candidate = profile / icon_name.removeprefix('/nix/profile/')
        return str(candidate) if candidate.is_file() else None
    icon_name = os.path.splitext(icon_name)[0] if icon_name.endswith(('.png','.svg','.xpm')) else icon_name
    if not icon_name or '/' in icon_name or '\\' in icon_name:
        return None

    if preferred_sizes is None:
        preferred_sizes = [24, 32, 48, 22, 16, 64, 128, 256]

    if profile is not None:
        shares = [profile / 'share']
        if desktop is not None:
            store_path = Path(store_root).resolve()
            source = desktop.resolve()
            if source.is_relative_to(store_path):
                package = source.relative_to(store_path).parts[0]
                shares.append(store_path / package / 'share')
        for share in shares:
            candidate = find_hicolor(
                [str(share / 'icons/hicolor')], [str(share / 'pixmaps')],
                icon_name, preferred_sizes)
            if candidate:
                return candidate
        # Some real applications use freedesktop theme names, for example
        # Task Manager's utilities-system-monitor in the selected Breeze theme.
        for theme in sorted((profile / 'share/icons').glob('*')):
            if theme.name == 'hicolor':
                continue
            for directory in sorted(theme.glob('*/*')):
                for extension in ('png', 'svg', 'xpm'):
                    candidate = directory / f'{icon_name}.{extension}'
                    if candidate.is_file():
                        return str(candidate)
        return None

    icon_dirs = sorted(glob.glob(os.path.join(store_root, '*/share/icons/hicolor')))
    pixmap_dirs = glob.glob(os.path.join(store_root, '*/share/pixmaps'))
    return find_hicolor(icon_dirs, pixmap_dirs, icon_name, preferred_sizes)


def find_hicolor(icon_dirs, pixmap_dirs, icon_name, preferred_sizes):
    for size in preferred_sizes:
        size_dir = f"{size}x{size}"
        for icon_dir in icon_dirs:
            for category in ['apps', 'mimetypes', 'actions', 'categories']:
                candidates = [
                    os.path.join(icon_dir, size_dir, category, f"{icon_name}.png"),
                    os.path.join(icon_dir, size_dir, category, f"{icon_name}.svg"),
                ]
                for c in candidates:
                    if os.path.isfile(c):
                        return c

    # Fallback: search pixmaps directories
    for pdir in pixmap_dirs:
        for ext in ['.png', '.svg', '.xpm']:
            candidate = os.path.join(pdir, f"{icon_name}{ext}")
            if os.path.isfile(candidate):
                return candidate

    # Fallback: any size in hicolor
    for icon_dir in icon_dirs:
        for extension in ['png','svg','xpm']:
            matches = sorted(glob.glob(os.path.join(icon_dir, '*/apps', f"{icon_name}.{extension}")))
            if matches:
                return matches[0]

    return None


def convert_icon_to_rgba(icon_path, output_path, size=ICON_SIZE):
    """Convert a raster/SVG icon to raw ARGB pixels at the target size.

    Output format: size*size*4 bytes, each pixel is 0xAARRGGBB (little-endian uint32).
    No header — fixed size is known by the loader.
    """
    try:
        from PIL import Image
    except ImportError:
        print("WARNING: Pillow not installed, skipping icon conversion", file=sys.stderr)
        return False

    try:
        from PIL import ImageOps
        if str(icon_path).lower().endswith('.svg'):
            import cairosvg
            source = io.BytesIO(cairosvg.svg2png(url=str(icon_path),output_width=size*4,output_height=size*4))
        else:
            source = icon_path
        img = Image.open(source).convert("RGBA")
        img = ImageOps.contain(img, (size, size), Image.Resampling.LANCZOS)
        canvas = Image.new('RGBA',(size,size))
        canvas.alpha_composite(img,((size-img.width)//2,(size-img.height)//2))
        img = canvas

        with open(output_path, 'wb') as f:
            pixels = img.load()
            for y in range(size):
                for x in range(size):
                    r, g, b, a = pixels[x, y]
                    # Brook uses ARGB format in the framebuffer (alpha in high byte)
                    pixel = (a << 24) | (r << 16) | (g << 8) | b
                    f.write(struct.pack('<I', pixel))
        return True
    except Exception as e:
        print(f"WARNING: Failed to convert {icon_path}: {e}", file=sys.stderr)
        return False


def main():
    if len(sys.argv) < 3:
        print(f"Usage: {sys.argv[0]} <nix_store_dir> <output_dir>")
        print()
        print("  nix_store_dir: Path containing nix store packages (e.g., mount/store)")
        print("  output_dir:    Output directory for applications.idx and icons/")
        sys.exit(1)

    collect(Path(sys.argv[1]), Path(sys.argv[2]))


def collect(store_dir, output_dir, *, profile=None, hardware=False, profile_only=False):
    if not store_dir.is_dir():
        raise ValueError(f"Store directory not found: {store_dir}")
    nix_dir = store_dir.parent
    profile = profile or nix_dir / 'profile'

    def guest_path(path):
        if path.startswith('/nix/profile/'):
            return profile / path.removeprefix('/nix/profile/')
        if path.startswith('/nix/'):
            return nix_dir / path.removeprefix('/nix/')
        return Path(path)

    os.makedirs(output_dir, exist_ok=True)
    icons_dir = os.path.join(output_dir, 'icons')
    os.makedirs(icons_dir, exist_ok=True)
    # Brook's own vector icons are always available, including on a sparse
    # image with no desktop applications installed.
    root = Path(__file__).resolve().parent.parent
    builtin_icons = sorted((root/'data/icons').glob('*.svg'))
    reserved_icons = {source.stem + '.rgba' for source in builtin_icons}
    for source in builtin_icons:
        # Use the current B mark, matching the boot screen.
        # Keep the existing output name consumed by the native window manager.
        asset = root/'data/branding/brook-mark.png' if source.stem == 'applications' else source
        if not convert_icon_to_rgba(asset,os.path.join(icons_dir,source.stem+'.rgba')):
            raise RuntimeError(f'Cannot convert built-in icon {asset}')

    # Scan for .desktop files
    profile_apps = profile/'share/applications'
    desktop_files = (glob.glob(str(profile_apps/'*.desktop')) if profile_only or profile_apps.is_dir()
                     else glob.glob(os.path.join(store_dir, '*/share/applications/*.desktop')))
    print(f"Found {len(desktop_files)} .desktop files")

    entries = []
    seen_names = set()

    # Files reserves its display name for Brook's default directory handler.
    for df in sorted(desktop_files, key=lambda path: (Path(path).name != "org.gnome.Nautilus.desktop", path)):
        result = parse_desktop_file(df)
        if result is None:
            continue

        name, exec_cmd, icon_name, categories, comment, startup_class = result

        # Managed launchers use case-insensitive title ownership.
        title_key = name.casefold() if profile_only else name
        if title_key in seen_names:
            continue

        # Validate: check that the binary actually exists in the store.
        # The first token of exec_cmd is the binary path or name.
        binary = shlex.split(exec_cmd)[0] if exec_cmd else ""
        binary_found = False

        if binary.startswith('/'):
            # Absolute path — check directly (relative to store root parent)
            # e.g. /nix/store/xxx/bin/vlc -> store_dir/../xxx/bin/vlc
            if guest_path(binary).is_file():
                binary_found = True
        else:
            # Bare command name — search all store packages' bin/ directories
            for sp in glob.glob(os.path.join(store_dir, '*/bin', binary)):
                if os.path.isfile(sp):
                    binary_found = True
                    break

        if not binary_found:
            print(f"  Skip: {name} [{binary}] — binary not found in store")
            continue

        seen_names.add(title_key)

        # Try to find and convert the icon
        icon_file = ""
        if icon_name:
            icon_path = find_icon(store_dir, icon_name, profile=profile if profile_only else None,
                                  desktop=Path(df))
            if icon_path:
                safe_name = ''.join(c for c in icon_name.replace('/', '_').replace(' ', '_') if c.isascii() and (c.isalnum() or c in '-_'))
                rgba_filename = ("org.gnome.nautilus.rgba" if Path(df).stem == "org.gnome.Nautilus"
                                 else f"{safe_name}.rgba")
                if rgba_filename in reserved_icons:
                    rgba_filename = f'pkg-{rgba_filename}'
                rgba_path = os.path.join(icons_dir, rgba_filename)
                if convert_icon_to_rgba(icon_path, rgba_path):
                    icon_file = rgba_filename
                    print(f"  Icon: {icon_name} ({os.path.basename(icon_path)}) -> {rgba_filename}")

        # Brook GL-game wrapper override: keep the upstream binary validation
        # above (the real binary must exist), but launch via the play wrapper.
        override = EXEC_OVERRIDE.get(exec_cmd.split()[0] if exec_cmd else "")
        if override:
            exec_cmd = override

        # Only installed apps with a deployed compatibility wrapper get
        # redirected; the raw executable validation above remains required.
        binary_name = Path(binary).name
        if binary_name in ('chromium', 'firefox', 'codium', 'vscodium', 'vlc'):
            wrapper = 'brook-' + ('codium' if binary_name == 'vscodium' else binary_name)
            candidates = [(nix_dir/'bin'/wrapper, '/nix/bin/'),
                          (profile/'bin'/wrapper, '/nix/profile/bin/')]
            deployed = next((prefix for path, prefix in candidates
                             if path.is_file() and os.access(path, os.X_OK)), None)
            if deployed:
                arguments = shlex.split(exec_cmd)[1:]
                exec_cmd = shlex.join([deployed + wrapper, *arguments])
                if binary_name in ('firefox', 'codium', 'vscodium', 'vlc'):
                    exec_cmd = '--uid 1000 ' + exec_cmd

        if binary in (binary_name, '/nix/profile/bin/' + binary_name):
            hardware_names = ('mousepad', 'brook-settings', 'brook-gallery')
            if binary_name in ('brook-task-manager', 'brook-photos') or (hardware and binary_name in hardware_names):
                wrapper = '/nix/profile/bin/hardware-' + binary_name
                if guest_path(wrapper).is_file():
                    exec_cmd = wrapper

        if binary_name in ('brook-nautilus', 'brook-quake2', 'brook-task-manager', 'brook-photos'):
            exec_cmd = '--uid 1000 ' + exec_cmd

        entries.append((name, exec_cmd, icon_file, categories, Path(df).stem, comment, startup_class, icon_identity(icon_name)))
        print(f"  App: {name} [{exec_cmd}]")

    # Synthetic entries for games with a Brook play wrapper but no .desktop file.
    for name, wrapper_exec, icon_file, categories, probe in (() if profile_only else EXTRA_ENTRIES):
        if name in seen_names:
            continue
        found = any(os.path.isfile(sp)
                    for sp in glob.glob(os.path.join(store_dir, '*/bin', probe)))
        if not found:
            print(f"  Skip extra: {name} [{probe}] — binary not found in store")
            continue
        seen_names.add(name)
        entries.append((name, wrapper_exec, icon_file, categories, probe, "", "", ""))
        print(f"  App (wrapper): {name} [{wrapper_exec}]")

    # Write manifest
    idx_path = os.path.join(output_dir, 'applications.idx')
    with open(idx_path, 'w') as f:
        for name, exec_cmd, icon_file, categories, app_id, comment, startup_class, icon_name in sorted(entries):
            fields = [name, exec_cmd, icon_file, categories, app_id]
            fields.extend([comment, startup_class, icon_name])
            while len(fields) > 5 and not fields[-1]:
                fields.pop()
            f.write('\t'.join(fields) + '\n')

    print(f"\nWrote {len(entries)} entries to {idx_path}")
    print(f"Icons directory: {icons_dir}")


if __name__ == '__main__':
    main()
