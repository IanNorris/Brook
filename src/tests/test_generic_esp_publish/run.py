from pathlib import Path
import subprocess
import sys
import tempfile

with tempfile.TemporaryDirectory(prefix="brook-generic-esp-") as temporary:
    for bits, mib in ((16, 16), (32, 64)):
        image = Path(temporary) / f"fat{bits}.img"
        with image.open("wb") as output:
            output.truncate(mib * 1024**2)
        subprocess.run(["mkfs.fat", "-F", str(bits), str(image)], check=True)
        subprocess.run([sys.argv[1], str(image)], check=True, timeout=60)
