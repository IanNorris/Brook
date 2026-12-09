#!/usr/bin/env python3
"""Assemble one unified Dell release variant directory (fixture or production) from built inputs.

The variant holds only public material: PLAN.json, release.pub, release.efi and kit payloads.
Production uses the approved public pin and the unchanged production EFI 3e472c44...;
fixture uses the disposable 9 Dec key and the fixture loader built from the same source.
"""
import argparse
import hashlib
import json
from pathlib import Path
import shutil

TOP = Path(__file__).resolve().parent.parent
WORKTREE = Path("/data/Programming/Codex/Brook/build/dell-unified-9dec")
KERNEL = WORKTREE / "build/dell-unified-kernel/BROOK.elf"
D788_INIT_RC = Path("/data/Programming/Codex/Brook/build/brook-inbox/dell-production-shutdown-drain-d7880da5/INIT.RC")
PROD_EFI = Path("/data/Programming/Codex/Brook/build/brook-inbox/dell-production-loader-signing-3463717/"
                "efi-production-r3/build/BROOKGEN.efi")
PROD_PUB = Path("/data/Programming/Brook/shared/dell/generic-release-key.pub.raw")
PROD_PUB_SHA = "bb2ee4c09953e667ad1581bd7bf9aa7617855c84f8874a17d55c1c9964937795"
PROD_EFI_SHA = "3e472c443b13fb6c3f4b63c72b33b9ffd696e94664964f6facd98afdd6bf1022"
FIXTURE_PUB = TOP / "fixture/fixture-9dec.pub"
FIXTURE_EFI = TOP / "efi/BROOKGEN-fixture-9dec.efi"
SETTINGS = "store/19azwfs7ldc8ihv7089qjdwqfydi9rkj-brook-settings-0.1/bin/brook-settings"
REPLACE = {
    "boot/INIT.RC": D788_INIT_RC,
    "boot/CWSHELL.ELF": TOP / "userspace/CWSHELL.ELF",
    "boot/drivers/XHCI.MOD": TOP / "initrd/modules/xhci.mod",
    SETTINGS: TOP / "userspace/settings-result/bin/brook-settings",
}
ADD = {
    "boot/BRKPAIR.ELF": (TOP / "userspace/BRKPAIR.ELF", "755"),
    "bin/debug": (TOP / "userspace/debug", "755"),
}
INSTALLER_COMMIT = "dc4469ee0b436ebce78fc9de8b3fb1e86a3bb640"


def sha(path):
    return hashlib.sha256(Path(path).read_bytes()).hexdigest()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("variant", choices=("fixture", "production"))
    args = parser.parse_args()
    out = TOP / f"variant-{args.variant}"
    out.mkdir(mode=0o700)
    if args.variant == "production":
        pub, efi = PROD_PUB, PROD_EFI
        if sha(pub) != PROD_PUB_SHA or sha(efi) != PROD_EFI_SHA:
            raise SystemExit("production pin or EFI differs")
    else:
        pub, efi = FIXTURE_PUB, FIXTURE_EFI
        if sha(efi) == PROD_EFI_SHA or pub.read_bytes() in PROD_EFI.read_bytes():
            raise SystemExit("fixture must not reuse production material")
    shutil.copyfile(pub, out / "release.pub")
    shutil.copyfile(efi, out / "release.efi")
    kit = out / "kit"
    (kit / "capsule").mkdir(parents=True)
    shutil.copyfile(KERNEL, kit / "KERNEL.ELF")
    for name in ("INITRD.header", "INITRD.body", "INITRD.signing-message"):
        shutil.copyfile(TOP / "initrd/capsule" / name, kit / "capsule" / name)
    plan = {"variant": args.variant, "installer_commit": INSTALLER_COMMIT,
            "kernel_sha256": sha(KERNEL), "efi_sha256": sha(efi), "public_key_sha256": sha(pub),
            "initrd_raw_sha256": sha(TOP / "initrd/default.img"),
            "capsule_header_sha256": sha(kit / "capsule/INITRD.header"),
            "capsule_body_sha256": sha(kit / "capsule/INITRD.body"),
            "capsule_message_sha256": sha(kit / "capsule/INITRD.signing-message"),
            "replace": [], "add": []}
    for path, source in REPLACE.items():
        target = kit / "files/root" / path
        target.parent.mkdir(parents=True, exist_ok=True)
        shutil.copyfile(source, target)
        plan["replace"].append({"tree": "root", "path": path, "sha256": sha(target),
                                "bytes": target.stat().st_size})
    for path, (source, mode) in ADD.items():
        target = kit / "files/root" / path
        target.parent.mkdir(parents=True, exist_ok=True)
        shutil.copyfile(source, target)
        plan["add"].append({"tree": "root", "path": path, "sha256": sha(target),
                            "bytes": target.stat().st_size, "mode": mode})
    (out / "PLAN.json").write_text(json.dumps(plan, indent=2, sort_keys=True) + "\n")
    print(json.dumps(plan, indent=2, sort_keys=True))


if __name__ == "__main__":
    main()
