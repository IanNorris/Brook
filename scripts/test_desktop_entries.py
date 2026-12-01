#!/usr/bin/env python3
"""Check launcher discovery against an isolated miniature installed store."""
import contextlib
import io
from pathlib import Path
import struct
import tempfile
import unittest
from unittest.mock import patch
import collect_desktop_entries as collect

class DesktopEntriesTest(unittest.TestCase):
    def test_installed_apps_svg_absolute_icons_and_alpha(self):
        with tempfile.TemporaryDirectory() as temp:
            root=Path(temp); store=root/'store'; package=store/'example'; output=root/'applications'
            (package/'bin').mkdir(parents=True)
            (package/'bin/example').write_text('#!/bin/sh\n');(package/'bin/example').chmod(0o755)
            apps=package/'share/applications';apps.mkdir(parents=True)
            icons=package/'share/icons/hicolor/scalable/apps';icons.mkdir(parents=True)
            svg=icons/'example.svg'
            svg.write_text('<svg xmlns="http://www.w3.org/2000/svg" width="48" height="24"><rect x="8" y="4" width="32" height="16" fill="red"/></svg>')
            (apps/'org.example.App.desktop').write_text('[Desktop Entry]\nName=Example\nExec=example %F\nComment=Open\tand print files\nIcon=example\nType=Application\n')
            (apps/'missing.desktop').write_text('[Desktop Entry]\nName=Missing\nExec=missing\n')
            (apps/'hidden.desktop').write_text('[Desktop Entry]\nName=Hidden\nExec=example\nNoDisplay=true\n')
            (apps/'cached.desktop').write_text('[Desktop Entry]\nName=Cached but removed\nExec=example\n')
            active=root/'profile/share/applications';active.mkdir(parents=True)
            (active/'org.example.App.desktop').symlink_to(apps/'org.example.App.desktop')
            (active/'missing.desktop').symlink_to(apps/'missing.desktop')
            (active/'hidden.desktop').symlink_to(apps/'hidden.desktop')
            self.assertEqual(collect.find_icon(str(store),'/nix/store/example/share/icons/hicolor/scalable/apps/example.svg'),str(svg))
            with patch('sys.argv',['collect',str(store),str(output)]),contextlib.redirect_stdout(io.StringIO()):collect.main()
            manifest=(output/'applications.idx').read_text().splitlines()
            self.assertEqual(manifest,['Example\texample\texample.rgba\t\torg.example.App\tOpen and print files\t\texample'])
            pixels=(output/'icons/example.rgba').read_bytes()
            self.assertEqual(len(pixels),24*24*4)
            self.assertEqual(struct.unpack_from('<I',pixels,0)[0],0)
            self.assertEqual(struct.unpack_from('<I',pixels,(12*24+12)*4)[0],0xffff0000)
            for builtin in ('applications','application','terminal'):
                self.assertEqual((output/'icons'/f'{builtin}.rgba').stat().st_size,2304)
            mark = struct.unpack('<576I', (output/'icons/applications.rgba').read_bytes())
            # An opaque boot tile or a padded export fails these checks: the
            # launcher needs clear corners and a mark filling the icon height.
            for corner in (0, 23, 23*24, 24*24-1):
                self.assertEqual(mark[corner] >> 24, 0)
            self.assertTrue(any(pixel >> 24 > 128 for pixel in mark[:24]))
            self.assertTrue(any(pixel >> 24 > 128 for pixel in mark[-24:]))

    def test_selected_profile_prefers_its_hicolor_and_preserves_builtin(self):
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            store = root / 'store'
            profile = root / 'profile'
            (profile / 'share/applications').mkdir(parents=True)
            (store / 'selected/bin').mkdir(parents=True)
            (store / 'selected/bin/example').touch()
            (profile / 'share/applications/example.desktop').write_text(
                '[Desktop Entry]\nName=Example\nExec=example\nIcon=application\n')
            for directory, color in [(store / 'old', 'red'), (profile, 'blue')]:
                icon = directory / 'share/icons/hicolor/24x24/apps/application.svg'
                icon.parent.mkdir(parents=True)
                icon.write_text(
                    '<svg xmlns="http://www.w3.org/2000/svg" width="24" height="24">'
                    f'<rect width="24" height="24" fill="{color}"/></svg>')
            output = root / 'applications'
            with contextlib.redirect_stdout(io.StringIO()):
                collect.collect(store, output, profile_only=True)
            self.assertEqual((output / 'applications.idx').read_text().split('\t')[2],
                             'pkg-application.rgba')
            raw = (output / 'icons/pkg-application.rgba').read_bytes()
            self.assertEqual(struct.unpack_from('<I', raw, (12 * 24 + 12) * 4)[0], 0xff0000ff)
            self.assertNotEqual((output / 'icons/application.rgba').read_bytes(), raw)

    def test_claude_exports_icon_and_window_identities(self):
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            profile = root / "profile"
            store = root / "store"
            store.mkdir()
            (profile / "bin").mkdir(parents=True)
            (profile / "bin/brook-claude-desktop").touch()
            entries = profile / "share/applications"
            entries.mkdir(parents=True)
            (entries / "brook-hardware-claude-desktop.desktop").write_text(
                "[Desktop Entry]\nName=Claude\nExec=/nix/profile/bin/brook-claude-desktop %U\n"
                "Icon=claude-desktop\nStartupWMClass=com.anthropic.Claude\n")
            art = profile / "share/icons/hicolor/scalable/apps/claude-desktop.svg"
            art.parent.mkdir(parents=True)
            art.write_text('<svg xmlns="http://www.w3.org/2000/svg" width="24" height="24">'
                           '<rect width="24" height="24" fill="orange"/></svg>')
            output = root / "applications"
            with contextlib.redirect_stdout(io.StringIO()):
                collect.collect(store, output, profile=profile, profile_only=True)
            row = (output / "applications.idx").read_text().rstrip("\n").split("\t")
            self.assertEqual(row[4:], ["brook-hardware-claude-desktop", "", "com.anthropic.Claude", "claude-desktop"])
            self.assertEqual(row[2], "claude-desktop.rgba")
            self.assertEqual((output / "icons" / row[2]).stat().st_size, 2304)

    def test_browser_wrapper_requires_installed_binary_and_deployed_wrapper(self):
        with tempfile.TemporaryDirectory() as temp:
            root=Path(temp);store=root/'store';package=store/'browser'
            (package/'bin').mkdir(parents=True)
            (package/'bin/chromium').write_text('#!/bin/sh\n')
            apps=root/'profile/share/applications';apps.mkdir(parents=True)
            (apps/'chromium.desktop').write_text('[Desktop Entry]\nName=Chromium\nExec=chromium --incognito %U\n')
            output=root/'applications'
            def collect_manifest():
                with patch('sys.argv',['collect',str(store),str(output)]),contextlib.redirect_stdout(io.StringIO()):collect.main()
                return (output/'applications.idx').read_text()
            self.assertIn('Chromium\tchromium --incognito\t',collect_manifest())
            (root/'bin').mkdir();(root/'bin/brook-chromium').write_text('#!/bin/sh\n')
            (root/'bin/brook-chromium').chmod(0o755)
            self.assertIn('Chromium\t/nix/bin/brook-chromium --incognito\t',collect_manifest())
            # Codium also requires the real installed package and a wrapper;
            # preserve upstream file arguments rather than invent a shortcut.
            (package/'bin/codium').write_text('#!/bin/sh\n')
            (apps/'codium.desktop').write_text('[Desktop Entry]\nName=VSCodium\nExec=codium --reuse-window %F\n')
            self.assertIn('VSCodium\tcodium --reuse-window\t',collect_manifest())
            (root/'bin/brook-codium').write_text('#!/bin/sh\n')
            (root/'bin/brook-codium').chmod(0o755)
            self.assertIn('VSCodium\t--uid 1000 /nix/bin/brook-codium --reuse-window\t',collect_manifest())
            (package/'bin/vlc').write_text('#!/bin/sh\n')
            (apps/'vlc.desktop').write_text('[Desktop Entry]\nName=VLC\nExec=vlc --started-from-file %U\n')
            self.assertIn('VLC\tvlc --started-from-file\t',collect_manifest())
            (root/'bin/brook-vlc').write_text('#!/bin/sh\n')
            self.assertIn('VLC\tvlc --started-from-file\t',collect_manifest())
            (root/'bin/brook-vlc').chmod(0o755)
            self.assertIn('VLC\t--uid 1000 /nix/bin/brook-vlc --started-from-file\t',collect_manifest())
            (apps/'vlc.desktop').write_text('[Desktop Entry]\nName=VLC\nExec="/nix/store/browser/bin/vlc" --started-from-file %U\n')
            self.assertIn('VLC\t--uid 1000 /nix/bin/brook-vlc --started-from-file\t',collect_manifest())
            (root/'bin/brook-vlc').unlink()
            profile_bin=root/'profile/bin';profile_bin.mkdir()
            (profile_bin/'brook-vlc').write_text('#!/bin/sh\n')
            (profile_bin/'brook-vlc').chmod(0o755)
            self.assertIn('VLC\t--uid 1000 /nix/profile/bin/brook-vlc --started-from-file\t',collect_manifest())
            (package/'bin/vlc').unlink()
            (package/'bin/codium').unlink()
            (package/'bin/chromium').unlink()
            self.assertEqual(collect_manifest(),'')

    def test_task_manager_manifest_keeps_desktop_identity(self):
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            store = root / 'store'
            (store / 'task-manager/bin').mkdir(parents=True)
            profile = root / 'profile'
            (profile / 'bin').mkdir(parents=True)
            (profile / 'share/applications').mkdir(parents=True)
            for name in ('brook-task-manager', 'hardware-brook-task-manager'):
                command = profile / 'bin' / name
                command.write_text('#!/bin/sh\n')
                command.chmod(0o755)
            (store / 'task-manager/bin/brook-task-manager').symlink_to(profile / 'bin/brook-task-manager')
            desktop = 'org.brook.TaskManager.desktop'
            package = Path(__file__).resolve().parents[1] / 'tools/brook-task-manager-pkg'
            (profile / 'share/applications' / desktop).symlink_to(package / desktop)
            output = root / 'applications'
            for hardware in (False, True):
                with self.subTest(hardware=hardware), contextlib.redirect_stdout(io.StringIO()):
                    collect.collect(store, output, hardware=hardware, profile_only=True)
                    fields = (output / 'applications.idx').read_text().strip().split('\t')
                    self.assertEqual(fields[:2], [
                        'Task Manager', '--uid 1000 /nix/profile/bin/hardware-brook-task-manager',
                    ])
                    self.assertEqual(fields[4], 'org.brook.TaskManager')


if __name__=='__main__':unittest.main()
