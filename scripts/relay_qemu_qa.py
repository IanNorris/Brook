"""Integration check for a disposable guarded QEMU bridge and local TLS relay."""

import asyncio
import hashlib
import json
import os
from pathlib import Path
import secrets
import ssl
import subprocess
import sys
from threading import Thread
from unittest.mock import patch


def run(output, command_port, bulk_port, operator, expected_boot):
    root = Path(__file__).resolve().parents[1]
    sys.path[:0] = [str(root / 'tools/mission-control'), str(root / 'tools/vm_bridge')]
    from bridge_relay import Relay
    from server import App, Store
    from hardware import Hardware
    from relay_client import RelayClient
    from hardware_bulk_workflow import BulkRun

    output.mkdir(mode=0o700)
    cert, key, bearer = (output / name for name in ('tls.pem', 'tls.key', 'token'))
    token = secrets.token_urlsafe(32)
    bearer.write_text(token, encoding='ascii')
    bearer.chmod(0o600)
    subprocess.run(['openssl', 'req', '-x509', '-newkey', 'rsa:2048', '-nodes', '-days', '1',
                    '-subj', '/CN=localhost', '-addext', 'subjectAltName=IP:127.0.0.1',
                    '-keyout', str(key), '-out', str(cert)], capture_output=True, check=True)
    tls = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
    tls.load_cert_chain(cert, key)
    key.unlink()

    app = App(Store(output / 'state.json'), secrets.token_urlsafe(32), output / 'page', output / 'media')
    app.relay = Relay({
        'agents': {'fixture': {'display_name': 'QEMU fixture', 'priority': 0,
                               'bearer_sha256': hashlib.sha256(token.encode()).hexdigest()}},
        'machines': {'qemu': {'command': ['127.0.0.1', command_port],
                              'bulk': ['127.0.0.1', bulk_port]}},
        'vm_registries': {'qemu-lifecycle': str(output.resolve() / 'vm-registry')},
    })
    loop = asyncio.new_event_loop()
    thread = Thread(target=loop.run_forever, daemon=True)
    thread.start()

    async def listener():
        return await asyncio.start_server(app.handle, '127.0.0.1', 0, ssl=tls)

    server = None
    try:
        server = asyncio.run_coroutine_threadsafe(listener(), loop).result(5)
        port = server.sockets[0].getsockname()[1]
        env = {'BROOK_MC_RELAY_URL': f'https://127.0.0.1:{port}',
               'BROOK_MC_RELAY_CA': str(cert), 'BROOK_MC_RELAY_TOKEN_FILE': str(bearer),
               'MC_MACHINE': 'qemu', 'BROOK_MC_RELAY_CLASS': 'rwx',
               'BROOK_MC_RELAY_REQUIRED': '1'}
        # The caller address is deliberately unusable. A direct bypass would
        # fail. Only the broker configuration knows the QEMU forwarded ports.
        bridge = Hardware(output / 'registry')
        fixture = output / 'payload.bin'
        payload_bytes = 256 * 1024 + 17
        fixture.write_bytes(secrets.token_bytes(payload_bytes))
        expected_hash = hashlib.sha256(fixture.read_bytes()).hexdigest()
        with patch.dict(os.environ, env):
            attach = bridge.attach('127.0.0.1', 1, operator_key_file=operator)
            session = attach['session']
            if attach['guest_boot_id'] != expected_boot or attach['auth_mode'] != 'v3':
                raise RuntimeError('relay did not discover the expected authenticated QEMU boot')
            with patch.dict(os.environ, {'BROOK_MC_RELAY_CLASS': 'ro'}):
                doctor = bridge.doctor(session)
                if not doctor.get('identity_matches'):
                    raise RuntimeError('RO broker doctor did not verify the QEMU guest boot')
                ro = RelayClient('qemu-lifecycle', 'VM lifecycle smoke', 'ro')
                lifecycle = ro.vm_operation('vm_sessions', {})
                if lifecycle['isError']:
                    raise RuntimeError('typed VM lifecycle smoke failed')
            logs = bridge.command(session, 'bridge hardware logs 0 1')
            if 'lines' not in logs:
                raise RuntimeError('relayed v3 command did not return protected guest logs')
            put = BulkRun(bridge, output / 'put').execute(session, None, 'put', source=fixture, port=1)
            get = BulkRun(bridge, output / 'get').execute(
                session, None, 'get', artifact_id=put['transaction_id'], port=1)
        if any(r['transfer']['sha256'] != expected_hash for r in (put, get)):
            raise RuntimeError('relay changed binary transfer hashes')
        if hashlib.sha256(Path(get['artifact_path']).read_bytes()).hexdigest() != expected_hash:
            raise RuntimeError('relayed bulk artifact differs on the host')

        async def collect():
            for _ in range(100):
                rows = [row for row in app.activity.get('qemu', ()) if row.get('source') == 'relay']
                scoped = [row for row in rows if row.get('declared_boot_id') == expected_boot]
                matches = (
                    any(r['op'] == 'status' and r['declared_boot_id'] is None for r in rows),
                    any(r['op'] == 'logs' and r['from_guest'] > 0 for r in scoped),
                    any(r['op'] == 'upload' and r['to_guest'] > payload_bytes for r in scoped),
                    any(r['op'] == 'fetch' and r['from_guest'] > payload_bytes for r in scoped),
                )
                if all(matches):
                    return rows
                await asyncio.sleep(.02)
            raise RuntimeError('relay did not publish the QEMU operation receipts')

        rows = asyncio.run_coroutine_threadsafe(collect(), loop).result(5)
        with patch.dict(os.environ, env):
            robot = RelayClient().robot_status()
        if not any(row['op'] == 'fetch' for row in robot['recent']):
            raise RuntimeError('robot feed did not show the relayed fetch')
        if any(row.get('guest_outcome') != 'unknown' for row in rows):
            raise RuntimeError('opaque relay misrepresented a transport result as a guest receipt')
        if token in json.dumps(rows):
            raise RuntimeError('relay exposed its credential in the activity feed')
        receipt = {'boot': expected_boot, 'bytes': payload_bytes,
                   'sha256': expected_hash, 'activity': rows,
                   'doctor': doctor['probe_stage'], 'typed_vm': lifecycle, 'robot': robot}
        (output / 'verdict.json').write_text(json.dumps(receipt, indent=2) + '\n')
        print('GUARD_BRIDGE_RELAY_QEMU_PASS', flush=True)
    finally:
        if server is not None:
            async def close_server():
                server.close()
                await server.wait_closed()
            asyncio.run_coroutine_threadsafe(close_server(), loop).result(5)
        loop.call_soon_threadsafe(loop.stop)
        thread.join(5)
        loop.close()
        bearer.unlink(missing_ok=True)
