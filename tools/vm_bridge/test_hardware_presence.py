import os
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest
from unittest.mock import patch

from guest_transport import validate_commands
from hardware import Hardware, HardwareBootChanged
from test_hardware import Endpoint


class HardwarePresenceTests(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory()
        self.addCleanup(self.temp.cleanup)
        self.hardware = Hardware(Path(self.temp.name) / 'registry')
        self.boot = 'a' * 32
        self.caps = {'boot_id': self.boot, 'boot_guard': True, 'hardware_api': 1, 'presence_named_api': 1}
        self.commands = []

    def attach(self, **kwargs):
        with patch.object(self.hardware, 'probe_v3', return_value=('fixture.seed', self.caps)):
            return self.hardware.attach('127.0.0.1', name='Fixture display check', machine='rtx',
                                        agent='fixture-agent', **kwargs)['session']

    def exchange(self, data, commands, timeout, *args):
        validate_commands(commands)
        self.assertEqual(data['guest_boot_id'], self.boot)
        self.commands.extend(commands)
        for command in commands:
            if command.startswith('bridge presence '):
                yield_reply = {'presence_named_api': 1}
            elif 'bridge presence beat ' in command:
                yield_reply = {'presence_api': 1, 'state': 'connected'}
            else:
                yield_reply = {'reply': 'ok'}
            yield yield_reply

    def fixture_exchange(self, *args):
        return list(self.exchange(*args))

    def test_named_lease_labels_operation_without_command_contents(self):
        session = self.attach()
        with patch.dict(os.environ, {'BROOK_BRIDGE_AGENT_NAME': 'Fixture Name Beyond 20\nCharacters',
                                     'BROOK_BRIDGE_HEARTBEAT': '1'}), \
             patch.object(self.hardware, '_exchange', side_effect=self.fixture_exchange):
            self.assertEqual(self.hardware.command(session, 'debug fixture payload'), {'reply': 'ok'})
        active, command, finish = self.commands
        prefix, verb, action, interval, target, operation, display, machine, name, step = active.split()
        self.assertEqual((prefix, verb, action, interval, target), ('bridge', 'presence', 'active', '10', session))
        self.assertRegex(operation, r'^[a-f0-9]{32}$')
        self.assertEqual(bytes.fromhex(display).decode(), 'Fixture Name Beyo...')
        self.assertEqual(bytes.fromhex(machine).decode(), 'rtx')
        self.assertEqual(bytes.fromhex(name).decode(), 'Fixture display...')
        self.assertEqual(bytes.fromhex(step).decode(), 'Debug command')
        self.assertEqual(command, f'bridge guard {self.boot} debug fixture payload')
        self.assertEqual(finish, f'bridge presence finish {session} {operation} ok')

    def test_job_staging_keeps_single_operation_across_packets(self):
        session = self.attach()
        data = self.hardware.load_session(session)

        def upload(*_):
            self.hardware.guest(data, f'bridge job begin {"b" * 32} 64 {self.boot}')
            self.hardware.guest(data, f'bridge job commit {"b" * 32} {self.boot}')
            return {'state': 'unknown', 'error': 'fixture acknowledgement lost'}

        with patch.dict(os.environ, {'BROOK_BRIDGE_HEARTBEAT': '1'}), \
             patch.object(self.hardware, '_exchange', side_effect=self.fixture_exchange), \
             patch.object(self.hardware.jobs, 'upload', side_effect=upload):
            self.hardware.jobs.upload_with_presence(session, Path('unused'), b'')
        active, begin, commit, finish = self.commands
        self.assertTrue(begin.startswith('bridge job begin'))
        self.assertTrue(commit.startswith('bridge job commit'))
        self.assertEqual(bytes.fromhex(active.split()[-1]).decode(), 'Stage guest job')
        self.assertEqual(finish, f'bridge presence finish {session} {active.split()[5]} failed')

    def test_disabled_and_invalid_commands_do_not_send_telemetry(self):
        session = self.attach()
        with patch.object(self.hardware, '_exchange', side_effect=self.fixture_exchange):
            with patch.dict(os.environ, {'BROOK_BRIDGE_HEARTBEAT': '0'}):
                self.hardware.command(session, 'status')
            with self.assertRaises(ValueError):
                self.hardware.command(session, 'invalid\ncommand')
        self.assertEqual(self.commands, [f'bridge guard {self.boot} status'])

    def test_legacy_beat_and_unsupported_guest_preserve_main_request(self):
        self.caps.pop('presence_named_api')
        session = self.attach()
        for response in ({'reply': 'unsupported'}, {'presence_api': 1}, TimeoutError('lost beat')):
            self.commands.clear()
            with patch.dict(os.environ, {'BROOK_BRIDGE_HEARTBEAT': '1'}), \
                 patch.object(self.hardware, '_exchange', side_effect=self.fixture_exchange), \
                 patch.object(self.hardware, 'send_presence', side_effect=response if isinstance(
                     response, Exception) else None, return_value=response) as send:
                self.assertEqual(self.hardware.command(session, 'status'), {'reply': 'ok'})
            send.assert_called_once_with(session, 'bridge presence beat 10', False)
            self.assertEqual(self.commands, [f'bridge guard {self.boot} status'])

    def test_stale_boot_rejects_main_request_without_retry(self):
        session = self.attach()
        with patch.dict(os.environ, {'BROOK_BRIDGE_HEARTBEAT': '1'}), \
             patch.object(self.hardware, '_exchange', side_effect=HardwareBootChanged('Stale guest boot')) as wire:
            with self.assertRaises(HardwareBootChanged):
                self.hardware.command(session, 'status')
        self.assertEqual(wire.call_count, 2)
        self.assertIn('bridge presence active', wire.call_args_list[0].args[1][0])
        self.assertEqual(wire.call_args_list[1].args[1], [f'bridge guard {self.boot} status'])

    def test_named_detach_leaves_only_its_session(self):
        session = self.attach()
        with patch.object(self.hardware, '_exchange', side_effect=self.fixture_exchange):
            result = self.hardware.detach(session)
        self.assertEqual(self.commands, [f'bridge presence leave {session}'])
        self.assertEqual(result['guest_presence'], 'hidden')
        with self.assertRaisesRegex(RuntimeError, 'detached'):
            self.hardware.load_session(session)


class CliPresenceTests(unittest.TestCase):
    def test_cli_beat_and_opt_out(self):
        with tempfile.TemporaryDirectory() as registry:
            endpoint = Endpoint()
            try:
                hardware = Hardware(registry)
                session = hardware.attach('127.0.0.1', endpoint.port, auth_mode='legacy')['session']
                server = Path(__file__).with_name('server.py')
                args = [sys.executable, str(server), '--call', 'hw_command', '--arguments',
                        '{"session":"' + session + '","command":"uptime"}']
                env = dict(os.environ, BROOK_HARDWARE_REGISTRY=registry, BROOK_BRIDGE_HEARTBEAT='1')
                at = len(endpoint.commands)
                subprocess.run(args, env=env, check=True, capture_output=True, timeout=10)
                guarded = f'bridge guard {endpoint.epoch} '
                self.assertEqual(endpoint.commands[at:], [guarded + 'bridge presence beat 10', guarded + 'uptime'])
                at = len(endpoint.commands)
                subprocess.run(args + ['--no-presence'], env=env, check=True, capture_output=True, timeout=10)
                self.assertEqual(endpoint.commands[at:], [guarded + 'uptime'])
            finally:
                endpoint.close()
