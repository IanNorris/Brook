#!/usr/bin/env python3
"""Parameterised RTX unified set build: components, ABI, assembly and readback.

Generalises the frozen 6 Dec proof scripts (build/rtx-unified-6dec/build/proof:
run-unified-components.sh, apply-approved-rtx-transition.sh,
finish-unified-components.sh, check-rtx-component-abi.sh,
assemble-unified-transition.py, readback-unified-transition.py) and the
renderer build from rtx-inert-dual-dp-fixture-6dec/build/proof/build-matched-fixture.sh.
Nothing here hard-codes the source head: the build pins whatever clean HEAD it
runs on and every later phase refuses a different HEAD or configuration.

Phases (run in order; `all` runs every phase):
  components  kernel + modules, VKRENDER.ELF, CWSHELL.ELF, brook-settings (+ its tests)
  abi         compile the shell registration probe with the kernel's and the
              shell's exact compiler invocations; record wire/snapshot/rows
  assemble    fresh-FAT INITRD from the archived template + rebuilt members,
              SET.BIN, manifest.json, receiver-manifest.bin, signing-input.bin,
              ASSEMBLY-READBACK.json, BUILD-CONFIG.json, SHA256SUMS
  readback    independent readback of the set (checksums, envelope, FAT,
              members, policy digest, USB-system record, kernel size)
  gates       CMake negative gates (runtime without digest, fixture with digest,
              runtime without v3) and the focused pairing host tests

Variants are selected by flags. The defaults give the pre-pairing QEMU
candidate: pairing runtime OFF, empty compiled operator policy, keyless INITRD.

PAIRING INTEGRATION POINTS (owned by the pairing work packages, default off):
  --pairing-worker FILE      static BRKPAIR.ELF built by
                             scripts/build_debug_pairing_worker.py. Turns on
                             BROOK_RTX_PAIRING_RUNTIME, passes its SHA-256 as
                             BROOK_RTX_PAIRING_WORKER_SHA256 and installs it at
                             /boot/BRKPAIR.ELF in the INITRD.
  --pairing-receiver         rebuild HWRTXUP/HWBULK/HWBULKZ for live suite-2
                             enrollment in a keyless pairing build.
  --prepaired-trial          preserve approved 5f4f4429 suite-1 helpers and
                             use distinct suite-2 helper names on this RTX trial.
  --kernel-option NAME=VALUE extra -D for pairing kernel options, e.g.
                             BROOK_RTX_PAIRING_QEMU_PANEL=ON (QEMU only). Each
                             NAME must already be declared in src/kernel/CMakeLists.txt.
  --bootstrap-allowlist      one-set exception d03c4f17: compile and ship the
                             confirmed bcfaa4fe public operator policy (same as
                             --policy bcfaa4fe-public).
  --bootstrap-remote NAME    one-off remote bootstrap db9b223c: the CMake option
                             NAME (declared by the pairing branch) is set ON.
"""
import argparse
from copy import deepcopy
import fcntl
from hashlib import sha256
from io import BytesIO
import json
import os
from pathlib import Path
import re
import shlex
import shutil
import struct
import subprocess as sp
import sys
import tempfile
import zlib

PINNED_PYTHON = "/nix/store/g19swvgw86vv3i7irrqgxxxmg8d21i5x-python3-3.13.12-env/bin/python3"
if os.path.realpath(sys.executable) != os.path.realpath(PINNED_PYTHON) and os.path.exists(PINNED_PYTHON):
    os.execv(PINNED_PYTHON, [PINNED_PYTHON, *sys.argv])  # pyelftools + PIL live in the pinned env
ROOT = Path(__file__).resolve().parents[2]
WORKSPACE = ROOT.parent
sys.path[:0] = [str(ROOT / "scripts"), str(ROOT / "tools")]

# --- Pinned inputs (realised store paths, checked at start) -----------------
CLANG = "/nix/store/gjr7w8v2gqr7xx2h3h9782qhfmc4n44a-clang-18.1.8/bin"
LLD = "/nix/store/4cxwfdassdmaq3v4jrd7704mvclaamjb-lld-18.1.8/bin"
PYENV = "/nix/store/g19swvgw86vv3i7irrqgxxxmg8d21i5x-python3-3.13.12-env/bin"
CLANG_RESOURCE = "/nix/store/2c5sf1kmfpnavh5glrxkzbszsfr3jcdx-clang-18.1.8-lib/lib/clang/18"
DESKTOP_FONT = "/nix/store/6kc9n2dxvnd9dsqb4ymsi6hhcj0r5fmy-dejavu-fonts-2.37/share/fonts/truetype/DejaVuSans.ttf"
MONO_FONT = "/nix/store/yk54s5wvkxwlzcsj16w8sgsf8x62s9p6-hack-font-3.003/share/fonts/truetype/Hack-Regular.ttf"
FIXTURE_PYTHON = "/nix/store/cblv7683lxvbqx60kripqlri7j3v2xnx-python3-3.13.18-env/bin/python3"
FONT_PYTHON = PYENV + "/python3"
MUSL = "/nix/store/i776s8q2ccmg2nph1jcvv687nnp91zfr-x86_64-unknown-linux-musl-gcc-wrapper-15.2.0/bin"
DBUS_PC = "/nix/store/ljl1z3pyygqrkq7y0npv375gkzg581lh-dbus-static-x86_64-unknown-linux-musl-1.16.2-dev/lib/pkgconfig"
PNG = "/nix/store/h8ckkpysy551qnc5cdb405d3310kkjiw-libpng-apng-static-x86_64-unknown-linux-musl-1.6.56"
PNG_DEV = "/nix/store/3r3c8k2k6kl7sk1xzj8h9kf07dswk0z4-libpng-apng-static-x86_64-unknown-linux-musl-1.6.56-dev"
ZLIB = "/nix/store/dpllsnaxkx7q232hqz3gxfgarzfbcskb-zlib-static-x86_64-unknown-linux-musl-1.3.2"
ZLIB_DEV = "/nix/store/dlyspzsw1rx595gbiiqn9xy2llql42jf-zlib-static-x86_64-unknown-linux-musl-1.3.2-dev"
DBUS = "/nix/store/g6a7agib4hbnvqcny05fk8dfjplw8nkb-dbus-1.16.2"
GCC = "/nix/store/qd70v8g0561vm8m33kmnp79z00cgyi5n-gcc-wrapper-15.2.0/bin/gcc"
GLIBC = "/nix/store/fjkx1l5cnskzrqacf08z7i8z17256w0j-glibc-2.42-61/lib"
VULKAN = "/nix/store/zs7y2aadk71bawprdcn000az9y05s8nf-vulkan-loader-1.4.341.0/lib"
VK_HEADERS = "/nix/store/qdyra8ii6kpvwx8cqvg7fradkydxjmyd-vulkan-headers-1.4.341.0/include"
GLSLANG = "/nix/store/71dwbrlqk40vzmbd1nsgi0zaxym6s565-glslang-16.2.0-bin/bin/glslangValidator"
SPIRV_VAL = "/nix/store/cbb94d21y9grhg27j6akbi3ikjqr5iab-spirv-tools-1.4.341.0/bin/spirv-val"
PATCHELF = "/nix/store/66lksljlljdd5ppgvfk8g89y8xgqcxd7-patchelf-0.15.2/bin/patchelf"
SETTINGS_DONOR = "/nix/store/dgbr6c4x2y68l35qyd2y2rk8i6d7cp1d-brook-settings-0.1/bin/brook-settings"
SETTINGS_FLAGS_LOG = WORKSPACE / "rtx-snow-appearance/build/weather-host/check.log"
HOST_CLANG = "/nix/store/nhhpg2x93zqadsvj327pj9qrcgzdzm1d-clang-wrapper-18.1.8/bin"
PAIRING_PROVIDER = WORKSPACE / "dell-debug-pairing/build/proof/provider"
SUBMODULE_DONOR = WORKSPACE / "rtx-snow-integrated"

# Template archive: the 6 Dec unified transition set (4e6d3452), itself checked
# against the confirmed bcfaa4fe set. Its INITRD carries the real RTX SSD's
# existing /etc/usb-system record (identical to bcfaa4fe and d17234c0).
ARCHIVE = WORKSPACE / "rtx-unified-6dec/build/sets/files-4e6d3452-rtx-unified-transition-unsigned"
ARCHIVE_MANIFEST_SHA = "195b434ac7948edb9a62b217cda3f2fe2f3d637eb0f8474a2de25adddc549ad8"
ARCHIVE_SUMS_SHA = "69bb97c66d2a29c674f5aa4e2ed7ae232232d542eb40cf6fc66cbf0b4806e9c8"
CONFIRMED = WORKSPACE / "brook-rtx-fault-release-5dec/build/sets/files-bcfaa4fe-rtx-fault-irq-unsigned"
CONFIRMED_HEAD = "bcfaa4fea0c209a15e7dbd2afd06dbe56fd280d3"
RECEIPT = Path("/data/Programming/Brook/rtx-smoke/updates/files-bcfaa4fe-push/receipt.json")
RECEIPT_SHA = "3638bebaf8c064b900ec51ebf12e7153bd97ddc7f61af6fcc192c5526cc39c39"
PUBLIC_POLICY_SHA = "14bc01487da41a7ecc68bd0b0ad2c6f76e3c876f221b352f710a02e8f50c0be9"
PREPAIRED_ROOT = Path("/data/Programming/Brook/rtx-smoke/unified-9dec")
PREPAIRED_REFERENCE = PREPAIRED_ROOT / "files-5f4f4429-rtx-unified-transition-unsigned"
PREPAIRED_HEAD = "5f4f4429e1367aae913af925c2d6aa6578728411"
PREPAIRED_RECEIPT = PREPAIRED_ROOT / "push-5f4f4429/receipt.json"
PREPAIRED_RECEIPT_SHA = "7836edf215b947ec7b933e361e915570386e961b6f41ee977f3216a8032cf476"
PREVIOUS_ABI = (31, 445768, 50)
DEFAULT_OUT = Path("/data/Programming/Brook/rtx-smoke/unified-9dec")
TRIAL_DRI3_MEMBER = "::/ETC/rtx-trial-xwayland-dri3"
TRIAL2C_MEMBER = "::/ETC/rtx-trial2c-bg3-defaults"
TRIAL2D_ARMS = {
    "scheduler": ("trial2d-a", b"a\n"),
    "glass": ("trial2d-b", b"b\n"),
    "drm": ("trial2d-c", b"c\n"),
}
MATCHED_OCCLUSION_SHA = {
    "brook-desktop-renderer": "9367a956d7923be0beb7a3296f0a39b1959fecf1a2ffc6ceb80a10a7a73aad4a",
    "waylandd": "3088b656582bbcc3260eb737c5cb2546d1ca4d7253ac322fa0250aa60f37fba7",
    "brook-xwm": "0fe472510afd8b982295a25044e36f9d918cf4fc72dca80428df27ac3b79f852",
}
TRIAL2C_WORKER_SHA = "eb8906e2c320197fcb3dcb55f2e3d0df38ab146bdd955244b120528d57ec3fd8"
JOBS = "6"   # MEMORY LIMIT (agent brief, 9 Dec): ninja -j6
KERNEL_CAP = 8 * 1024 * 1024          # reported; enforced only with --enforce-8mib
KERNEL_HARD_CAP = 16 * 1024 * 1024    # loader limit used by the 6 Dec assembler

BASE_KERNEL_OPTIONS = {
    "BROOK_NV_GSP": "ON", "BROOK_NV_DISPLAY": "ON", "BROOK_BRIDGE_V3": "ON",
    "BROOK_IA32_ENTRY": "ON", "BROOK_HIGHRES_TRANSIENT": "ON",
    "BROOK_REGISTER_TEST_HOOKS": "OFF", "BROOK_QEMU_LEGACY_OUTBOUND_DEBUG": "OFF",
    # This line never ships the inert display fixture (and so never the 1234-1238
    # bind denial it compiles in). The fixture source stays in the tree.
    "BROOK_RTX_PAIRING_INERT_FIXTURE": "OFF",
}
# Bridge members removed from a keyless (empty-policy) INITRD, as in the
# 6 Dec inert fixture assembly.
KEYLESS_BLOCKED = {"BRKPAIR.ELF", "HWRTXUP.ELF", "HWBULK.ELF", "HWBULKZ.ELF", "HWSTATUS.ELF",
                   "USBSTAGE.PYZ", "USBSTAGE.RC", "BRIDGE-V3-OPERATORS", "RTX-UPDATE-SIGNER",
                   "BOOT-STICK-UPDATE", "HARDWARE-FRAMEZ-HEAD", "RTX-INERT-FIXTURE", "PAIRED-HARDWARE-HELPERS",
                   "HWRTXUP2.ELF", "HWBULK2.ELF", "HWBULKZ2.ELF", "PAIRED-HELPER-COEXISTENCE"}
PAIRED_HELPERS = {"BOOT/HWRTXUP.ELF", "BOOT/HWBULK.ELF", "BOOT/HWBULKZ.ELF"}
PAIRED_SUFFIX_HELPERS = {name.removesuffix(".ELF") + "2.ELF" for name in PAIRED_HELPERS}
PAIRED_MARKERS = {"ETC/RTX-UPDATE-SIGNER", "ETC/BOOT-STICK-UPDATE",
                  "ETC/HARDWARE-FRAMEZ-HEAD", "ETC/PAIRED-HARDWARE-HELPERS"}
HWSTATUS_LINE = b"run --service --once --console /boot/HWSTATUS.ELF\n"
SHADERS = [  # (args, source, output) from build-matched-fixture.sh
    ([], "composite.comp", "composite.spv"),
    (["-DBROOK_EXTERNAL_SOURCE=1"], "composite.comp", "composite_external.spv"),
    (["-DBROOK_MULTI_SOURCE=1"], "composite.comp", "composite_multi.spv"),
    (["-DBROOK_MULTI_SOURCE=1", "-DBROOK_EXTERNAL_OUTPUT=1"], "composite.comp", "composite_output.spv"),
    ([], "graphics_layers.frag", "graphics_layers.spv"),
    ([], "graphics_scene.frag", "graphics_scene.spv"),
    ([], "graphics_pass.vert", "graphics_pass_vertex.spv"),
    ([], "quad.vert", "quad_vertex.spv"),
    ([], "quad.frag", "quad_fragment.spv"),
    (["-DBROOK_QUAD_BLUR=1"], "quad.frag", "quad_blur.spv"),
    (["-DBROOK_BACKDROP_CAPTURE=1"], "quad_backdrop.frag", "quad_backdrop_capture.spv"),
    ([], "quad_backdrop.frag", "quad_backdrop_filter.spv"),
]
SET_EXTRAS = ("receiver-manifest.bin", "signing-input.bin", "ASSEMBLY-READBACK.json", "BUILD-CONFIG.json")


def log(*args):
    print("[rtx-unified]", *args, flush=True)


def run(argv, **kw):
    kw.setdefault("check", True)
    return sp.run([str(a) for a in argv], **kw)


def out(argv, **kw):
    return sp.check_output([str(a) for a in argv], text=True, **kw)


def sha(path):
    return sha256(Path(path).read_bytes()).hexdigest()


def git(*args):
    return out(["git", "-C", ROOT, *args], stderr=sp.DEVNULL).strip()


def env():
    e = dict(os.environ)
    for name in ("WAYLAND_DISPLAY", "DISPLAY"):
        e.pop(name, None)
    e["PATH"] = ":".join([CLANG, LLD, PYENV, e.get("PATH", "")])
    e.update(BROOK_CLANG_RESOURCE_DIR=CLANG_RESOURCE, BROOK_DESKTOP_FONT_TTF=DESKTOP_FONT,
             HACK_FONT_TTF=MONO_FONT, BROOK_FIXTURE_PYTHON=FIXTURE_PYTHON,
             MUSL_CC=MUSL + "/x86_64-unknown-linux-musl-gcc")
    return e


class BuildLock:
    def __enter__(self):
        self.fd = open("/tmp/brook-build.lock", "w")
        log("waiting for /tmp/brook-build.lock")
        fcntl.flock(self.fd, fcntl.LOCK_EX)
        available = int(next(l.split()[1] for l in open("/proc/meminfo") if l.startswith("MemAvailable:")))
        if available < 8 * 1024 * 1024:
            raise SystemExit(f"MemAvailable {available} KiB < 8 GiB")
        log(f"build lock held, MemAvailable={available} KiB, jobs={JOBS}")
        return self

    def __exit__(self, *exc):
        fcntl.flock(self.fd, fcntl.LOCK_UN)
        self.fd.close()


# --- Configuration ---------------------------------------------------------

def config_from_args(args):
    policy = "bcfaa4fe-public" if args.bootstrap_allowlist else args.policy
    if args.prepaired_trial:
        if policy != "empty" or not args.pairing_receiver or args.qemu_panel or args.bootstrap_remote:
            raise SystemExit("--prepaired-trial needs --pairing-receiver and no other bootstrap/fixture policy")
        policy = "5f4f4429-public"
    if args.trial2_xwayland_dri3_default and (not args.prepaired_trial or args.label != "trial2"):
        raise SystemExit("--trial2-xwayland-dri3-default requires --prepaired-trial --label trial2")
    trial2c = args.trial2c_bg3_defaults
    if trial2c != (args.label == "trial2c"):
        raise SystemExit("--trial2c-bg3-defaults and --label trial2c must be used together")
    attended_four = args.trial2c_attended_four
    if attended_four and not trial2c:
        raise SystemExit("--trial2c-attended-four requires the Trial 2c recipe")
    if args.matched_occlusion_bin and not attended_four:
        raise SystemExit("--matched-occlusion-bin requires the attended four-feature recipe")
    occlusion = str(args.matched_occlusion_bin.resolve(strict=True)) if args.matched_occlusion_bin else None
    if occlusion:
        for name, expected in MATCHED_OCCLUSION_SHA.items():
            if sha(Path(occlusion) / name) != expected:
                raise SystemExit(f"matched occlusion digest differs: {name}")
    revert_options = getattr(args, "trial2d_revert", ())
    if len(revert_options) > 1:
        raise SystemExit("Trial 2d accepts exactly one reverted group")
    trial2d = revert_options[0] if revert_options else ""
    trial2d_label = TRIAL2D_ARMS[trial2d][0] if trial2d else None
    reserved_labels = {label for label, _ in TRIAL2D_ARMS.values()}
    if (trial2d and args.label != trial2d_label) or (not trial2d and args.label in reserved_labels):
        raise SystemExit("Use --trial2d-revert scheduler, glass or drm with its label trial2d-a, trial2d-b or trial2d-c")
    if (trial2c or trial2d) and (not args.prepaired_trial or not args.pairing_worker or args.pairing_build or
                                args.kernel_option or args.input_trace or args.trial2_xwayland_dri3_default):
        raise SystemExit("The BG3 trials require the original prepaired Trial 2 worker and no other trial options")
    extra = {}
    for item in args.kernel_option:
        name, _, value = item.partition("=")
        if not re.fullmatch(r"BROOK_[A-Z0-9_]+", name) or value not in ("ON", "OFF"):
            raise SystemExit(f"--kernel-option wants BROOK_NAME=ON|OFF, got {item!r}")
        extra[name] = value
    if args.bootstrap_remote:
        extra[args.bootstrap_remote] = "ON"
    if args.qemu_panel:
        extra["BROOK_RTX_PAIRING_QEMU_PANEL"] = "ON"
    if args.pairing_build and args.pairing_worker:
        raise SystemExit("use --pairing-build or --pairing-worker, not both")
    if args.pairing_receiver and (policy == "bcfaa4fe-public" or not (args.pairing_build or args.pairing_worker)):
        raise SystemExit("paired helpers require a pairing runtime and either keyless or --prepaired-trial")
    worker = str(Path(args.pairing_worker).resolve(strict=True)) if args.pairing_worker else None
    if (trial2c or trial2d) and sha(worker) != TRIAL2C_WORKER_SHA:
        raise SystemExit("The BG3 trials require the exact Trial 2 worker SHA-256")
    variant = args.variant or "-".join(filter(None, [
        "pairing" if (worker or args.pairing_build) else "prepairing",
        {"5f4f4429-public": "prepaired", "bcfaa4fe-public": "allowlist", "empty": "keyless"}[policy],
        "receiver" if args.pairing_receiver else None,
        "qemupanel" if args.qemu_panel else None,
        "trialdri3" if args.trial2_xwayland_dri3_default else None,
        "trial2c" if trial2c else trial2d_label,
        "inputtrace" if args.input_trace else None,
        "bootstrap" if args.bootstrap_remote else None]))
    if args.pairing_build:
        worker = str(ROOT / "build/rtx-unified" / variant / "pairing/BRKPAIR.ELF")
    return {"variant": variant, "policy": policy, "pairing_worker": worker,
            "pairing_build": bool(args.pairing_build), "input_trace": bool(args.input_trace),
            "pairing_receiver": bool(args.pairing_receiver), "extra_kernel_options": extra,
            "bootstrap_remote_option": args.bootstrap_remote, "label": args.label,
            "trial_xwayland_dri3_default": args.trial2_xwayland_dri3_default,
            "trial2c_bg3_defaults": trial2c, "trial2d_revert": trial2d,
            "trial2c_attended_four": attended_four, "matched_occlusion_bin": occlusion}


def paths(config):
    build = (ROOT / "build/rtx-unified" / config["variant"]).resolve()
    return {"build": build, "kernel": build / "kernel", "renderer": build / "renderer",
            "cwshell": build / "cwshell", "settings": build / "settings", "proof": build / "proof",
            "state": build / "proof/BUILD-CONFIG.json"}


def require_clean_head():
    head = git("rev-parse", "HEAD")
    if git("status", "--porcelain", "--untracked-files=no"):
        raise SystemExit("worktree has tracked changes; commit before building")
    return head


def load_state(config):
    p = paths(config)
    state = json.loads(p["state"].read_text())
    head = require_clean_head()
    if state["head"] != head:
        raise SystemExit(f"components were built at {state['head']}, HEAD is {head}")
    for key in ("policy", "pairing_worker", "pairing_receiver", "extra_kernel_options", "input_trace",
                "trial_xwayland_dri3_default", "trial2c_bg3_defaults", "trial2d_revert",
                "trial2c_attended_four", "matched_occlusion_bin"):
        defaults = {"trial2d_revert": "", "matched_occlusion_bin": None}
        previous = state["config"].get(key, defaults.get(key, False))
        if previous != config[key]:
            raise SystemExit(f"configuration {key} differs from the components build")
    return state


# --- components --------------------------------------------------------------

def verify_toolchain():
    missing = [p for p in (CLANG, LLD, PYENV, CLANG_RESOURCE, DESKTOP_FONT, MONO_FONT, FIXTURE_PYTHON,
                           MUSL, DBUS_PC, PNG, PNG_DEV, ZLIB, ZLIB_DEV, DBUS, GCC, GLIBC, VULKAN,
                           VK_HEADERS, GLSLANG, SPIRV_VAL, PATCHELF, SETTINGS_DONOR, SETTINGS_FLAGS_LOG)
               if not Path(p).exists()]
    if missing:
        raise SystemExit("missing pinned inputs:\n  " + "\n  ".join(map(str, missing)))


def verify_submodules():
    for pin in ("src/third_party/fatfs", "vendor/uefi-headers"):
        expected = git("ls-tree", "HEAD", pin).split()[2]
        donor = SUBMODULE_DONOR / pin
        if git_at(donor, "rev-parse", "HEAD") != expected:
            raise SystemExit(f"submodule donor {donor} is not at {expected}")
        with tempfile.TemporaryDirectory() as tmp:
            archive = sp.run(["git", "-C", donor, "archive", expected], capture_output=True, check=True).stdout
            run(["tar", "-x", "-C", tmp], input=archive)
            target = ROOT / pin
            if not any(target.iterdir()):
                run(["cp", "-a", f"{tmp}/.", target])
            compare = ("source", "source") if pin.endswith("fatfs") else ("", "")
            run(["diff", "-qr", target / compare[0], Path(tmp) / compare[1]])
        log(f"verified submodule inputs {pin} {expected}")


def git_at(path, *args):
    return out(["git", "-C", path, *args], stderr=sp.DEVNULL).strip()


def policy_reference(policy):
    if policy == "5f4f4429-public":
        return PREPAIRED_REFERENCE, PREPAIRED_HEAD, PREPAIRED_RECEIPT, PREPAIRED_RECEIPT_SHA
    assert policy == "bcfaa4fe-public"
    return CONFIRMED, CONFIRMED_HEAD, RECEIPT, RECEIPT_SHA


def verified_policy_reference(policy):
    reference, head, receipt, receipt_sha = policy_reference(policy)
    receipt_raw = receipt.read_bytes()
    assert sha256(receipt_raw).hexdigest() == receipt_sha, "receipt digest"
    record = json.loads(receipt_raw)
    manifest = json.loads((reference / "manifest.json").read_bytes())
    assert manifest["commit"] == head
    assert record["state"] == "new_boot_verified" and record["new_payload_id"] == manifest["payload_id"]
    image = reference / "INITRD.IMG"
    assert sha(image) == record["file_sha256"]["INITRD.IMG"]
    public = read_member(image, "::/ETC/bridge-v3-operators")
    assert sha256(public).hexdigest() == PUBLIC_POLICY_SHA and len(public.splitlines()) == 1, "public policy digest/count"
    return image, manifest, public


def extract_public_policy(dest, policy):
    _, _, public = verified_policy_reference(policy)
    dest.write_bytes(public)
    return dest


def kernel_definitions(config, p):
    options = dict(BASE_KERNEL_OPTIONS)
    options["BROOK_RTX_PAIRING_RUNTIME"] = "ON" if config["pairing_worker"] else "OFF"
    cmake_text = (ROOT / "src/kernel/CMakeLists.txt").read_text()
    for name, value in config["extra_kernel_options"].items():
        if not re.search(rf"option\({name}\b", cmake_text):
            raise SystemExit(f"PAIRING INTEGRATION POINT: {name} is not declared in src/kernel/CMakeLists.txt "
                             "on this head; merge the pairing branch that adds it first")
        if name in options:
            raise SystemExit(f"{name} is fixed by this harness")
        options[name] = value
    definitions = [f"-D{k}={v}" for k, v in options.items()]
    policy = ""
    if config["policy"] != "empty":
        policy = str(extract_public_policy(p["proof"] / ("approved-" + config["policy"] + "-policy"), config["policy"]))
    definitions.append(f"-DBROOK_BRIDGE_V3_OPERATOR_KEYS_FILE={policy}")
    digest = ""
    if config["pairing_worker"]:
        digest = sha(config["pairing_worker"])
    definitions.append(f"-DBROOK_RTX_PAIRING_WORKER_SHA256={digest}")
    if digest:
        # The pairing WP0 builder owns the worker -> digest -> kernel flag contract;
        # refuse to diverge from it.
        from build_rtx_pairing_set import kernel_flags
        extra = config["extra_kernel_options"]
        theirs = kernel_flags(config["pairing_worker"], policy, extra.get("BROOK_RTX_PAIRING_QEMU_PANEL") == "ON",
                              [f"{k}={v}" for k, v in extra.items() if k != "BROOK_RTX_PAIRING_QEMU_PANEL"])
        ours = {**options, "BROOK_RTX_PAIRING_WORKER_SHA256": digest, "BROOK_BRIDGE_V3_OPERATOR_KEYS_FILE": policy}
        mismatch = {k: (ours.get(k), v) for k, v in theirs.items() if ours.get(k) != v}
        if mismatch:
            raise SystemExit(f"kernel flags differ from build_rtx_pairing_set.py: {mismatch}")
    return options, definitions, policy, digest


def build_kernel(config, p, e, logf):
    options, definitions, policy, digest = kernel_definitions(config, p)
    run(["cmake", "-S", ROOT / "src/kernel", "-B", p["kernel"], "-G", "Ninja", "-DCMAKE_BUILD_TYPE=Release",
         f"-DCMAKE_TOOLCHAIN_FILE={ROOT}/cmake/toolchains/kernel-x86_64-clang.cmake", *definitions],
        env=e, stdout=logf, stderr=sp.STDOUT, cwd=ROOT)
    keys = (p["kernel"] / "debug_bridge_v3_keys.h").read_text()
    if config["policy"] == "empty":
        assert 'static constexpr char BrookBridgeV3OperatorKeys[] = "";' in keys.splitlines()
    else:
        assert Path(policy).read_bytes().replace(b"\n", b"\\n").decode() in keys
    worker_header = p["kernel"] / "rtx_pairing_worker_digest.h"
    assert worker_header.exists() == bool(digest), "worker digest header presence"
    if digest:
        assert digest in worker_header.read_text()
    # The first link emits the generated symbol table; the second finishes it
    # in the same build tree (6 Dec finish-unified-components.sh).
    for _ in range(2):
        run(["cmake", "--build", p["kernel"], "--parallel", JOBS], env=e, stdout=logf, stderr=sp.STDOUT)
    cache = dict(re.findall(r"^([A-Z0-9_]+):BOOL=(ON|OFF)$", (p["kernel"] / "CMakeCache.txt").read_text(), re.M))
    for name, value in options.items():
        assert cache.get(name) == value, (name, cache.get(name), value)
    return options, digest


def build_renderer(p, e):
    native = p["renderer"]
    if native.exists():
        shutil.rmtree(native)
    pkg = ROOT / "tools/vulkan-compositor-pkg"
    shutil.copytree(pkg, native)
    # Keep the frozen package intact and apply the same overlay used by the
    # NVIDIA admission package to this independent native build.
    admission = ROOT / "tools/vulkan-compositor-admission-pkg"
    # The package's own list, so a new patch cannot be missing from one of the builds.
    patches = re.findall(r"\./(desktop-renderer-[\w-]+\.patch)", (admission / "default.nix").read_text())
    assert set(patches) == {patch.name for patch in admission.glob("*.patch")}, patches
    for patch in patches:
        run(["patch", "--batch", "--forward", "-p1", "-i", admission / patch], cwd=native)
    shutil.copyfile(admission / "desktop_nv_body_test.c", native / "desktop_nv_body_test.c")
    config = (pkg / "default.nix").read_text()
    for relative in re.findall(r"cp \$\{(\.\./\.\./src/shared/[^}]+)\}", config):
        shutil.copyfile((pkg / relative).resolve(), native / Path(relative).name)
    for extra, source, target in SHADERS:
        run([GLSLANG, "-V", "--target-env", "vulkan1.1", *extra, source, "-o", target], cwd=native, stdout=sp.DEVNULL)
    for mode in ("AIR", "CAP", "BURST"):
        for stage in ("vert", "frag"):
            target = f"snow_{mode}.{stage}.spv"
            run([GLSLANG, "-V", "--target-env", "vulkan1.1", f"-DSNOW_{mode}=1", f"snow_draw.{stage}", "-o", target],
                cwd=native, stdout=sp.DEVNULL)
            run([SPIRV_VAL, "--target-env", "vulkan1.1", target], cwd=native)
    embedded = config.split("    python3 - <<'PY'\n", 1)[1].split("\n    PY\n", 1)[0]
    run([sys.executable, "-c", "\n".join(line[4:] for line in embedded.splitlines())], cwd=native, env=e)
    common = ["-std=c11", "-O2", "-Wall", "-Wextra", "-Werror", "-isystem", VK_HEADERS]
    for component in ("renderer", "graphics_image", "graphics_pass", "quad_pass"):
        run([GCC, *common, "-c", f"{component}.c", "-o", f"{component}.o"], cwd=native, env=e)
    run([GCC, *common, "desktop_renderer.c", "renderer.o", "graphics_image.o", "graphics_pass.o", "quad_pass.o",
         f"-L{VULKAN}", f"-Wl,-rpath,{VULKAN}:{GLIBC}", "-lvulkan", "-lm", "-o", "VKRENDER.ELF"], cwd=native, env=e)
    run(["strip", "--strip-debug", native / "VKRENDER.ELF"])
    assert "BROOK_GPU_HANDOFF_NV_NEUTRAL" in (native / "gpu_output_abi.h").read_text()
    # VKSUP.ELF (brook-desktop-supervisor) is rebuilt too: snow/flag work changes it.
    run([GCC, "-std=c11", "-O2", "-Wall", "-Wextra", "-Werror", "desktop_supervisor.c", "-o", "VKSUP.ELF"],
        cwd=native, env=e)
    run([GCC, "-std=c11", "-O2", "-Wall", "-Wextra", "-Werror", "-DBROOK_SUPERVISOR_SERIAL=1",
         "desktop_supervisor.c", "-o", "brook-desktop-supervisor-serial"], cwd=native, env=e)
    run(["strip", "--strip-debug", native / "VKSUP.ELF"])
    return native / "VKRENDER.ELF"


def renderer_tests(p, e):
    """The package's host-runnable C checks for the snow, supervisor and damage paths."""
    native = p["renderer"]
    results = {}
    package = (ROOT / "tools/vulkan-compositor-pkg/default.nix").read_text()
    names = ["glass_rain_test", "desktop_snow_test", "desktop_snow_enable_test", "glass_snow_tune_test", "quad_plan_test",
             "desktop_head_damage_test", "desktop_track_test", "desktop_app_present_test", "desktop_supervisor_restart_test"]
    for name in names:
        if not (native / f"{name}.c").exists() or f"{name}.c" not in package:
            continue
        binary = native / f"host-{name}"
        build = run([GCC, "-std=c11", "-O2", "-Wall", "-Wextra", "-Werror", f"{name}.c", "-lm", "-o", binary],
                    cwd=native, env=e, check=False, capture_output=True, text=True)
        rc = build.returncode or run([binary], cwd=native, env=e, check=False, capture_output=True).returncode
        results[name] = "passed" if rc == 0 else f"FAILED rc={rc}"
    # This must exercise the binaries compiled from the patched source above.
    binary = native / "host-desktop-nv-body-test"
    run([GCC, "-std=c11", "-O2", "-Wall", "-Wextra", "-Werror",
         "-isystem", VK_HEADERS, "desktop_nv_body_test.c", "renderer.o", "graphics_image.o", "graphics_pass.o",
         "quad_pass.o", f"-L{VULKAN}", f"-Wl,-rpath,{VULKAN}:{GLIBC}", "-lvulkan", "-lm",
         "-o", binary], cwd=native, env=e)
    head_glass = [["--head-glass-qa", path, place] for path in ("copied", "direct") for place in ("beside", "spanning")]
    for arguments in ([], ["--coarse-qa"], ["--light-sibling-qa"], *head_glass):
        run([binary, *arguments], cwd=native, env=e)
    results["desktop_nv_body_test"] = "passed"
    run([binary, "--coarse-qa"], cwd=native, env=e)
    results["desktop_nv_coarse_damage"] = "passed"
    if (native / "desktop_supervisor_test.py").exists():
        unstripped = native / "brook-desktop-supervisor-host"
        run([GCC, "-std=c11", "-O2", "-Wall", "-Wextra", "-Werror", "desktop_supervisor.c", "-o", unstripped],
            cwd=native, env=e)
        rc = run([sys.executable, "desktop_supervisor_test.py", unstripped, native / "brook-desktop-supervisor-serial"],
                 cwd=native, env=e, check=False, capture_output=True).returncode
        results["desktop_supervisor_test.py"] = "passed" if rc == 0 else f"FAILED rc={rc}"
    return results


def build_cwshell(p, e, logf):
    shell = p["cwshell"]
    e = dict(e, PKG_CONFIG_LIBDIR=DBUS_PC)
    run(["cmake", "-S", ROOT / "tools/clearwater-shell-pkg", "-B", shell, "-G", "Ninja",
         "-DCMAKE_BUILD_TYPE=Release", "-DCMAKE_SYSTEM_NAME=Linux", "-DCMAKE_SYSTEM_PROCESSOR=x86_64",
         f"-DCMAKE_CXX_COMPILER={MUSL}/x86_64-unknown-linux-musl-g++", "-DCMAKE_LINK_SEARCH_START_STATIC=ON",
         f"-DBROOK_ROOT={ROOT}", f"-DPython3_EXECUTABLE={FONT_PYTHON}",
         f"-DBROOK_TEST_DBUS_CONFIG={DBUS}/share/dbus-1/session.conf",
         f"-DBROOK_DESKTOP_FONT_TTF={DESKTOP_FONT}", f"-DBROOK_MONO_FONT_TTF={MONO_FONT}",
         f"-DPNG_LIBRARY={PNG}/lib/libpng.a", f"-DPNG_PNG_INCLUDE_DIR={PNG_DEV}/include",
         f"-DZLIB_LIBRARY={ZLIB}/lib/libz.a", f"-DZLIB_INCLUDE_DIR={ZLIB_DEV}/include"],
        env=e, stdout=logf, stderr=sp.STDOUT)
    run(["cmake", "--build", shell, "-j" + JOBS], env=e, stdout=logf, stderr=sp.STDOUT)
    staged = p["proof"] / "CWSHELL.ELF"
    shutil.copyfile(shell / "CWSHELL.ELF", staged)
    run([f"{MUSL}/x86_64-unknown-linux-musl-strip", "--strip-debug", staged])
    # Shell session tests (6 Dec unified-cwshell-session.log equivalent).
    result = run(["ctest", "--test-dir", shell, "--output-on-failure"], env=e, stdout=logf, stderr=sp.STDOUT,
                 check=False)
    return staged, result.returncode


def build_settings(p, e):
    """Settings matched to the pinned donor package (build-unified-settings.py)."""
    stage = p["settings"]
    stage.mkdir(parents=True, exist_ok=True)
    package = ROOT / "tools/brook-settings-pkg"
    readelf = lambda flags, path: out(["readelf", flags, path])
    runpath = re.search(r"Library runpath: \[(.+)\]", readelf("-dW", SETTINGS_DONOR))[1]
    flags = shlex.split(SETTINGS_FLAGS_LOG.read_text().splitlines()[0])
    flags = [arg for arg in flags if arg not in ("-lwayland-client", "-lm", "-lz")]
    built = {}
    for binary, source in [("brook-settings", "settings"), ("weather", "settings-weather-test"),
                           ("persistence", "settings-persistence-test"), ("features", "features-page-test"),
                           ("wheel", "test_wheel_scroll"), ("remote-debugging", "remote-debugging-test")]:
        run([GCC, "-O2", "-Wall", "-Wextra", "-Werror", "-iquote", ROOT / "src/shared", package / f"{source}.c",
             *flags, "-Wl,-rpath," + runpath, "-o", stage / binary], env=e)
        built[binary] = str(stage / binary)
    run([PATCHELF, "--set-rpath", runpath, stage / "brook-settings"])
    run(["strip", "-S", "-p", stage / "brook-settings"])
    signature = lambda path: (re.search(r"Requesting program interpreter: (.+)\]", readelf("-lW", path))[1],
                              re.findall(r"Shared library: \[(.+)\]", readelf("-dW", path)),
                              re.search(r"Library runpath: \[(.+)\]", readelf("-dW", path))[1])
    assert signature(stage / "brook-settings") == signature(SETTINGS_DONOR)
    with tempfile.TemporaryDirectory() as home:
        run([stage / "persistence"], env=dict(e, XDG_CONFIG_HOME=home, HOME=home))
    tests = {"persistence": "passed"}
    xvfb = shutil.which("xvfb-run")
    for name in ("remote-debugging",):
        if xvfb:
            with tempfile.TemporaryDirectory() as home:
                rc = run([xvfb, "-a", stage / name], env=dict(e, XDG_CONFIG_HOME=home, HOME=home, GDK_BACKEND="x11",
                                                             NO_AT_BRIDGE="1"), check=False).returncode
            tests[name] = "passed" if rc == 0 else f"failed rc={rc}"
        else:
            tests[name] = "compiled (no xvfb-run on host; not run)"
    return stage / "brook-settings", tests


# Package defaults (no Vulkan compositor link): the shipped WAYLANDD needs only
# wayland, libXcursor and glibc, and the SSD closure must keep satisfying it.
WAYLAND_EXPR = "let pkgs = import ./nix/nixpkgs.nix {}; in pkgs.callPackage ./tools/waylandd-pkg {}"


def runtime_signature(binary):
    dynamic = out(["readelf", "-dW", binary])
    interpreter = re.search(r"Requesting program interpreter: (.+)\]", out(["readelf", "-lW", binary]))
    return (interpreter[1] if interpreter else None, re.findall(r"Shared library: \[(.+)\]", dynamic),
            re.findall(r"Library runpath: \[(.+)\]", dynamic))


def build_waylandd(p, e):
    """WAYLANDD + BROOKXWM from this source (content-free input trace), same recipe as
    the template's WAYLANDD (package defaults). The set reuses the SSD's /nix closure, so the
    runtime signature must match the template's binaries exactly (checked at assembly)."""
    with open(p["proof"] / "waylandd-nix.log", "w") as logf:
        result = run(["nix-build", "--no-out-link", "--cores", JOBS, "-E", WAYLAND_EXPR], cwd=ROOT, env=e,
                     stdout=sp.PIPE, stderr=logf, text=True)
    package = Path(result.stdout.strip().splitlines()[-1])
    staged = {}
    for name, binary in (("WAYLANDD", "waylandd"), ("BROOKXWM", "brook-xwm")):
        target = p["proof"] / name
        if target.exists():
            target.unlink()
        shutil.copyfile(package / "bin" / binary, target)
        staged[name] = [str(package / "bin" / binary), sha(target)]
    staged["package"] = str(package)
    return staged


def phase_components(config):
    verify_toolchain()
    head = require_clean_head()
    p = paths(config)
    p["proof"].mkdir(parents=True, exist_ok=True)
    e = env()
    if config["pairing_build"]:
        # build_rtx_pairing_set.py takes /tmp/brook-build.lock itself: run it before ours.
        worker = Path(config["pairing_worker"])
        if worker.parent.exists():
            shutil.rmtree(worker.parent)
        run([sys.executable, ROOT / "scripts/build_rtx_pairing_set.py", "worker", "--provider", PAIRING_PROVIDER,
             "--compiler", MUSL + "/x86_64-unknown-linux-musl-g++", "--out", worker.parent], env=e, cwd=ROOT)
        log("BRKPAIR.ELF", sha(worker), worker.stat().st_size)
    with BuildLock():
        verify_submodules()
        occlusion = Path(config["matched_occlusion_bin"]) if config["matched_occlusion_bin"] else None
        if occlusion:
            wayland = {}
            for logical, name in (("WAYLANDD", "waylandd"), ("BROOKXWM", "brook-xwm")):
                binary = occlusion / name
                staged = p["proof"] / logical
                shutil.copyfile(binary, staged)
                assert sha(staged) == MATCHED_OCCLUSION_SHA[name]
                wayland[logical] = [str(binary), sha(staged)]
            wayland["package"] = str(occlusion)
        else:
            wayland = build_waylandd(p, e)
        log("waylandd", wayland)
        with open(p["proof"] / "kernel-build.log", "w") as logf:
            options, digest = build_kernel(config, p, e, logf)
        kernel = p["kernel"] / "BROOK.elf"
        log("kernel", sha(kernel), kernel.stat().st_size)
        renderer = build_renderer(p, e)
        if occlusion:
            binary = occlusion / "brook-desktop-renderer"
            base_loader, base_needed, base_runpath = runtime_signature(renderer)
            loader, needed, runpath = runtime_signature(binary)
            expected_dirs = base_runpath[0].split(":")
            dirs = runpath[0].split(":")
            assert loader == base_loader and needed == base_needed, "renderer runtime dependencies differ"
            assert dirs == [directory for directory in expected_dirs if directory in dirs], "renderer runpath differs"
            # The approved Nix binary omits unused GCC/dev-shell entries. Prove
            # all direct and transitive loads still use the same pinned paths.
            def loaded(path):
                return [line.partition(" (0x")[0] for line in out([loader, "--list", path], env=e).splitlines()]
            assert loaded(renderer) == loaded(binary), "renderer loaded paths differ"
            shutil.copyfile(binary, renderer)
            assert sha(renderer) == MATCHED_OCCLUSION_SHA[binary.name]
        log("VKRENDER.ELF", sha(renderer), "VKSUP.ELF", sha(p["renderer"] / "VKSUP.ELF"))
        # A pinned renderer (matched_occlusion_bin) built before the desktop
        # wire marker is refused here: rebuild it from this commit.
        from check_wire_schema import require_matching_wires
        log("VKRENDER.ELF wire", require_matching_wires(kernel, {"VKRENDER.ELF": renderer})["VKRENDER.ELF"])
        package_tests = renderer_tests(p, e)
        log("renderer package tests", package_tests)
        with open(p["proof"] / "cwshell.log", "w") as logf:
            cwshell, shell_tests = build_cwshell(p, e, logf)
        log("CWSHELL.ELF", sha(cwshell), "shell ctest rc", shell_tests)
        from check_wire_schema import require_matching_wires
        log("CWSHELL.ELF wire", require_matching_wires(kernel, {"CWSHELL.ELF": cwshell})["CWSHELL.ELF"])
        settings, settings_tests = build_settings(p, e)
        log("brook-settings", sha(settings), settings_tests)
    state = {"head": head, "config": config, "kernel_options": options,
             "pairing_worker_sha256": digest or None,
             "toolchain": {"clang": CLANG, "lld": LLD, "musl": MUSL, "gcc": GCC, "font_python": FONT_PYTHON},
             "outputs": {"kernel": [str(kernel), sha(kernel), kernel.stat().st_size],
                         "drivers": {m.stem: sha(m) for m in sorted((p["kernel"] / "drivers").glob("*.mod"))},
                         "VKRENDER.ELF": sha(renderer), "VKSUP.ELF": sha(p["renderer"] / "VKSUP.ELF"),
                         "CWSHELL.ELF": sha(cwshell),
                         "brook-settings": [str(settings), sha(settings)], "wayland": wayland,
                         "BRKPAIR.ELF": [config["pairing_worker"], sha(config["pairing_worker"])]
                         if config["pairing_worker"] else None},
             "tests": {"cwshell_ctest_rc": shell_tests, "settings": settings_tests,
                       "renderer_package": package_tests}}
    p["state"].write_text(json.dumps(state, indent=2) + "\n")
    failed = [k for k, v in package_tests.items() if v != "passed"]
    if failed:
        raise SystemExit(f"renderer package tests failed: {failed}")
    if shell_tests:
        # Recorded, not fatal: on 9 Dec the frozen 6 Dec CWSHELL build fails the same
        # session-services D-Bus test on this host, so the failure is environmental.
        log(f"WARNING CWSHELL ctest failed rc={shell_tests}; see {p['proof']/'cwshell.log'} "
            "and compare with a control build before release")
    log("components done:", p["state"])


# --- abi ---------------------------------------------------------------------

def phase_abi(config):
    state = load_state(config)
    p = paths(config)
    probe = p["proof"] / "unified-compiled-abi.cpp"
    probe.write_text('#include "chrome_shell_wire.h"\n'
                     'extern "C" __attribute__((used, section(".brook_layout"))) const uint64_t brook_layout[] = {\n'
                     '    brook::ExpectedShellRegistration.version,\n'
                     '    brook::ExpectedShellRegistration.snapshotBytes,\n'
                     '    brook::ExpectedShellRegistration.featureRows,\n};\n')
    fields = []
    for i, (build, target) in enumerate([(p["kernel"], "CMakeFiles/kernel.dir/src/chrome_shell.cpp.obj"),
                                         (p["cwshell"], "CMakeFiles/CWSHELL.ELF.dir/main.cpp.o")]):
        command = out(["ninja", "-C", build, "-t", "commands", target]).splitlines()[-1]
        args = iter(shlex.split(command)[:-1])
        opts = []
        for arg in args:
            if arg in ("-o", "-MF", "-MT", "-MQ"):
                next(args)
            elif arg not in ("-c", "-MD", "-MMD"):
                opts.append(arg)
        obj = p["proof"] / f"unified-compiled-abi-{i}.o"
        binary = p["proof"] / f"unified-compiled-abi-{i}.bin"
        run([*opts, f"-I{ROOT}/src/shared", "-c", probe, "-o", obj], cwd=build, env=env())
        run(["objcopy", "--dump-section", f".brook_layout={binary}", obj])
        fields.append(struct.unpack("<QQQ", binary.read_bytes()))
    assert fields[0] == fields[1], f"kernel and shell disagree: {fields}"
    # Host-side report of the same header (report-unified-shell-abi).
    reporter = p["proof"] / "report-unified-shell-abi"
    source = p["proof"] / "report-unified-shell-abi.cpp"
    source.write_text('#include <cstdio>\n#include "chrome_shell_wire.h"\nint main(){const auto& a=brook::'
                      'ExpectedShellRegistration;std::printf("wire=%lu snapshot_bytes=%lu feature_rows=%lu\\n",'
                      '(unsigned long)a.version,(unsigned long)a.snapshotBytes,(unsigned long)a.featureRows);}\n')
    run([HOST_CLANG + "/clang++", "-std=c++20", "-O2", f"-I{ROOT}/src/shared", f"-I{ROOT}/src/kernel/src",
         source, "-o", reporter])
    report = out([reporter]).strip()
    expected = "wire=%d snapshot_bytes=%d feature_rows=%d" % fields[0]
    assert report == expected, (report, expected)
    abi = {"wire": fields[0][0], "snapshot_bytes": fields[0][1], "feature_rows": fields[0][2],
           "previous_4e6d3452": list(PREVIOUS_ABI), "changed": fields[0] != PREVIOUS_ABI,
           "kernel_and_shell_agree": True, "host_report": report}
    (p["proof"] / "shell-abi.json").write_text(json.dumps(abi, indent=2) + "\n")
    state["abi"] = abi
    p["state"].write_text(json.dumps(state, indent=2) + "\n")
    log("Kernel and shell independently compiled the same registration ABI:", fields[0],
        "(previous", PREVIOUS_ABI, ")")


# --- assemble ------------------------------------------------------------------

def read_member(image, entry):
    return sp.check_output(["mtype", "-i", image, entry])


def check_template():
    assert sha(ARCHIVE / "manifest.json") == ARCHIVE_MANIFEST_SHA
    assert sha(ARCHIVE / "SHA256SUMS") == ARCHIVE_SUMS_SHA
    assert sha(RECEIPT) == RECEIPT_SHA
    for path in (ARCHIVE, CONFIRMED):
        run(["sha256sum", "-c", "SHA256SUMS"], cwd=path, stdout=sp.DEVNULL)
    record = read_member(CONFIRMED / "INITRD.IMG", "::/ETC/usb-system")
    assert read_member(ARCHIVE / "INITRD.IMG", "::/ETC/usb-system") == record
    for name in ("EFI/BOOT/BOOTX64.EFI", "BROOK.CFG"):
        assert (ARCHIVE / name).read_bytes() == (CONFIRMED / name).read_bytes()
    return record


def blocked_member(entry):
    from bridge_keyless_image import has_key_name
    return has_key_name(entry) or any(part.upper() in KEYLESS_BLOCKED or "BRIDGE" in part.upper()
                                      for part in entry[3:].rstrip("/").split("/"))


def phase_assemble(config, out_root):
    from boot_module_requirements import validate_initrd
    from bridge_keyless_image import fat_entries, require_keyless_disk, require_keyless_image
    from build_dell_image import build_provenance
    from build_rtx_smoke_files import fat_write, stick_set
    import build_rtx_smoke_files
    from rtx_smoke_update import DOMAIN, NAMES, binary_manifest, load_set

    state = load_state(config)
    if "abi" not in state:
        raise SystemExit("run the abi phase first")
    p = paths(config)
    head = state["head"]
    usb_record = check_template()
    base = json.loads((ARCHIVE / "manifest.json").read_bytes())
    keyless = config["policy"] == "empty"
    prepaired = config["policy"] == "5f4f4429-public"
    reference, previous, prior_receipt, prior_receipt_sha = policy_reference(
        config["policy"] if not keyless else "bcfaa4fe-public")
    kernel = p["kernel"] / "BROOK.elf"
    assert sha(kernel) == state["outputs"]["kernel"][1], "kernel changed since components"
    assert kernel.stat().st_size < KERNEL_HARD_CAP
    elf = out(["readelf", "-lW", kernel])
    assert "INTERP" not in elf and "DYNAMIC" not in elf
    symbols = out(["nm", "-C", kernel])
    assert "CompositorInitRtxPairingFixture()" not in symbols, "inert fixture compiled in"
    if config["pairing_worker"]:
        assert "RtxPairingStartWorker" in symbols
    else:
        for absent in ("RtxPairingStartWorker", "sys_brook_rtx_pairing_worker"):
            assert absent not in symbols, absent
    policy = (p["proof"] / ("approved-" + config["policy"] + "-policy")).read_bytes() if not keyless else b""
    if policy:
        assert sha256(policy).hexdigest() == PUBLIC_POLICY_SHA and policy in kernel.read_bytes()

    abi = state["abi"]
    triple = (abi["wire"], abi["snapshot_bytes"], abi["feature_rows"])
    tag = config["label"] or f"unified-{config['variant']}"
    payload = f"brook-rtx-smoke-{head[:8]}-{tag}"[:47]
    destination = out_root / f"files-{head[:8]}-rtx-{tag}-unsigned"
    if destination.exists():
        raise SystemExit(f"{destination} exists; pick a new --label")
    destination.parent.mkdir(parents=True, exist_ok=True)
    epoch = git("show", "-s", "--format=%ct", "HEAD")
    provenance, build = build_provenance(head, False, epoch)
    notes = ("RTX unified " + ("pairing" if config["pairing_worker"] else "pre-pairing") + " candidate\n\n"
             "- Overlay hold, dormant warm restore, Snow off by default.\n"
             + ("- RTX trial: static suite 1 and locally enabled suite 2 on distinct measured helpers.\n" if prepaired
                else "- QEMU/host candidate: empty operator policy.\n" if keyless
                else "- Bootstrap transition: bcfaa4fe public allowlist for this set only.\n")
             + f"\n{head[:12]} · {build['assembled_utc'][:10]}\n")

    replace = {
        "::/BOOT/VKRENDER.ELF": (p["renderer"] / "VKRENDER.ELF").read_bytes(),
        "::/BOOT/VKSUP.ELF": (p["renderer"] / "VKSUP.ELF").read_bytes(),
        "::/BOOT/CWSHELL.ELF": (p["proof"] / "CWSHELL.ELF").read_bytes(),
        "::/ETC/build-provenance": provenance,
        "::/ETC/hardware-payload-id": (payload + "\n").encode(),
        "::/ETC/brook-release-notes": notes.encode(),
    }
    for driver in base["initrd"]["drivers"]:
        module = p["kernel"] / "drivers" / f"{driver}.mod"
        assert b"424f524b 43000000" in sp.check_output(["readelf", "-x", ".modinfo", module])
        replace[f"::/DRIVERS/{driver.upper()}.MOD"] = module.read_bytes()
    if config["pairing_worker"]:
        replace["::/BOOT/BRKPAIR.ELF"] = Path(config["pairing_worker"]).read_bytes()
    for name in ("WAYLANDD", "BROOKXWM"):
        built = p["proof"] / name
        with tempfile.NamedTemporaryFile(dir=p["proof"]) as old:
            old.write(read_member(ARCHIVE / "INITRD.IMG", f"::/BOOT/BIN/{name}"))
            old.flush()
            assert runtime_signature(built) == runtime_signature(old.name), f"{name} runtime closure differs"
        replace[f"::/BOOT/BIN/{name}"] = built.read_bytes()
    if config["input_trace"]:
        replace["::/ETC/xwayland-input-trace"] = b"1\n"
    if config.get("trial_xwayland_dri3_default", False):
        assert prepaired
        replace[TRIAL_DRI3_MEMBER] = b"1\n"
    if config["trial2c_bg3_defaults"]:
        assert prepaired and tag == "trial2c"
        replace[TRIAL2C_MEMBER] = b"4\n" if config["trial2c_attended_four"] else b"1\n"
    if revert := config["trial2d_revert"]:
        arm_label, marker = TRIAL2D_ARMS[revert]
        assert prepaired and tag == arm_label
        replace[TRIAL2C_MEMBER] = marker
    template_init = read_member(ARCHIVE / "INITRD.IMG", "::/BOOT/INIT.RC")
    if keyless or prepaired:
        assert template_init.count(HWSTATUS_LINE) == 1
        replace["::/BOOT/INIT.RC"] = template_init.replace(HWSTATUS_LINE, b"")

    with tempfile.TemporaryDirectory(prefix="rtx-unified-assemble-", dir=destination.parent) as folder:
        temp = Path(folder)
        stage = temp / "files"
        (stage / "KERNEL").mkdir(parents=True)
        (stage / "EFI/BOOT").mkdir(parents=True)
        for name in ("EFI/BOOT/BOOTX64.EFI", "BROOK.CFG"):
            shutil.copyfile(ARCHIVE / name, stage / name)
        shutil.copyfile(kernel, stage / "KERNEL/BROOK.ELF")
        image = stage / "INITRD.IMG"
        template = ARCHIVE / "INITRD.IMG"
        entries = set(fat_entries(template))
        # Input tracing is opt-in, and DP idle comes from the Settings boot choice.
        obsolete = {"::/etc/xwayland-input-trace", "::/etc/dp-idle-seconds", TRIAL_DRI3_MEMBER.casefold(),
                    TRIAL2C_MEMBER.casefold()}
        included = {e for e in entries if not ((keyless or prepaired) and blocked_member(e))
                    and e.casefold() not in obsolete}
        with image.open("xb") as disk:  # fresh zero-filled FAT: no slack from the template
            disk.truncate(template.stat().st_size)
        run(["mformat", "-v", "INITRD", "-i", image, "::"])
        inventory = {}
        for entry in sorted(included | replace.keys(), key=lambda i: (i.count("/"), i.casefold())):
            overlay = next((i for i in replace if i.casefold() == entry.casefold()), None)
            if entry.endswith("/"):
                run(["mmd", "-i", image, entry.rstrip("/")])
            elif overlay:
                continue
            else:
                asset = temp / "asset"
                run(["mcopy", "-m", "-i", template, entry, asset])
                run(["mcopy", "-m", "-i", image, asset, entry])
                assert asset.read_bytes() == read_member(image, entry)
                asset.unlink()
        for entry, data in replace.items():
            fat_write(image, entry[3:], data)
        helpers = {}
        if config["pairing_receiver"]:
            signer_public = read_member(template, "::/ETC/rtx-update-signer")
            helper_root = temp / "helpers"
            helper_root.mkdir()
            os.environ.update(env())
            helpers = build_rtx_smoke_files.build_helpers(helper_root, image, None, signer_public.decode().strip(),
                                                          usb_profiles=True, pairing_receiver=True,
                                                          paired_suffix=prepaired)
            if prepaired:
                original, original_manifest, original_policy = verified_policy_reference(config["policy"])
                assert original_policy == policy
                assert read_member(original, "::/ETC/rtx-update-signer") == signer_public
                for path in sorted(PAIRED_HELPERS):
                    data = read_member(original, f"::/{path}")
                    name = Path(path).name
                    digest = sha256(data).hexdigest()
                    assert digest == original_manifest["helpers"][name]
                    fat_write(image, path, data)
                    helpers[name] = digest
                fat_write(image, "ETC/bridge-v3-operators", policy)
                fat_write(image, "ETC/paired-helper-coexistence", b"1\n")
        elif not keyless:
            helpers = {name: sha256(read_member(image, f"::/BOOT/{name}")).hexdigest() for name in base["helpers"]}
            assert helpers == base["helpers"]
        for entry in fat_entries(image):
            if not entry.endswith("/"):
                inventory[entry[3:].upper()] = sha256(read_member(image, entry)).hexdigest()
        if keyless:
            permitted = set()
            if config["pairing_worker"]:
                permitted.add("BOOT/BRKPAIR.ELF")
                assert read_member(image, "::/BOOT/BRKPAIR.ELF") == Path(config["pairing_worker"]).read_bytes()
            if config["pairing_receiver"]:
                permitted |= PAIRED_HELPERS | PAIRED_MARKERS
                assert PAIRED_HELPERS | PAIRED_MARKERS <= set(inventory)
            assert not any(blocked_member(e) and e[3:].upper() not in permitted for e in fat_entries(image))
            require_keyless_image(image)
        else:
            assert read_member(image, "::/ETC/bridge-v3-operators") == policy
            if prepaired:
                assert set(helpers) == {Path(path).name for path in PAIRED_HELPERS | PAIRED_SUFFIX_HELPERS}
                assert {k for k in inventory if k.startswith("BOOT/HW")} == PAIRED_HELPERS | PAIRED_SUFFIX_HELPERS
        assert read_member(image, "::/ETC/usb-system") == usb_record
        validate_initrd(image)
        run(["fsck.fat", "-n", image], stdout=sp.DEVNULL)
        before = {e[3:].upper(): sha256(read_member(template, e)).hexdigest()
                  for e in entries if not e.endswith("/")}
        removed = sorted(set(before) - set(inventory))
        changed = sorted(k for k in inventory if before.get(k) != inventory[k])

        (stage / "SET.BIN").write_bytes(stick_set(kernel.read_bytes(), image.read_bytes(), payload))
        (stage / "README.TXT").write_text(
            f"Unsigned RTX unified {config['variant']} set from {head}. "
            + ("Pre-paired RTX trial. Preserve the current confirmed fallback. Owner testing only.\n"
               if config["trial2c_attended_four"] else
               "Pre-paired RTX trial. Keep 5f4f4429 confirmed as PREV. Owner testing only.\n" if prepaired
               else "QEMU/host only: empty operator policy. Never for hardware.\n" if keyless
               else "Bootstrap transition (d03c4f17). Keep bcfaa4fe confirmed as PREV.\n"))
        options = dict(base["kernel_options"])
        cache = dict(re.findall(r"^([A-Z0-9_]+):BOOL=(ON|OFF)$", (p["kernel"] / "CMakeCache.txt").read_text(), re.M))
        for name in list(options) + ["BROOK_RTX_PAIRING_RUNTIME", "BROOK_RTX_PAIRING_INERT_FIXTURE",
                                     *config["extra_kernel_options"]]:
            options[name] = cache[name]
        manifest = deepcopy(base)
        manifest.update(commit=head, dirty=False, payload_id=payload, assembly=build, release_notes=notes,
                        build_time=build["assembled_utc"], tag=tag, kernel_options=options,
                        purpose=("Unsigned unified RTX " + config["variant"] + " candidate"),
                        shell_wire=triple[0], shell_snapshot_bytes=triple[1], shell_feature_rows=triple[2],
                        helpers=helpers,
                        bridge_v3={"operator_keys": len(policy.splitlines()),
                                   "policy_sha256": sha256(policy).hexdigest() if policy else None})
        manifest["assembly"].update(template_manifest_sha256=ARCHIVE_MANIFEST_SHA,
                                    confirmed_rollback_manifest_sha256=sha(reference / "manifest.json"))
        manifest["nv_glass"]["services"]["VKRENDER.ELF"] = inventory["BOOT/VKRENDER.ELF"]
        manifest["nv_glass"]["services"]["VKSUP.ELF"] = inventory["BOOT/VKSUP.ELF"]
        manifest["initrd"]["etc"] = sorted(k[4:].lower() for k in inventory if k.startswith("ETC/"))
        if keyless or prepaired:
            manifest["init_rc"] = replace["::/BOOT/INIT.RC"].decode()
            if not config["pairing_receiver"]:
                manifest.pop("update_signer_public", None)
        manifest["matched_packages"]["settings"] = {
            "built_binary": state["outputs"]["brook-settings"][0],
            "binary_sha256": state["outputs"]["brook-settings"][1], "included_in_set": False}
        manifest.pop("operator_policy_transition", None)
        if prepaired:
            manifest["operator_policy_transition"] = {
                "scope": "pre-paired RTX trial", "confirmed_prev": previous,
                "public_policy_sha256": PUBLIC_POLICY_SHA, "static_suite": 1, "paired_suite": 2}
        elif policy:
            manifest["operator_policy_transition"] = {
                "scope": "single unified RTX USB-set", "decision": "d03c4f173cf5fbbd92c2fafd0",
                "confirmed_prev": CONFIRMED_HEAD, "public_policy_sha256": PUBLIC_POLICY_SHA, "next_set": "keyless"}
        manifest.pop("excluded_rtx_pairing", None)
        manifest["rtx_pairing"] = {
            "runtime": options["BROOK_RTX_PAIRING_RUNTIME"], "inert_fixture": options["BROOK_RTX_PAIRING_INERT_FIXTURE"],
            "worker_sha256": state["pairing_worker_sha256"], "receiver": config["pairing_receiver"],
            "helper_coexistence": prepaired,
            "bootstrap_remote_option": config["bootstrap_remote_option"],
            "extra_kernel_options": config["extra_kernel_options"]}
        manifest["files"] = {name: {"bytes": (stage / name).stat().st_size, "sha256": sha(stage / name)}
                             for name in NAMES if name != "manifest.json"}
        for name in manifest["files"]:
            require_keyless_disk(stage / name)
        (stage / "manifest.json").write_text(json.dumps(manifest, indent=2) + "\n")
        blobs, parsed = load_set(stage)
        assert parsed == manifest
        envelope = binary_manifest(blobs, payload, head)
        (stage / "receiver-manifest.bin").write_bytes(envelope)
        (stage / "signing-input.bin").write_bytes(DOMAIN + envelope)
        report = {"source": head, "variant": config["variant"], "template": str(ARCHIVE),
                  "template_manifest_sha256": ARCHIVE_MANIFEST_SHA, "confirmed_previous": previous,
                  "confirmed_receipt": str(prior_receipt), "confirmed_receipt_sha256": prior_receipt_sha,
                  "wire": list(triple), "previous_wire": list(PREVIOUS_ABI),
                  "changed_members": changed, "removed_members": removed,
                  "unchanged_members": len(inventory) - len(changed), "member_inventory": inventory,
                  "usb_system_record_sha256": sha256(usb_record).hexdigest(),
                  "public_policy_sha256": PUBLIC_POLICY_SHA if policy else None,
                  "kernel_bytes": kernel.stat().st_size, "kernel_within_8mib": kernel.stat().st_size <= KERNEL_CAP,
                  "signed": False, "physical_test": False}
        (stage / "ASSEMBLY-READBACK.json").write_text(json.dumps(report, indent=2, sort_keys=True) + "\n")
        (stage / "BUILD-CONFIG.json").write_text(json.dumps(state, indent=2) + "\n")
        entries = (*NAMES, *SET_EXTRAS)
        (stage / "SHA256SUMS").write_text("".join(f"{sha(stage / n)}  {n}\n" for n in entries))
        run(["sha256sum", "-c", "SHA256SUMS"], cwd=stage, stdout=sp.DEVNULL)
        stage.rename(destination)
    state.setdefault("sets", []).append(str(destination))
    p["state"].write_text(json.dumps(state, indent=2) + "\n")
    log("assembled", destination)
    return destination


# --- readback ------------------------------------------------------------------

def phase_readback(config, candidate):
    from rtx_smoke_update import NAMES
    state = load_state(config)
    p = paths(config)
    candidate = Path(candidate)
    run(["sha256sum", "-c", "SHA256SUMS"], cwd=candidate, stdout=sp.DEVNULL)
    rows = (candidate / "SHA256SUMS").read_text().splitlines()
    listed = {row.split("  ", 1)[1] for row in rows}
    assert listed == set(NAMES) | set(SET_EXTRAS), listed
    data = {name: (candidate / name).read_bytes() for name in NAMES}
    manifest = json.loads(data["manifest.json"])
    report = json.loads((candidate / "ASSEMBLY-READBACK.json").read_bytes())
    assert manifest["commit"] == report["source"] == state["head"]
    assert manifest["dirty"] is False
    assert not any(f.name.lower().endswith((".key", ".seed", ".sig", ".pem")) for f in candidate.rglob("*"))
    for name, content in data.items():
        if name != "manifest.json":
            assert manifest["files"][name] == {"bytes": len(content), "sha256": sha256(content).hexdigest()}, name
    for name in ("EFI/BOOT/BOOTX64.EFI", "BROOK.CFG"):
        assert data[name] == (CONFIRMED / name).read_bytes()
    assert data["KERNEL/BROOK.ELF"] == (p["kernel"] / "BROOK.elf").read_bytes()
    raw = data["SET.BIN"]
    magic, ksize, rsize, khash, rhash, payload, crc = struct.unpack("<8sQQ32s32s48sI", raw)
    assert magic == b"BRKSET01" and crc == zlib.crc32(raw[:-4])
    assert payload.rstrip(b"\0").decode() == manifest["payload_id"]
    for name, size, digest in (("KERNEL/BROOK.ELF", ksize, khash), ("INITRD.IMG", rsize, rhash)):
        assert (len(data[name]), sha256(data[name]).digest()) == (size, digest)
    envelope = (candidate / "receiver-manifest.bin").read_bytes()
    assert len(envelope) == 128 + 80 * len(NAMES)
    magic, version, count, identity, label, commit = struct.unpack_from("<8sII48s16s48s", envelope)
    assert (magic, version, count, identity.rstrip(b"\0").decode(), label.rstrip(b"\0"), commit.rstrip(b"\0").decode()) == \
        (b"BRKRTXM1", 1, len(NAMES), manifest["payload_id"], b"BROOK_RTX", manifest["commit"])
    for index, name in enumerate(NAMES):
        member, size, digest = struct.unpack_from("<40sQ32s", envelope, 128 + 80 * index)
        assert member.rstrip(b"\0").decode() == name and (size, digest) == (len(data[name]), sha256(data[name]).digest())
    assert (candidate / "signing-input.bin").read_bytes() == b"BROOK-RTX-STICK-MANIFEST-V1\0" + envelope
    run(["fsck.fat", "-n", candidate / "INITRD.IMG"], stdout=sp.DEVNULL)
    with tempfile.TemporaryDirectory(prefix="rtx-unified-readback-") as work:
        snapshots = []
        for phase, source in (("template", ARCHIVE), ("candidate", candidate)):
            dest = Path(work) / phase
            dest.mkdir()
            run(["mcopy", "-i", source / "INITRD.IMG", "-sn", "::/*", dest])
            snapshots.append({str(f.relative_to(dest)).upper(): f.read_bytes() for f in dest.rglob("*") if f.is_file()})
    before, after = snapshots
    assert {k: sha256(v).hexdigest() for k, v in after.items()} == report["member_inventory"]
    changed = {k for k in after if before.get(k) != after[k]}
    assert changed == set(report["changed_members"])
    assert set(before) - set(after) == {r.upper() for r in report["removed_members"]}
    assert after["BOOT/VKRENDER.ELF"] == (p["renderer"] / "VKRENDER.ELF").read_bytes()
    assert after["BOOT/CWSHELL.ELF"] == (p["proof"] / "CWSHELL.ELF").read_bytes()
    assert after["BOOT/VKSUP.ELF"] == (p["renderer"] / "VKSUP.ELF").read_bytes()
    for name in ("WAYLANDD", "BROOKXWM"):
        assert after[f"BOOT/BIN/{name}"] == (p["proof"] / name).read_bytes()
    assert ("ETC/XWAYLAND-INPUT-TRACE" in after) == bool(state["config"]["input_trace"]), "input trace marker"
    trial_dri3 = bool(state["config"].get("trial_xwayland_dri3_default", False))
    assert (TRIAL_DRI3_MEMBER[3:].upper() in after) == trial_dri3, "trial DRI3 marker"
    if trial_dri3:
        assert state["config"]["policy"] == "5f4f4429-public" and manifest["tag"] == "trial2"
        assert after[TRIAL_DRI3_MEMBER[3:].upper()] == b"1\n"
    trial2c = bool(state["config"].get("trial2c_bg3_defaults", False))
    trial2d = state["config"].get("trial2d_revert", "")
    assert (TRIAL2C_MEMBER[3:].upper() in after) == bool(trial2c or trial2d), "BG3 trial preset marker"
    if trial2c or trial2d:
        attended = state["config"].get("trial2c_attended_four", False)
        label, marker = TRIAL2D_ARMS[trial2d] if trial2d else ("trial2c", b"4\n" if attended else b"1\n")
        assert not trial_dri3 and state["config"]["policy"] == "5f4f4429-public" and manifest["tag"] == label
        assert state["pairing_worker_sha256"] == TRIAL2C_WORKER_SHA
        assert after[TRIAL2C_MEMBER[3:].upper()] == marker
        assert after["ETC/PAIRED-HELPER-COEXISTENCE"] == b"1\n"
    if state["config"].get("matched_occlusion_bin"):
        for member, name in (("BOOT/VKRENDER.ELF", "brook-desktop-renderer"),
                             ("BOOT/BIN/WAYLANDD", "waylandd"), ("BOOT/BIN/BROOKXWM", "brook-xwm")):
            assert sha256(after[member]).hexdigest() == MATCHED_OCCLUSION_SHA[name]
    assert "ETC/DP-IDLE-SECONDS" not in after, "legacy DP idle marker"
    for driver in manifest["initrd"]["drivers"]:
        assert after[f"DRIVERS/{driver.upper()}.MOD"] == (p["kernel"] / "drivers" / f"{driver}.mod").read_bytes()
    usb = sp.check_output(["mtype", "-i", CONFIRMED / "INITRD.IMG", "::/ETC/usb-system"])
    assert after["ETC/USB-SYSTEM"] == usb, "USB-system record differs from the confirmed RTX SSD record"
    required = {"BOOT/VKRENDER.ELF", "BOOT/VKSUP.ELF", "BOOT/CWSHELL.ELF", "ETC/BUILD-PROVENANCE", "ETC/HARDWARE-PAYLOAD-ID",
                "ETC/BROOK-RELEASE-NOTES"} | {f"DRIVERS/{d.upper()}.MOD" for d in manifest["initrd"]["drivers"]}
    assert required <= set(after)
    if state["config"]["pairing_worker"]:
        assert after["BOOT/BRKPAIR.ELF"] == Path(state["config"]["pairing_worker"]).read_bytes()
        assert sha256(after["BOOT/BRKPAIR.ELF"]).hexdigest() == manifest["rtx_pairing"]["worker_sha256"]
    else:
        assert "BOOT/BRKPAIR.ELF" not in after
    policy_digest = manifest["bridge_v3"]["policy_sha256"]
    if state["config"]["policy"] == "empty":
        assert policy_digest is None and "ETC/BRIDGE-V3-OPERATORS" not in after
        expected_helpers = PAIRED_HELPERS if state["config"]["pairing_receiver"] else set()
        assert {k for k in after if k.startswith("BOOT/HW")} == expected_helpers
        if expected_helpers:
            assert PAIRED_MARKERS <= set(after)
            for marker in PAIRED_MARKERS - {"ETC/RTX-UPDATE-SIGNER"}:
                assert after[marker] == b"1\n"
            assert after["ETC/RTX-UPDATE-SIGNER"] == read_member(ARCHIVE / "INITRD.IMG", "::/ETC/rtx-update-signer")
            assert {f"BOOT/{name}" for name in manifest["helpers"]} == expected_helpers
            for name, digest in manifest["helpers"].items():
                assert sha256(after[f"BOOT/{name}"]).hexdigest() == digest
        assert b"HWSTATUS" not in after["BOOT/INIT.RC"]
    else:
        original, _, confirmed_policy = verified_policy_reference(state["config"]["policy"])
        assert after["ETC/BRIDGE-V3-OPERATORS"] == confirmed_policy
        assert sha256(confirmed_policy).hexdigest() == policy_digest == PUBLIC_POLICY_SHA
        assert confirmed_policy in data["KERNEL/BROOK.ELF"]
        for name, digest in manifest["helpers"].items():
            assert sha256(after["BOOT/" + name]).hexdigest() == digest
        if state["config"]["policy"] == "5f4f4429-public":
            expected = PAIRED_HELPERS | PAIRED_SUFFIX_HELPERS
            assert {k for k in after if k.startswith("BOOT/HW")} == expected
            assert {f"BOOT/{name}" for name in manifest["helpers"]} == expected
            assert after["ETC/PAIRED-HELPER-COEXISTENCE"] == b"1\n"
            assert after["ETC/RTX-UPDATE-SIGNER"] == read_member(original, "::/ETC/rtx-update-signer")
            assert b"HWSTATUS" not in after["BOOT/INIT.RC"]
            for path in PAIRED_HELPERS:
                assert after[path] == read_member(original, f"::/{path}")
            for marker in PAIRED_MARKERS - {"ETC/RTX-UPDATE-SIGNER"}:
                assert after[marker] == b"1\n"
    assert after["BOOT/CWSUP.ELF"] == before["BOOT/CWSUP.ELF"]
    assert not git("diff", "--name-only", "4e6d3452b43ca89385699bf87a1a71866c1d8937", "HEAD", "--",
                   "tools/vulkan-compositor-pkg/clearwater_supervisor.c",
                   "tools/vulkan-compositor-pkg/clearwater-supervisor.nix"), "CWSUP source changed: rebuild CWSUP.ELF"
    triple = (manifest["shell_wire"], manifest["shell_snapshot_bytes"], manifest["shell_feature_rows"])
    abi = state["abi"]
    assert triple == (abi["wire"], abi["snapshot_bytes"], abi["feature_rows"])
    assert (p["proof"] / "unified-compiled-abi-0.bin").read_bytes() == (p["proof"] / "unified-compiled-abi-1.bin").read_bytes()
    size = len(data["KERNEL/BROOK.ELF"])
    assert size < KERNEL_HARD_CAP
    summary = {"set": str(candidate), "checksums": len(rows), "kernel_bytes": size,
               "kernel_within_8mib": size <= KERNEL_CAP, "shell_abi": list(triple),
               "policy_sha256": policy_digest, "usb_system_record": "matches confirmed bcfaa4fe",
               "changed_members": sorted(changed), "removed_members": report["removed_members"]}
    (p["proof"] / f"readback-{candidate.name}.json").write_text(json.dumps(summary, indent=2) + "\n")
    log("readback passed:", json.dumps(summary))
    if size > KERNEL_CAP:
        log(f"NOTE kernel {size} B exceeds 8 MiB ({KERNEL_CAP} B); hard loader cap {KERNEL_HARD_CAP} B holds")
    return summary


# --- gates ---------------------------------------------------------------------

def phase_gates(config):
    """CMake negative gates and the focused pairing host tests."""
    p = paths(config)
    p["proof"].mkdir(parents=True, exist_ok=True)
    e = env()
    toolchain = f"-DCMAKE_TOOLCHAIN_FILE={ROOT}/cmake/toolchains/kernel-x86_64-clang.cmake"
    base = [f"-D{k}={v}" for k, v in BASE_KERNEL_OPTIONS.items() if k != "BROOK_RTX_PAIRING_INERT_FIXTURE"]
    digest = "ab" * 32
    cases = {
        "runtime-without-digest": (["-DBROOK_RTX_PAIRING_RUNTIME=ON", "-DBROOK_RTX_PAIRING_WORKER_SHA256="],
                                   "RTX local pairing requires the exact nonzero worker SHA-256"),
        "runtime-zero-digest": (["-DBROOK_RTX_PAIRING_RUNTIME=ON", "-DBROOK_RTX_PAIRING_WORKER_SHA256=" + "0" * 64],
                                "RTX local pairing requires the exact nonzero worker SHA-256"),
        "fixture-with-digest": (["-DBROOK_RTX_PAIRING_RUNTIME=ON", "-DBROOK_RTX_PAIRING_INERT_FIXTURE=ON",
                                 "-DBROOK_RTX_PAIRING_WORKER_SHA256=" + digest],
                                "The inert RTX fixture requires the display runtime with no worker pin or operator file"),
        "fixture-without-runtime": (["-DBROOK_RTX_PAIRING_INERT_FIXTURE=ON"],
                                    "The inert RTX fixture requires the display runtime"),
        "runtime-without-v3": (["-DBROOK_RTX_PAIRING_RUNTIME=ON", "-DBROOK_BRIDGE_V3=OFF",
                                "-DBROOK_RTX_PAIRING_WORKER_SHA256=" + digest],
                               "RTX local pairing requires v3"),
    }
    results = {}
    for name, (definitions, message) in cases.items():
        with tempfile.TemporaryDirectory(prefix=f"gate-{name}-") as tmp:
            proc = sp.run(["cmake", "-S", ROOT / "src/kernel", "-B", tmp, "-G", "Ninja", "-DCMAKE_BUILD_TYPE=Release",
                           toolchain, *base, *definitions], env=e, capture_output=True, text=True)
        text = " ".join((proc.stdout + proc.stderr).split())
        ok = proc.returncode != 0 and message in text
        results[name] = "refused" if ok else f"NOT REFUSED rc={proc.returncode}"
        log(f"gate {name}: {results[name]}")
    # Positive control: the shipping configuration configures.
    with tempfile.TemporaryDirectory(prefix="gate-control-") as tmp:
        proc = sp.run(["cmake", "-S", ROOT / "src/kernel", "-B", tmp, "-G", "Ninja", "-DCMAKE_BUILD_TYPE=Release",
                       toolchain, *base, "-DBROOK_RTX_PAIRING_RUNTIME=ON", "-DBROOK_RTX_PAIRING_INERT_FIXTURE=OFF",
                       "-DBROOK_RTX_PAIRING_WORKER_SHA256=" + digest], env=e, capture_output=True, text=True)
    results["control-runtime-with-digest"] = "configured" if proc.returncode == 0 else f"FAILED rc={proc.returncode}"
    log("gate control:", results["control-runtime-with-digest"])
    # Focused host tests: registered fixture test plus the unregistered recovery test.
    tests = {}
    include = PAIRING_PROVIDER / "source/boringssl-33cc43e307e3c60cc2fe31a4623596ba34cab2d1/include"
    library = PAIRING_PROVIDER / "host-build/libcrypto.a"
    with tempfile.TemporaryDirectory(prefix="pairing-tests-") as tmp:
        binary = Path(tmp) / "test_rtx_pairing_recovery"
        proc = sp.run([HOST_CLANG + "/clang++", "-std=c++17", "-Wall", "-Wextra", "-Werror", "-O2", "-UNDEBUG",
                       f"-I{include}", "-iquote", "tools", "-iquote", "src/shared", "-iquote", "src/kernel/src",
                       "src/tests/test_rtx_pairing_recovery/main.cpp", "tools/rtx_pairing_recovery.cpp",
                       "tools/debug_pairing_store.cpp", library, "-pthread", "-o", binary], cwd=ROOT,
                      capture_output=True, text=True)
        if proc.returncode == 0:
            proc = sp.run([binary], capture_output=True, text=True)
        tests["test_rtx_pairing_recovery"] = "passed" if proc.returncode == 0 else f"FAILED {proc.stderr[-400:]}"
    host = ROOT / "build/host-9dec"
    if (host / "CTestTestfile.cmake").exists():
        proc = sp.run(["ctest", "--test-dir", host, "-R", "^test_rtx_pairing_fixture$", "--output-on-failure"],
                      capture_output=True, text=True)
        tests["test_rtx_pairing_fixture"] = "passed" if proc.returncode == 0 and "100% tests passed" in proc.stdout \
            else f"FAILED {proc.stdout[-400:]}"
    else:
        tests["test_rtx_pairing_fixture"] = "host build missing (run host tests first)"
    for name, result in tests.items():
        log(f"test {name}: {result}")
    summary = {"cmake_gates": results, "focused_tests": tests, "head": git("rev-parse", "HEAD")}
    (p["proof"] / "gates.json").write_text(json.dumps(summary, indent=2) + "\n")
    bad = [k for k, v in {**results, **tests}.items() if not v.startswith(("refused", "configured", "passed"))]
    if bad:
        raise SystemExit(f"gates failed: {bad}")


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("phases", nargs="+", choices=("components", "abi", "assemble", "readback", "gates", "all"))
    parser.add_argument("--policy", choices=("empty", "bcfaa4fe-public"), default="empty")
    parser.add_argument("--bootstrap-allowlist", action="store_true", help="d03c4f17 one-set public allowlist")
    parser.add_argument("--bootstrap-remote", metavar="CMAKE_OPTION", help="db9b223c one-off remote bootstrap option")
    parser.add_argument("--pairing-worker", metavar="BRKPAIR.ELF")
    parser.add_argument("--pairing-build", action="store_true",
                        help="build BRKPAIR.ELF with scripts/build_rtx_pairing_set.py worker (pinned provider)")
    parser.add_argument("--qemu-panel", action="store_true",
                        help="BROOK_RTX_PAIRING_QEMU_PANEL=ON (QEMU only; never for hardware)")
    parser.add_argument("--input-trace", action="store_true",
                        help="ship /etc/xwayland-input-trace (opt-in debug; default off)")
    parser.add_argument("--pairing-receiver", action="store_true")
    parser.add_argument("--prepaired-trial", action="store_true", help="5f4f4429 public operator policy + separate paired helpers")
    parser.add_argument("--trial2-xwayland-dri3-default", action="store_true",
                        help="only for a prepaired RTX trial: request Xwayland DRI3 after profile qualification")
    parser.add_argument("--trial2c-bg3-defaults", action="store_true",
                        help="only for --prepaired-trial --label trial2c: use the 14 historical BG3 trial defaults")
    parser.add_argument("--trial2c-attended-four", action="store_true",
                        help="use only pages, compression, DRI3 and regional draw in the Trial 2c preset")
    parser.add_argument("--matched-occlusion-bin", type=Path,
                        help="use three verified occlusion package binaries in the attended Trial 2c recipe")
    parser.add_argument("--trial2d-revert", choices=tuple(TRIAL2D_ARMS), action="append", default=[],
                        help="restore original defaults for one BG3 group on the matching prepaired trial label")
    parser.add_argument("--kernel-option", action="append", default=[], metavar="BROOK_NAME=ON|OFF")
    parser.add_argument("--variant", help="build subdirectory name (default derived from options)")
    parser.add_argument("--label", help="set tag/payload suffix (default unified-<variant>)")
    parser.add_argument("--out", type=Path, default=DEFAULT_OUT)
    parser.add_argument("--set", type=Path, help="set directory for readback (default: last assembled)")
    args = parser.parse_args()
    os.chdir(ROOT)
    config = config_from_args(args)
    phases = ["components", "abi", "assemble", "readback"] if "all" in args.phases else args.phases
    candidate = args.set
    for phase in phases:
        log("phase", phase, "variant", config["variant"])
        if phase == "components":
            phase_components(config)
        elif phase == "abi":
            phase_abi(config)
        elif phase == "assemble":
            candidate = phase_assemble(config, args.out)
        elif phase == "readback":
            if candidate is None:
                candidate = Path(json.loads(paths(config)["state"].read_text())["sets"][-1])
            phase_readback(config, candidate)
        elif phase == "gates":
            phase_gates(config)


if __name__ == "__main__":
    main()
