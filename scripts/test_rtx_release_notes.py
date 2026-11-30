import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path

from build_rtx_smoke_files import (
    ETC_ALLOWED,
    RELEASE_NOTES_LIMIT,
    RELEASE_NOTES_PATH,
    etc_listing,
    fat_write,
    parse_args,
    read_release_notes,
)


class ReleaseNotes(unittest.TestCase):
    def test_optional_cli_file(self):
        base = ['--output', 'files', '--build-root', 'build',
                '--operators', 'operators.pub', '--update-signer', 'signer.pub']
        self.assertIsNone(read_release_notes(parse_args(base).release_notes))
        self.assertEqual(parse_args(base + ['--release-notes', 'notes.md']).release_notes, Path('notes.md'))

    def test_limit_invalid_utf8_and_controls(self):
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / 'notes'
            path.write_bytes(b'A' * RELEASE_NOTES_LIMIT)
            self.assertEqual(len(read_release_notes(path)), RELEASE_NOTES_LIMIT)
            for payload in [b'A' * (RELEASE_NOTES_LIMIT + 1), b'\xff', b'x\0', b'\n\t']:
                with self.subTest(payload=payload[:8]):
                    path.write_bytes(payload)
                    with self.assertRaises(SystemExit):
                        read_release_notes(path)

    @unittest.skipUnless(all(shutil.which(name) for name in ('mkfs.fat', 'mcopy', 'mmd', 'mtype', 'mdir')),
                         'mtools and mkfs.fat are needed for the initrd round-trip')
    def test_manifest_text_round_trips_in_initrd(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            path = root / 'notes.md'
            path.write_bytes(b'# Desktop trial\r\n\r\n- Glass enabled\r\n-\tDual outputs\r\n- Keep the prior set')
            notes = read_release_notes(path)
            self.assertEqual(notes, '# Desktop trial\n\n- Glass enabled\n- Dual outputs\n- Keep the prior set')
            image = root / 'INITRD.IMG'
            with image.open('wb') as file:
                file.truncate(4 << 20)
            subprocess.run(['mkfs.fat', str(image)], check=True, stdout=subprocess.DEVNULL)
            subprocess.run(['mmd', '-i', str(image), '::/ETC'], check=True)
            fat_write(image, RELEASE_NOTES_PATH, notes.encode('utf-8'))
            self.assertEqual(subprocess.check_output(['mtype', '-i', str(image), '::/' + RELEASE_NOTES_PATH]),
                             notes.encode('utf-8'))
            self.assertIn('brook-release-notes', set(etc_listing(image)) & ETC_ALLOWED)


if __name__ == '__main__':
    unittest.main()
