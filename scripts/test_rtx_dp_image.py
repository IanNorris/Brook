import contextlib
import io
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest

from build_rtx_smoke_files import ETC_ALLOWED, etc_listing, parse_args, write_dp_markers


class DisplayPortImage(unittest.TestCase):
    base = ['--output', 'files', '--build-root', 'build', '--operators', 'operators.pub',
            '--update-signer', 'signer.pub']
    desktop = ['--session', 'desktop', '--nv-display', '--nv-gsp']
    cold = ['--nv-dp-cold-start']

    def test_explicit_opt_in(self):
        self.assertFalse(parse_args(self.base).nv_dp_cold_start)
        self.assertFalse(parse_args(self.base + self.desktop + ['--nv-dp-reconnect']).nv_dp_cold_start)
        args = parse_args(self.base + self.desktop + self.cold)
        self.assertTrue(args.nv_dp_cold_start)
        self.assertFalse(args.nv_dp_reconnect or args.nv_dp_link_watch)

    def test_incompatible_images(self):
        missing = [['--nv-display', '--nv-gsp'], ['--session', 'desktop', '--nv-display'],
                   ['--session', 'desktop', '--nv-gsp']]
        conflicts = ['--nv-disp-rm', '--nv-gsp-no-autostart', '--nv-gsp-headless-p4', '--nv-gsp-no-ce-present']
        for flags in missing + [self.desktop + [flag] for flag in conflicts]:
            with self.subTest(flags=flags), contextlib.redirect_stderr(io.StringIO()) as error:
                with self.assertRaises(SystemExit):
                    parse_args(self.base + flags + self.cold)
                self.assertIn('error: --nv-dp-cold-start requires', error.getvalue())

    @unittest.skipUnless(all(shutil.which(name) for name in ('mkfs.fat', 'mcopy', 'mmd', 'mtype', 'mdir')),
                         'mtools and mkfs.fat are needed for the initrd round-trip')
    def test_initrd_opt_in(self):
        with tempfile.TemporaryDirectory() as directory:
            image = Path(directory) / 'INITRD.IMG'
            with image.open('wb') as file:
                file.truncate(4 << 20)
            subprocess.run(['mkfs.fat', image], check=True, stdout=subprocess.DEVNULL)
            subprocess.run(['mmd', '-i', image, '::/ETC'], check=True)
            write_dp_markers(parse_args(self.base + self.desktop + ['--nv-dp-reconnect']), image)
            warm = {'nv-dp-link-watch', 'nv-dp-reconnect'}
            self.assertEqual(set(etc_listing(image)), warm)
            write_dp_markers(parse_args(self.base + self.desktop + self.cold), image)
            self.assertEqual(set(etc_listing(image)), warm | {'nv-dp-cold-start'})
            self.assertIn('nv-dp-cold-start', ETC_ALLOWED)
            self.assertEqual(subprocess.check_output(['mtype', '-i', image, '::/ETC/nv-dp-cold-start']), b'1\n')


if __name__ == '__main__':
    unittest.main()
