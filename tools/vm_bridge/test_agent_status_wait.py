"""Host contract checks. Guest wait/input behavior lives in test_agent_status_wait."""
from contextlib import contextmanager, redirect_stdout
import errno
import io
import json
from pathlib import Path
import sys
import tempfile
import unittest
from unittest.mock import patch

from hardware import Hardware, HardwareBootChanged


class AgentWaitTests(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory()
        self.addCleanup(self.temp.cleanup)
        self.hardware = Hardware(Path(self.temp.name) / 'registry')
        self.status = 'a' * 32
        self.session = 'b' * 32
        self.data = {'auth_mode': 'v3', 'operator_key_file': '/fixture/operator.seed'}
        self.reply = {'agent_status_api': 1, 'id': self.status, 'errno': 0,
                      'wait_result': 'event', 'event_cursor': 9, 'events': ['pause']}
        @contextmanager
        def locked(_session):
            self.assertEqual(_session, self.session)
            yield self.data
        self.addCleanup(patch.stopall)
        patch.object(self.hardware, 'session_lock', locked).start()
        self.guest = patch.object(self.hardware, 'guest', return_value=self.reply).start()

    def test_one_request_uses_timeout_filter_and_cursor(self):
        result = self.hardware.agent_status_wait(self.session, self.status, 1.001, ['pause', 'pause', 'message'], 8)
        self.assertEqual(result, self.reply)
        self.guest.assert_called_once_with(self.data,
            'bridge hardware agent-status wait ' + self.status + ' 1001 3 8', timeout=9.001)

    def test_timeout_and_inactive_are_terminal(self):
        for reason in ('timeout', 'inactive'):
            self.reply['wait_result'] = reason
            self.assertEqual(self.hardware.agent_status_wait(self.session, self.status, 0)['wait_result'], reason)
        self.assertEqual(self.guest.call_count, 2)

    def test_no_retry_after_uncertain_delivery_or_boot_change(self):
        for error in (TimeoutError('lost reply'), HardwareBootChanged('changed')):
            self.guest.reset_mock()
            self.guest.side_effect = error
            with self.assertRaises(type(error)):
                self.hardware.agent_status_wait(self.session, self.status)
            self.assertEqual(self.guest.call_count, 1)

    def test_bad_input_never_enters_guest(self):
        for kwargs in ({'timeout_s': -1}, {'timeout_s': 61}, {'timeout_s': True}, {'timeout_s': float('nan')},
                       {'timeout_s': float('inf')}, {'since': -1}, {'since': 2**32}, {'since': True},
                       {'events': []}, {'events': 'pause'}, {'events': ['other']}, {'status_id': '../x'}):
            args = dict(status_id=self.status, **{k: v for k, v in kwargs.items() if k != 'status_id'})
            if 'status_id' in kwargs:
                args['status_id'] = kwargs['status_id']
            with self.assertRaises(ValueError):
                self.hardware.agent_status_wait(self.session, **args)
        self.guest.assert_not_called()

    def test_auth_and_reply_checks(self):
        self.data['auth_mode'] = 'legacy'
        with self.assertRaises(ValueError):
            self.hardware.agent_status_wait(self.session, self.status)
        self.guest.assert_not_called()
        self.data['auth_mode'] = 'v3'
        for response in ({'agent_status_error': 'Authenticated operator required'},
                         dict(self.reply, id='c' * 32), dict(self.reply, wait_result='unknown')):
            self.guest.return_value = response
            with self.assertRaises(RuntimeError):
                self.hardware.agent_status_wait(self.session, self.status)
        self.guest.return_value = dict(self.reply, errno=errno.ENOENT)
        with self.assertRaises(OSError) as raised:
            self.hardware.agent_status_wait(self.session, self.status)
        self.assertEqual(raised.exception.errno, errno.ENOENT)

    def test_stable_id_survives_new_runner_and_session(self):
        seed = Path(self.temp.name) / 'operator.seed'
        seed.write_bytes(bytes(range(32)))
        seed.chmod(0o600)
        data = {'auth_mode': 'v3', 'operator_key_file': str(seed)}
        restarted = Hardware(Path(self.temp.name) / 'registry')
        with patch.object(self.hardware, 'load_session', return_value=data), \
             patch.object(restarted, 'load_session', return_value=data):
            identity = self.hardware.agent_status_id(self.session)
            self.assertEqual(identity, restarted.agent_status_id('c' * 32))
            self.assertRegex(identity['id'], r'^[a-f0-9]{32}$')
            self.reply['id'] = identity['id']
            self.hardware.agent_status_wait(self.session, timeout_s=0)
            self.assertIn(identity['id'], self.guest.call_args.args[1])
            seed.write_bytes(bytes(reversed(range(32))))
            self.assertNotEqual(identity, restarted.agent_status_id(self.session))

    def test_cli_wait_uses_recovered_id_and_single_wait(self):
        sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
        import agent_status
        for reason, exit_code in (('event', 0), ('timeout', 2), ('inactive', 3)):
            self.reply['wait_result'] = reason
            output = io.StringIO()
            with patch.object(agent_status, 'Hardware', return_value=self.hardware) as factory, \
                 patch.object(self.hardware, 'agent_status_id', return_value={'id': self.status}), \
                 patch.object(sys, 'argv', ['agent_status', '--session', self.session, 'wait', '--timeout', '1', '--since', '8']), \
                 redirect_stdout(output):
                factory.AGENT_EVENTS = Hardware.AGENT_EVENTS
                self.assertEqual(agent_status.main(), exit_code)
            self.assertEqual(json.loads(output.getvalue()), self.reply)
        self.assertEqual(self.guest.call_count, 3)

    def test_legacy_prompt_wait_keeps_600_second_budget(self):
        sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
        import agent_status
        with patch.object(agent_status, 'Hardware', return_value=self.hardware) as factory, \
             patch.object(agent_status, 'wait_for', return_value={'result': 'done'}) as wait, \
             patch.object(sys, 'argv', ['agent_status', '--session', self.session, '--id', self.status,
                                       'wait', '7', '--timeout', '600']), redirect_stdout(io.StringIO()):
            factory.AGENT_EVENTS = Hardware.AGENT_EVENTS
            self.assertEqual(agent_status.main(), 0)
            self.assertEqual(wait.call_args.args[1:], (7, 600))
        with self.assertRaisesRegex(RuntimeError, 'requires a guest'):
            agent_status.wait_for(lambda _op: {'prompt_id': 7}, 7, 600)


if __name__ == '__main__':
    unittest.main()
