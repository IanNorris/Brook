#!/usr/bin/env python3
"""Host interop check: a private, temporary Mission Control against the RTX device code.

The device side is src/tests/rtx_pairing_host_peer: the real pairing worker,
kernel worker IPC/syscall dispatch and v3 bridge in one process, serving the
pairing listener and the suite-2 Command bridge on loopback. The MC side is
imported read-only from an MC checkout (DevicePairing, PairedRoutes, Relay and
the v3 client). Everything runs on 127.0.0.1 in a throwaway directory with a
fresh operator key. It never touches a live MC, a real device or real keys.

Run with a Python that has PyNaCl, e.g.
  python3 scripts/test_rtx_pairing_host_interop.py --mc ../mc-pairing-remove
"""
import argparse
import asyncio
import hashlib
import os
from pathlib import Path
import secrets
import shutil
import socket
import subprocess
import sys
import tempfile
import time

ROOT = Path(__file__).resolve().parent.parent
ADDRESS = "10.0.2.15"  # advertised (QEMU user-net style); mapped to loopback
KERNEL_SOURCES = (
    "src/kernel/src/debug_bridge_v3.cpp", "src/kernel/src/rtx_pairing_worker_ipc.cpp",
    "src/kernel/src/rtx_pairing_worker_syscall.cpp", "src/kernel/src/rtx_pairing_painter.cpp",
    "src/kernel/src/rtx_pairing_raster.cpp", "src/kernel/src/debug_pairing_sheet.cpp",
    "src/kernel/src/chrome_raster.cpp", "src/tests/rtx_pairing_host_peer/main.cpp",
)
C_SOURCES = (
    "src/third_party/qrcodegen/qrcodegen.c", "src/shared/update/bridge_v3.c",
    "src/third_party/monocypher/monocypher.c", "src/third_party/monocypher/monocypher-ed25519.c",
)
WORKER_SOURCES = (
    "tools/debug_pairing_worker.cpp", "tools/debug_pairing_crypto.cpp", "tools/debug_pairing_session.cpp",
    "tools/debug_pairing_controller.cpp", "tools/debug_pairing_transport.cpp", "tools/debug_pairing_store.cpp",
    "tools/rtx_pairing_recovery.cpp", "src/kernel/src/base45.cpp",
)


def build_peer(out, provider, compiler):
    out.mkdir(parents=True, exist_ok=True)
    include = next(provider.glob("source/boringssl-*/include"))
    words = (ROOT / "src/shared/update/debug_pairing_words.txt").read_text().splitlines()
    (out / "debug_pairing_words.inc").write_text(
        "inline constexpr const char* PairingWords[] = {\n" + "".join(f'    "{w}",\n' for w in words) + "};\n")
    cxx, cc = str(compiler / "clang++"), str(compiler / "clang")
    kernel = ["-DBROOK_HOST_TEST", "-DBROOK_RTX_PAIRING_RUNTIME=1", "-DBROOK_BRIDGE_V3=1",
              "-iquote", "src/kernel/src", "-iquote", "src/shared", "-iquote", "src/shared/inc_km",
              "-iquote", "src/third_party/monocypher", "-I", "src/third_party/monocypher",
              "-I", "src/third_party/qrcodegen", "-I", "src/tests/test_debug_bridge_v3_listener"]
    worker = ["-DBROOK_PAIRING_WORKER", "-DBROOK_PAIRING_WORKER_HOST_PEER", "-I", str(include), "-I", str(out),
              "-iquote", "src/kernel/src", "-iquote", "src/shared", "-iquote", "tools"]
    objects = []
    jobs = []
    for prefix, sources, command in (
            ("k", KERNEL_SOURCES, [cxx, "-std=gnu++17", "-O1", "-Wall", "-Wextra", "-Werror", *kernel]),
            ("c", C_SOURCES, [cc, "-O2", "-I", "src/third_party/monocypher", "-iquote", "src/shared"]),
            ("u", WORKER_SOURCES, [cxx, "-std=c++17", "-O1", "-Wall", "-Wextra", "-Werror", *worker])):
        for source in sources:
            obj = out / f"{prefix}_{Path(source).name}.o"
            objects.append(str(obj))
            jobs.append(subprocess.Popen([*command, "-c", source, "-o", str(obj)], cwd=ROOT))
            if len(jobs) >= 8:
                assert jobs.pop(0).wait() == 0, "peer compile failed"
    assert all(job.wait() == 0 for job in jobs), "peer compile failed"
    binary = out / "rtx-pairing-host-peer"
    subprocess.run([cxx, *objects, str(provider / "host-build/libcrypto.a"), "-pthread", "-o", str(binary)],
                   cwd=ROOT, check=True)
    return binary


def free_port():
    with socket.socket() as probe:
        probe.bind(("127.0.0.1", 0))
        return probe.getsockname()[1]


class Peer:
    """One device boot. Restarting the peer is a reboot: new boot ID, same disk."""

    def __init__(self, binary, root, command_port, pairing_port):
        env = {key: value for key, value in os.environ.items() if key not in ("WAYLAND_DISPLAY", "DISPLAY")}
        self.process = subprocess.Popen([str(binary), str(root), str(command_port), str(pairing_port)],
                                        stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=None,
                                        text=True, env=env)
        ready = self.process.stdout.readline().split()
        assert ready and ready[0] == "READY", ready
        self.boot = bytes.fromhex(ready[1].split("=", 1)[1])

    async def ask(self, line):
        def run():
            self.process.stdin.write(line + "\n")
            self.process.stdin.flush()
            while True:
                reply = self.process.stdout.readline()
                assert reply, "peer exited"
                if not reply.startswith("WORKER_EXIT") or line == "stop-worker":
                    return reply.rstrip("\n")
        return await asyncio.to_thread(run)

    def close(self):
        if self.process.poll() is None:
            self.process.stdin.write("quit\n")
            self.process.stdin.flush()
            self.process.wait(10)


def phase(state_root):
    data = (state_root / "brook/debug-pairing/rtx-state").read_bytes()
    return {1: "pending", 2: "confirmed", 3: "revoked"}[data[16]]


async def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--mc", type=Path, default=ROOT.parent / "mc-pairing-remove",
                        help="Mission Control checkout (read-only import)")
    parser.add_argument("--mc-helpers", type=Path,
                        default=ROOT.parent / "mc-device-pairing-6dec/build/proof",
                        help="directory holding the pinned mc-pairing-pake helper")
    parser.add_argument("--provider", type=Path,
                        default=ROOT.parent / "dell-debug-pairing/build/proof/provider")
    parser.add_argument("--compiler", type=Path,
                        default=Path("/nix/store/nhhpg2x93zqadsvj327pj9qrcgzdzm1d-clang-wrapper-18.1.8/bin"))
    parser.add_argument("--peer", type=Path, help="prebuilt rtx-pairing-host-peer")
    parser.add_argument("--build", type=Path, default=ROOT / "build/host-interop")
    args = parser.parse_args()

    sys.path[:0] = [str(args.mc / "tools/mission-control"), str(args.mc / "tools")]
    from bridge_relay import Relay
    from bridge_v3 import (COMMAND, DATA, END, BridgeV3BootMismatch, BridgeV3Error, create_operator_key,
                           open_bridge_v3, read_operator_key)
    from device_pairing import DevicePairing, PairedRoutes
    from device_pairing_wire import PairingError

    binary = args.peer or build_peer(args.build, args.provider.resolve(), args.compiler)
    command_port, pairing_port = free_port(), free_port()
    checks = []

    def check(name, condition):
        checks.append(name)
        print(("PASS " if condition else "FAIL ") + name, flush=True)
        if not condition:
            raise SystemExit(1)

    with tempfile.TemporaryDirectory(prefix="rtx-pairing-interop-") as temporary:
        work = Path(temporary)
        state_root, mc_dir = work / "device", work / "mc"
        state_root.mkdir(mode=0o755)
        mc_dir.mkdir(mode=0o700)
        key_path = mc_dir / "operator.seed"
        create_operator_key(key_path)
        key = read_operator_key(key_path)
        provider = args.mc_helpers / "mc-pairing-pake"
        local_provider = mc_dir / "mc-pairing-pake"
        shutil.copy2(provider, local_provider)
        local_provider.chmod(0o755)
        config = {"networks": ["10.0.2.0/24"], "ports": [1234], "keys": {"rtx": str(key_path)},
                  "provider": str(local_provider),
                  "provider_sha256": hashlib.sha256(local_provider.read_bytes()).hexdigest()}
        relay_config = {"agents": {}, "machines": {"rtx": {"command": ["192.0.2.99", 1234]}}}
        mapping = {(ADDRESS, 1238): pairing_port, (ADDRESS, 1234): command_port}

        async def connector(host, port):
            return await asyncio.open_connection("127.0.0.1", mapping[(host, port)])

        def mc():
            relay = Relay(relay_config)
            return relay, DevicePairing(config, mc_dir, relay, connector)


        def command(relay, boot, text="@41 bridge status\n"):
            """Run one suite-2 Command through MC's paired route and client."""
            host, port = relay.target("rtx", "rwx", "command")
            pin = bytes.fromhex(relay.paired_routes["rtx"])
            with socket.create_connection(("127.0.0.1", mapping[(host, port)]), timeout=5) as sock:
                connection = open_bridge_v3(sock, key, COMMAND, 1, boot, secrets.token_bytes(16), device_pin=pin)
                deadline = time.monotonic() + 5
                connection.send(DATA, text.encode(), deadline)
                connection.send(END, b"", deadline)
                reply = b""
                while True:
                    kind, plain = connection.receive(deadline)
                    if kind == END:
                        return reply.decode()
                    reply += plain

        def refused(relay, boot):
            try:
                command(relay, boot)
            except (BridgeV3Error, OSError, ValueError) as error:
                return type(error).__name__
            return None

        async def pair(peer, pairing, typed=False):
            code = (await peer.ask("pair")).split("\t")
            assert code[0] == "CODE", code
            _, qr, words, address, fingerprint = code
            body = ({"machine": "rtx", "address": address, "words": words} if typed
                    else {"machine": "rtx", "qr": qr})
            started = await pairing.start(("device", "interop"), body)
            check("MC verified the device fingerprint shown on the panel",
                  started["fingerprint"].replace("-", "") == fingerprint[:8])
            return await pairing.finish(("device", "interop"), started["attempt"], started["fingerprint"])

        peer = Peer(binary, state_root, command_port, pairing_port)
        try:
            relay, pairing = mc()
            check("cold boot: no paired route, no paired policy",
                  "rtx" not in relay.paired_routes and "active=0" in await peer.ask("status"))
            result = await pair(peer, pairing)
            boot_a = bytes.fromhex(result["boot_id"])
            check("QR pairing committed in MC with the device's boot", result["paired"] and boot_a == peer.boot)
            check("device record is durable Pending", phase(state_root) == "pending")
            check("paired Command works", '"host_peer":true' in command(relay, boot_a))
            check("Command survives the onboarding worker's exit",
                  (await peer.ask("stop-worker")).startswith("WORKER_EXIT") and
                  '"command":"bridge status"' in command(relay, boot_a))
            probe = await peer.ask("probe-wrong-boot")
            print("  " + probe)
            check("POLICY with a wrong boot is refused", probe == "PROBE wrong_boot_policy=-13")
            await peer.ask("stop-worker")

            # Reboot: new boot ID, same disk. Dormant until a local Confirm.
            peer.close()
            peer = Peer(binary, state_root, command_port, pairing_port)
            relay, pairing = mc()  # MC restart reloads the committed route
            boot_b = peer.boot
            # Dormant: no policy, so the device does not even sign a challenge.
            check("after reboot a stale boot pin gets nothing", refused(relay, boot_a) is not None)
            check("after reboot the record is dormant: Command refused", refused(relay, boot_b) is not None)
            restored = await peer.ask("restore")
            check("local Confirm of the exact identity restores the policy", restored.startswith("RESTORED"))
            check("restored record is Confirmed on disk", phase(state_root) == "confirmed")
            check("restored Command works with no new PAKE", '"host_peer":true' in command(relay, boot_b))
            check("stale boot pin is rejected by the signed challenge",
                  refused(relay, boot_a) == BridgeV3BootMismatch.__name__)

            # Unpair: device first (fail closed), then MC forgets the route.
            disabled = await peer.ask("disable")
            check("local disable revokes paired Command", disabled.startswith("DISABLED rc=0 active=0"))
            check("device record is a Revoked tombstone", phase(state_root) == "revoked")
            check("Command refused after unpair", refused(relay, boot_b) is not None)
            if hasattr(pairing, "forget"):
                check("MC forgets the paired route", pairing.forget("rtx")["forgotten"] and
                      "rtx" not in relay.paired_routes and
                      "rtx" not in PairedRoutes(mc_dir / "paired-routes.json").machines)
            else:
                print("SKIP MC route removal (this MC has no forget)")

            # Re-pair by the typed words after the unpair.
            if hasattr(pairing, "forget"):
                result = await pair(peer, pairing, typed=True)
                check("typed pairing after unpair", result["paired"] and phase(state_root) == "pending")
                check("Command works after re-pair", '"host_peer":true' in command(relay, boot_b))
                await peer.ask("stop-worker")
            peer.close()
            peer = Peer(binary, state_root, command_port, pairing_port)
            check("reboot after re-pair is dormant again", refused(relay, peer.boot) is not None)
            await peer.ask("disable")
            peer.close()
            peer = Peer(binary, state_root, command_port, pairing_port)
            relay, pairing = mc()
            try:
                pending = await peer.ask("restore")
            except AssertionError:
                pending = "exited"
            check("disable survives reboot: nothing to restore", not pending.startswith("RESTORED"))
            check("disable survives reboot: Command refused",
                  "rtx" not in relay.paired_routes or refused(relay, peer.boot) is not None)
        finally:
            peer.close()

        # A never-paired device, typed words first: MC sends a zero boot and pin.
        fresh_root, fresh_mc = work / "device2", work / "mc2"
        fresh_root.mkdir(mode=0o755)
        fresh_mc.mkdir(mode=0o700)
        mc_dir = fresh_mc
        peer = Peer(binary, fresh_root, command_port, pairing_port)
        try:
            relay, pairing = mc()
            check("fresh device: no route before pairing", "rtx" not in relay.paired_routes)
            result = await pair(peer, pairing, typed=True)
            check("typed pairing of a never-paired device", result["paired"] and phase(fresh_root) == "pending")
            check("Command after first typed pairing",
                  '"host_peer":true' in command(relay, bytes.fromhex(result["boot_id"])))
        finally:
            peer.close()
    print(f"host interop: {len(checks)} checks passed")


if __name__ == "__main__":
    asyncio.run(main())
