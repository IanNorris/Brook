import unittest

from bridge_relay import RelayAgent, RelayLeases


class RelayLeasesTest(unittest.TestCase):
    def test_tpm_info_is_the_only_read_only_tpm_command(self):
        from relay_client import command_operation

        self.assertEqual(command_operation("bridge hardware tpm info"), "status")
        self.assertEqual(command_operation("bridge guard fixture bridge hardware tpm info"), "status")
        self.assertEqual(command_operation("bridge hardware tpm info unexpected"), "command")
        self.assertEqual(command_operation("bridge hardware tpm shutdown"), "command")

    def setUp(self):
        self.time = 0
        self.leases = RelayLeases(["rtx"], lambda: self.time)
        self.trial = RelayAgent("trial", "Trial", 1)
        self.background = RelayAgent("background", "Background", 0)
        self.coordinator = RelayAgent("coordinator", "Coordinator", 2)

    def request(self, agent, cls="rwx"):
        return self.leases.request("rtx", cls, agent, "fixture")

    def holder(self, cls="rwx"):
        return self.leases.snapshot()["rtx"][cls]["holder"]["agent"]

    def test_classes_own_separate_slots_and_ids_cannot_cross(self):
        write = self.request(self.trial)
        read = self.request(self.background, "ro")
        self.assertEqual(self.holder(), "trial")
        self.assertEqual(self.holder("ro"), "background")
        with self.assertRaises(PermissionError):
            self.leases.begin("rtx", "ro", self.trial, write.id)
        with self.assertRaises(PermissionError):
            self.leases.begin("rtx", "ro", self.coordinator, read.id)
        self.assertNotIn(read.id, str(self.leases.snapshot()))

    def test_release_drains_streams_then_prefers_priority(self):
        first = self.request(self.trial)
        self.leases.begin("rtx", "rwx", self.trial, first.id)
        self.request(self.background)
        self.request(self.coordinator)
        self.leases.release("rtx", "rwx", self.trial, first.id)
        self.assertEqual(self.holder(), "trial")
        with self.assertRaises(PermissionError):
            self.leases.begin("rtx", "rwx", self.trial, first.id)
        self.leases.end("rtx", "rwx", first)
        self.assertEqual(self.holder(), "coordinator")

    def test_aging_and_idle_expiry(self):
        first = self.request(self.trial)
        self.leases.begin("rtx", "rwx", self.trial, first.id)
        self.request(self.background)
        self.time = 1800
        self.request(self.coordinator)
        self.leases.end("rtx", "rwx", first)
        self.time += 601
        self.assertEqual(self.holder(), "background")

    def test_hard_expiration_fences_admission_until_stream_retires(self):
        first = self.request(self.trial)
        self.leases.begin("rtx", "rwx", self.trial, first.id)
        self.request(self.background)
        self.time = 4 * 3600
        with self.assertRaises(PermissionError):
            self.leases.renew("rtx", "rwx", self.trial, first.id)
        self.assertTrue(self.leases.snapshot()["rtx"]["rwx"]["holder"]["retiring"])
        self.leases.end("rtx", "rwx", first)
        self.assertEqual(self.holder(), "background")

    def test_requests_deduplicate_and_queue_can_be_cancelled(self):
        first = self.request(self.trial)
        waiting = self.request(self.background)
        self.assertIs(waiting, self.request(self.background))
        self.leases.release("rtx", "rwx", self.background, waiting.id)
        self.leases.release("rtx", "rwx", self.trial, first.id)
        slot = self.leases.snapshot()["rtx"]["rwx"]
        self.assertIsNone(slot["holder"])
        self.assertEqual(slot["queue"], [])

    def test_takeover_requires_privilege_and_drains_the_holder(self):
        first = self.request(self.trial)
        self.leases.begin("rtx", "rwx", self.trial, first.id)
        with self.assertRaises(PermissionError):
            self.leases.takeover("rtx", "rwx", self.background, "fixture", 0)
        replacement = self.leases.takeover("rtx", "rwx", self.coordinator, "fixture", 120)
        self.assertTrue(self.leases.retired("rtx", "rwx", first))
        self.assertIs(self.leases.holders["rtx", "rwx"], first)
        self.leases.end("rtx", "rwx", first)
        self.assertIs(self.leases.holders["rtx", "rwx"], replacement)


class ManagedClientTest(unittest.TestCase):
    def test_cutover_marker_blocks_missing_config_and_override_is_audited(self):
        import json
        import os
        from pathlib import Path
        import tempfile
        import sys
        from unittest.mock import patch

        sys.path.insert(0, str(Path(__file__).resolve().parent.parent))
        from relay_client import enabled, policy_directory, receiver_connection

        with tempfile.TemporaryDirectory() as directory, patch.dict(
            os.environ, {"XDG_CONFIG_HOME": directory}, clear=True
        ), patch("relay_client.socket.create_connection") as direct:
            policy_directory().mkdir()
            (policy_directory() / "relay-required").touch()
            with self.assertRaises(PermissionError):
                receiver_connection("unused", 1234, None, "0" * 32, "fetch")
            direct.assert_not_called()
            with patch.dict(os.environ, {"BROOK_MC_RELAY_URL": "https://relay.invalid"}):
                self.assertTrue(enabled())
                with patch("relay_client.RelayClient", side_effect=OSError("unavailable")):
                    with self.assertRaisesRegex(OSError, "unavailable"):
                        receiver_connection("unused", 1234, None, "0" * 32, "fetch")
                direct.assert_not_called()
                with patch.dict(os.environ, {"BROOK_MC_DIRECT_OVERRIDE": "incident 42"}):
                    self.assertFalse(enabled())
                    receiver_connection("unused", 1234, None, "0" * 32, "fetch")
            direct.assert_called_once()
            audit = Path(directory) / "brook" / "direct-access.jsonl"
            self.assertEqual(audit.stat().st_mode & 0o777, 0o600)
            entry = json.loads(audit.read_text())
            self.assertEqual(entry["operation"], "fetch")
            self.assertEqual(entry["reason"], "incident 42")
            self.assertNotIn("unused", entry.values())


class RelayTransportTest(unittest.IsolatedAsyncioTestCase):
    async def test_tls_admission_and_wire_byte_accounting(self):
        import asyncio
        from contextlib import AsyncExitStack
        import hashlib
        import json
        import os
        from pathlib import Path
        import secrets
        import ssl
        import subprocess
        import sys
        import tempfile
        from unittest.mock import patch

        from bridge_relay import Relay
        from server import App, Store

        tools_dir = str(Path(__file__).resolve().parent.parent)
        with patch.object(sys, "path", [tools_dir, *sys.path]):
            from relay_client import RelayClient

        token = secrets.token_urlsafe(32)
        payload = secrets.token_bytes(180_000)
        connects = 0

        async def guest(reader, writer):
            nonlocal connects
            connects += 1
            received = await reader.readexactly(len(payload))
            writer.write(received)
            await writer.drain()
            writer.close()

        async def portable_guest(reader, writer):
            head = await reader.readuntil(b"\r\n\r\n")
            headers = dict(line.split(b": ", 1) for line in head.split(b"\r\n")[1:-2])
            request = json.loads(await reader.readexactly(int(headers[b"Content-Length"])))
            body = json.dumps({"result": {"generation": 1, **request}}).encode()
            writer.write(b"HTTP/1.1 200 OK\r\nContent-Length: " + str(len(body)).encode()
                         + b"\r\nConnection: close\r\n\r\n" + body)
            await writer.drain()
            writer.close()

        async with AsyncExitStack() as stack:
            backend = await stack.enter_async_context(await asyncio.start_server(guest, "127.0.0.1", 0))
            portable = await stack.enter_async_context(
                await asyncio.start_server(portable_guest, "127.0.0.1", 0))

            with tempfile.TemporaryDirectory() as directory:
                root = Path(directory)
                cert, key, bearer = root / "cert.pem", root / "key.pem", root / "bearer"
                bearer.write_text(token)
                subprocess.run(
                    ["openssl", "req", "-x509", "-newkey", "rsa:2048", "-nodes", "-days", "1",
                     "-subj", "/CN=localhost", "-addext", "subjectAltName=IP:127.0.0.1",
                     "-keyout", str(key), "-out", str(cert)],
                    check=True, capture_output=True,
                )
                ctx = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
                ctx.load_cert_chain(cert, key)
                descriptor = root / "portable.json"
                descriptor.write_text(json.dumps({
                    "url": f"http://127.0.0.1:{portable.sockets[0].getsockname()[1]}/control",
                    "token": secrets.token_urlsafe(32),
                }))
                device = secrets.token_urlsafe(32)
                app = App(Store(root / "state.json"), "board-token", root / "page", root / "media")
                app.devices["desktop"] = {"hash": hashlib.sha256(device.encode()).hexdigest()}

                app.relay = Relay({
                    "agents": {"observer": {"display_name": "Observer", "priority": 0,
                                            "bearer_sha256": hashlib.sha256(token.encode()).hexdigest()}},
                    "machines": {"dev": {"command": ["127.0.0.1", backend.sockets[0].getsockname()[1]]}},
                    "vm_registries": {"qemu": str(root / "registry")},
                    "portable_descriptors": {"portable": str(descriptor)},
                    "robot_devices": {"desktop": "dev"},
                })
                async with await asyncio.start_server(app.handle, "127.0.0.1", 0, ssl=ctx) as front:
                    env = {"BROOK_MC_RELAY_URL": f"https://127.0.0.1:{front.sockets[0].getsockname()[1]}",
                           "BROOK_MC_RELAY_CA": str(cert), "BROOK_MC_RELAY_TOKEN_FILE": str(bearer)}
                    with patch.dict(os.environ, env):
                        client = RelayClient("dev", "Test relay", "ro")
                        with patch.object(client, "token", secrets.token_urlsafe(32)):
                            with self.assertRaisesRegex(OSError, "HTTP 403"):
                                await asyncio.to_thread(client.lease)
                        with self.assertRaisesRegex(OSError, "HTTP 403"):
                            await asyncio.to_thread(client.connect, "power", 5)
                        self.assertEqual(connects, 0)

                        def roundtrip():
                            with client.connect("status", 5) as sock:
                                sock.sendall(payload)
                                received = bytearray()
                                while len(received) < len(payload):
                                    chunk = sock.recv(65536)
                                    if not chunk:
                                        break
                                    received.extend(chunk)
                                return received

                        self.assertEqual(await asyncio.to_thread(roundtrip), payload)
                        for _ in range(100):
                            if app.activity.get("dev"):
                                break
                            await asyncio.sleep(0.01)
                        row = app.activity["dev"][-1]
                        self.assertEqual(row["source"], "relay")
                        self.assertEqual(row["from_guest"], len(payload))
                        self.assertEqual(row["to_guest"], len(payload))
                        self.assertEqual(row["guest_outcome"], "unknown")
                        self.assertNotIn(token, str(row))
                        self.assertEqual(connects, 1)
                        feed = await asyncio.to_thread(client.robot_status)
                        self.assertEqual(feed["recent"][-1]["from_guest"], len(payload))
                        self.assertNotIn("lease_id", str(feed))
                        vm = RelayClient("qemu", "VM lifecycle check", "ro")
                        result = await asyncio.to_thread(vm.vm_operation, "vm_sessions", {})
                        self.assertFalse(result["isError"], result)
                        with self.assertRaisesRegex(OSError, "HTTP 403"):
                            await asyncio.to_thread(vm.vm_operation, "vm_start", {})
                        with self.assertRaisesRegex(OSError, "HTTP 400"):
                            await asyncio.to_thread(vm.vm_operation, "vm_unrecognized", {})
                        self.assertEqual(app.activity["qemu"][-1]["guest_outcome"], "completed")
                        self.assertFalse((root / "registry").exists())
                        status, visible = await app.relay_robot("dev", {"x-mc-device": device})
                        self.assertEqual(status, 200)
                        self.assertEqual(visible["recent"], feed["recent"])
                        from server import HttpError
                        with self.assertRaises(HttpError):
                            await app.relay_robot("qemu", {"x-mc-device": device})
                        portable_client = RelayClient("portable", "Portable VM", "ro")
                        result = await asyncio.to_thread(portable_client.vm_operation, "portable_status", {})
                        self.assertEqual(json.loads(result["content"][0]["text"]),
                                         {"generation": 1, "action": "status"})
                        with self.assertRaisesRegex(OSError, "HTTP 403"):
                            await asyncio.to_thread(portable_client.vm_operation, "portable_restart",
                                                    {"generation": 1})




if __name__ == "__main__":
    unittest.main()
