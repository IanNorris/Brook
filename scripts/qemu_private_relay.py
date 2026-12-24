"""A private Mission Control relay for one disposable QEMU guest.

The debug bridge refuses direct connections. A test therefore starts this relay
for its own guest on 127.0.0.1; it knows that guest's port and nothing else.
"""
import asyncio
import contextlib
import hashlib
import os
from pathlib import Path
import secrets
import ssl
import subprocess
import sys
import tempfile
from threading import Thread

ROOT = Path(__file__).resolve().parent.parent


@contextlib.contextmanager
def private_relay(guest_port):
    """An ephemeral Mission Control relay for this disposable guest only (the
    shared relay is never used, and nothing dials the guest directly)."""
    sys.path[:0] = [str(ROOT / 'tools/mission-control')]
    from bridge_relay import Relay
    from server import App, Store
    with tempfile.TemporaryDirectory(prefix='br-relay-') as scratch:
        root = Path(scratch)
        token = secrets.token_urlsafe(32)
        cert, key, bearer = (root / name for name in ('cert', 'key', 'bearer'))
        bearer.touch(mode=0o600)
        bearer.write_text(token)
        subprocess.run(['openssl', 'req', '-x509', '-newkey', 'rsa:2048', '-nodes', '-days', '1',
                        '-subj', '/CN=localhost', '-addext', 'subjectAltName=IP:127.0.0.1',
                        '-keyout', str(key), '-out', str(cert)], capture_output=True, check=True)
        tls = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
        tls.load_cert_chain(cert, key)
        key.unlink()
        app = App(Store(root / 'state.json'), secrets.token_urlsafe(32), root / 'page', root / 'media')
        app.relay = Relay({
            'agents': {'fixture': {'display_name': 'Disposable QEMU fixture', 'priority': 0,
                                   'bearer_sha256': hashlib.sha256(token.encode()).hexdigest()}},
            'machines': {'qemu-fixture': {'command': ['127.0.0.1', guest_port]}},
        })
        loop = asyncio.new_event_loop()
        Thread(target=loop.run_forever, daemon=True).start()

        async def listen():
            return await asyncio.start_server(app.handle, '127.0.0.1', 0, ssl=tls)

        server = asyncio.run_coroutine_threadsafe(listen(), loop).result(5)
        env = {'BROOK_MC_RELAY_URL': f'https://127.0.0.1:{server.sockets[0].getsockname()[1]}',
               'BROOK_MC_RELAY_CA': str(cert), 'BROOK_MC_RELAY_TOKEN_FILE': str(bearer),
               'BROOK_MC_RELAY_REQUIRED': '1', 'BROOK_MC_RELAY_CLASS': 'rwx',
               'MC_MACHINE': 'qemu-fixture', 'BROOK_MC_RELAY_SESSION': 'Disposable QEMU check'}
        saved = {k: os.environ.get(k) for k in env}
        os.environ.update(env)
        try:
            yield
        finally:
            for k, v in saved.items():
                if v is None:
                    os.environ.pop(k, None)
                else:
                    os.environ[k] = v
            server.close()
            loop.call_soon_threadsafe(loop.stop)
