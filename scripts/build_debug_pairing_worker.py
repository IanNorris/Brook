#!/usr/bin/env python3
"""Build the Brook-only static pairing worker from the pinned provider cache."""
import argparse
import hashlib
import subprocess
import tempfile
from pathlib import Path

PROVIDER_REVISION = "33cc43e307e3c60cc2fe31a4623596ba34cab2d1"
PROVIDER_SHA256 = "842d443d21a45221a3e8a859bf01d58258765ec2e037059a96d84a4e8811250c"
WORDS_SHA256 = "2f5eed53a4727b4bf8880d8f3f199efc90e58503646d9ff8eff3a2ed3b24dbda"
SOURCES = ("tools/debug_pairing_worker.cpp", "tools/debug_pairing_crypto.cpp",
           "tools/debug_pairing_worker_entropy.cpp", "tools/debug_pairing_session.cpp",
           "tools/debug_pairing_controller.cpp", "tools/debug_pairing_transport.cpp",
           "tools/debug_pairing_store.cpp", "tools/rtx_pairing_recovery.cpp",
           "src/kernel/src/base45.cpp")
# The generic (Dell) worker speaks protocol v1 to the generic kernel and has
# no RTX recovery envelope. It is BRKPAIR.ELF on the Dell's installed /nix.
GENERIC_SOURCES = ("tools/generic_pairing_worker.cpp", *SOURCES[1:7], "src/kernel/src/base45.cpp")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--provider", type=Path, required=True)
    parser.add_argument("--compiler", type=Path, required=True)
    parser.add_argument("--output", type=Path, required=True)
    parser.add_argument("--generic", action="store_true",
                        help="build the generic (Dell) protocol-v1 worker instead of the RTX worker")
    args = parser.parse_args()
    root = Path(__file__).resolve().parent.parent
    provider = args.provider.resolve(strict=True)
    library = provider / "musl-build/libcrypto.a"
    include = provider / "source" / ("boringssl-" + PROVIDER_REVISION) / "include"
    words = (root / "src/shared/update/debug_pairing_words.txt").read_bytes()
    if hashlib.sha256(words).hexdigest() != WORDS_SHA256:
        parser.error("pairing word list digest mismatch")
    word_names = words.decode("ascii").splitlines()
    if len(word_names) != 2048 or not all(word.isalpha() and word.islower() for word in word_names):
        parser.error("unexpected pairing word list")
    if hashlib.file_digest(library.open("rb"), "sha256").hexdigest() != PROVIDER_SHA256:
        parser.error("static provider archive digest mismatch")
    output = args.output.absolute()
    if output.exists() or output.is_symlink():
        parser.error("output already exists")
    with tempfile.TemporaryDirectory(prefix="brook-pairing-") as temporary:
        stage = Path(temporary)
        generated = stage / "debug_pairing_words.inc"
        generated.write_text("inline constexpr const char* PairingWords[] = {\n"
                             + "".join(f'    "{word}",\n' for word in word_names)
                             + "};\n", encoding="ascii")
        result = stage / "BRKPAIR.ELF"
        subprocess.run([str(args.compiler.absolute()), "-static", "-std=c++17", "-Os",
                        "-s", "-Wall", "-Wextra", "-Werror", "-pthread", "-DBROOK_PAIRING_WORKER",
                        "-ffunction-sections", "-fdata-sections", "-Wl,--gc-sections,--wrap=RAND_bytes",
                        "-I", str(include), "-I", str(stage), "-iquote", "src/kernel/src",
                        "-iquote", "src/shared", *(GENERIC_SOURCES if args.generic else SOURCES), str(library), "-o", str(result)],
                       cwd=root, check=True)
        payload = result.read_bytes()
        if not 0 < len(payload) <= 2 * 1024 * 1024:
            parser.error("worker binary exceeds checked-launch limit")
        with output.open("xb") as fd:
            fd.write(payload)
        output.chmod(0o755)
        print(hashlib.sha256(payload).hexdigest(), len(payload), str(output))


if __name__ == "__main__":
    main()
