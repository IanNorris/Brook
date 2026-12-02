from pathlib import Path
import subprocess
import sys
import tempfile
with tempfile.TemporaryDirectory(prefix='brook-fat-objects-') as temporary:
    for bits,megabytes in ((16,16),(32,64)):
        image=Path(temporary)/('fixture-fat'+str(bits)+'.img')
        with image.open('wb') as output: output.truncate(megabytes*1024*1024)
        subprocess.run(['mkfs.fat','-F',str(bits),str(image)],check=True)
        subprocess.run([sys.argv[1],str(image)],check=True,timeout=30)
        subprocess.run(['fsck.fat','-n',str(image)],check=True,timeout=30)

        for cut, default in ((1, b'old default'), (2, b'new candidate payload')):
            snapshot = Path(f'{image}.cut-{cut}')
            repaired = subprocess.run(['fsck.fat', '-a', str(snapshot)], timeout=30)
            if repaired.returncode not in (0, 1):
                raise RuntimeError(f'FAT{bits} write cut {cut} could not be repaired')
            subprocess.run(['fsck.fat', '-n', str(snapshot)], check=True, timeout=30)
            for name, content in (
                ('BOOTX64.EFI', default),
                ('BACKUP.EFI', b'old default'),
                ('CANDIDAT.EFI', b'new candidate payload'),
            ):
                found = subprocess.check_output(
                    ['mtype', '-i', str(snapshot), f'::/FULL/{name}'], timeout=30
                )
                if found != content:
                    raise RuntimeError(f'FAT{bits} write cut {cut} damaged {name}')
