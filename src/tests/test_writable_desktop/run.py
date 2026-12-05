from pathlib import Path
import subprocess
import sys
import tempfile
with tempfile.TemporaryDirectory(prefix='brook-writable-boot-') as temp:
    image=Path(temp)/'store.img'
    with image.open('xb') as stream:stream.truncate(16*1024*1024)
    subprocess.run(['mke2fs','-q','-t','ext2','-b','4096','-I','128','-m','0',
        '-O','none,filetype,sparse_super,large_file','-U','cf16f1ae-68c5-5fac-89e9-382b8af5cd5c',str(image)],check=True)
    for scenario in ('absent','bad-config','no-marker','bad-marker','occupied','slot','target',
        'lease','header','unclean','dirty-write','dirty-flush','register','bind','mount',
        'mount-cleanup','payload','unmount','home','ready','clean-write','clean-flush',
        'direct-payload','direct-home','direct-ready','direct-target','direct-occupied',
        'direct-missing-index','direct-exec-mode','direct-legacy-profile-mode',
        'direct-managed-ready','direct-managed-current','direct-managed-alias','direct-managed-missing-generation',
        'checked-ready','checked-stale','checked-rw','checked-escaped-home','checked-escaped-file',
        'system-ready','system-no-marker','system-absent','system-unclean'):
        subprocess.run([sys.argv[1],str(image),scenario],check=True,timeout=10)
