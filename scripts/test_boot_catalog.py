"""Boot catalog host protocol tests using authenticated job fixtures."""

import hashlib
import json
import tempfile
import unittest
from pathlib import Path
from unittest.mock import Mock, patch

from boot_catalog import manage
from boot_catalog_sequence import execute_sequence
import rtx_smoke_update as rtx
from rtx_smoke_update import JobWaitExpired, Run
from boot_catalog_protocol import Catalog, HELPERS, validate_dell_metadata


def slot(number):
    return {
        'id': f'{number:016x}', 'name': f'set-{number}', 'tag': '', 'commit': '',
        'build_time': None, 'verified_date': None, 'verified_order': 0, 'pinned': False,
        'kernel_sha256': 'a' * 64, 'initrd_sha256': 'b' * 64,
    }


class FakeRun(Run):
    def __init__(self, output=None, *, platform='rtx'):
        super().__init__(None, output)
        self.platform = platform
        self.records = [slot(i) for i in range(1, 13)]
        self.activation = slot(4)
        self.active = slot(1)['id']
        self.running = self.active
        self.new_running = self.activation['id']
        self.initrd_sha = 'b' * 64
        self.no_op = False
        self.fault = None
        self.calls = []
        self.restarts = []

    def slot_session(self, session, mutate=False):
        return {'guest_boot_id': ('b' if session == 'new' else 'a') * 32,
                'operator_key_file': 'operator-key'}

    def payload_id(self, session):
        return self.activation['name']

    def restart(self, session, data, operator_file, boot, timeout, reason):
        self.restarts.append((session, operator_file, boot, timeout, reason))
        self.running = self.new_running
        return {'session': 'new', 'guest_boot_id': 'b' * 32,
                'guest': {'initrd_sha256': self.initrd_sha}}

    def job(self, session, argv, *, name):
        helper, flag, action, *args = argv
        self.calls.append((session, action, args))
        assert (helper, flag) == (HELPERS[self.platform], '--catalog')
        response = {'state': 'completed', 'exit': {'code': 0}, 'session': session,
                    'guest_boot_id': self.slot_session(session)['guest_boot_id'],
                    'operation_id': 'job-id', 'stdout': {'eof': True}}
        if action == 'list':
            offset, generation = map(int, args)
            assert generation == (5 if offset else 0)
            rows = self.records[offset:offset + 8]
            payload = {'platform': self.platform, 'generation': 6 if offset and self.fault == 'changed' else 5,
                       'active': self.active, 'running': self.running, 'free_bytes': 700000000,
                       'space_warning': False, 'next': offset + 8 if offset + 8 < len(self.records) else None,
                       'slots': rows}
            if self.fault == 'cursor':
                payload['next'] += 1
            prefix = 'BOOT_CATALOG'
        else:
            payload = {'action': action, 'id': self.active if action != 'migrate' else None,
                       'restart_required': False}
            if action == 'activate':
                payload.update(**self.activation, restart_required=not self.no_op)
                self.active = payload['id']
                if self.no_op:
                    self.running = self.active
            prefix = 'BOOT_CATALOG_ACTION'
        if self.fault == 'gap':
            response['stdout']['gaps'] = [{'start': 0, 'end': 1}]
        if self.fault == 'stale':
            response['guest_boot_id'] = 'c' * 32
        if self.fault == 'legacy':
            prefix = 'HWRTXUP_USAGE'
        response['stdout']['text'] = prefix + ' ' + json.dumps(payload) + '\n'
        return 'job-id', response


class Tests(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory()
        self.addCleanup(self.temp.cleanup)
        self.receipt = Path(self.temp.name) / 'receipt'

    def test_inventory_pages_and_identity(self):
        run = FakeRun(platform='dell')
        result = manage(run, 'dell', 'original', 'list')
        self.assertEqual(result['slots'], run.records)
        self.assertEqual(result['active'], '0000000000000001')
        self.assertEqual(run.calls, [('original', 'list', ['0', '0']), ('original', 'list', ['8', '5'])])
        self.assertEqual(run.receipt, {})

    def test_manual_stamp_requires_verification(self):
        run = FakeRun()
        run.records[0]['manual_approved_date'] = 10000
        with self.assertRaisesRegex(ValueError, 'Invalid catalog slot record'):
            Catalog(run, 'rtx').inventory('original')
        run.records[0]['verified_order'] = 3
        run.records[0]['verified_date'] = 9000
        result = Catalog(run, 'rtx').inventory('original')
        self.assertEqual(result['slots'][0]['manual_approved_date'], 10000)
        self.assertEqual(result['slots'][0]['verified_date'], 9000)

    def test_paged_generation_cursor_and_duplicate_rejected(self):
        for fault, message in [('changed', 'changed during listing'), ('cursor', 'page cursor')]:
            with self.subTest(fault=fault), self.assertRaisesRegex(ValueError, message):
                run = FakeRun()
                run.fault = fault
                Catalog(run, 'rtx').inventory('original')
        run = FakeRun()
        run.records[10] = run.records[0]
        with self.assertRaisesRegex(ValueError, 'duplicate IDs'):
            Catalog(run, 'rtx').inventory('original')

    def test_legacy_stale_and_gapped_observations_rejected(self):
        for fault, error in [('legacy', ValueError), ('stale', RuntimeError), ('gap', RuntimeError)]:
            with self.subTest(fault=fault), self.assertRaises(error):
                run = FakeRun()
                run.fault = fault
                Catalog(run, 'rtx').inventory('original')

    def test_activate_runs_one_checked_restart(self):
        run = FakeRun(self.receipt, platform='dell')
        result = manage(run, 'dell', 'original', 'activate', 'set-4', restart=True)
        self.assertEqual(result['state'], 'new_boot_verified')
        self.assertEqual(result['new_catalog_slot'], slot(4)['id'])
        self.assertEqual(run.restarts, [('original', 'operator-key', 'a' * 32, 180, 'boot_update')])
        self.assertEqual(json.loads((self.receipt / 'receipt.json').read_text()), result)

    def test_revert_uses_the_canonical_verified_id(self):
        run = FakeRun(self.receipt)
        with self.assertRaisesRegex(ValueError, 'verified slot'):
            manage(run, 'rtx', 'original', 'activate', 'set-4', verified_only=True)
        self.assertFalse(self.receipt.exists())
        self.assertTrue(all(action == 'list' for _, action, _ in run.calls))
        run.records[3]['verified_order'] = 3
        run.records[3]['verified_date'] = 10000
        result = manage(run, 'rtx', 'original', 'activate', 'set-4', verified_only=True)
        self.assertEqual(result['state'], 'activated')
        self.assertEqual(run.calls[-1], ('original', 'activate', [slot(4)['id']]))

    def test_activation_without_restart_or_already_running(self):
        run = FakeRun(self.receipt)
        result = manage(run, 'rtx', 'original', 'activate', 'set-4')
        self.assertEqual(result['state'], 'activated')
        self.assertEqual(run.restarts, [])
        run = FakeRun(self.receipt.with_name('no-op'))
        run.no_op = True
        result = manage(run, 'rtx', 'original', 'activate', 'set-4', restart=True)
        self.assertEqual(result['state'], 'already_running')
        self.assertEqual(run.restarts, [])

    def test_fallback_and_bad_initrd_digest_are_not_verified(self):
        for case in ('slot', 'digest'):
            with self.subTest(case=case):
                run = FakeRun(self.receipt.with_name(case))
                if case == 'slot':
                    run.new_running = run.running
                else:
                    run.initrd_sha = 'f' * 64
                result = manage(run, 'rtx', 'original', 'activate', 'set-4', restart=True)
                self.assertEqual(result['state'], 'new_boot_unexpected')

    def test_non_boot_mutations_save_job_and_never_restart(self):
        actions = {'verify': 'verified', 'pin': 'pinned', 'unpin': 'unpinned',
                   'remove': 'removed', 'migrate': 'migrated'}
        for action, expected in actions.items():
            with self.subTest(action=action):
                run = FakeRun(self.receipt.with_name(action))
                target = run.active if action in ('pin', 'unpin', 'remove') else None
                result = manage(run, 'rtx', 'original', action, target)
                self.assertEqual(result['state'], expected)
                self.assertEqual(result['catalog_job']['operation_id'], 'job-id')
                self.assertEqual(run.restarts, [])

    def test_rtx_push_matches_slot_ids_and_recovers_only_from_active_row(self):
        for case in ('matched', 'lost', 'mismatch', 'bad-row'):
            with self.subTest(case=case):
                run = FakeRun(self.receipt.with_name(case))
                blobs = [bytes([index]) for index in range(len(rtx.NAMES))]
                target = run.activation['id']
                run.activation['kernel_sha256'] = hashlib.sha256(blobs[1]).hexdigest()
                run.activation['initrd_sha256'] = hashlib.sha256(blobs[2]).hexdigest()
                if case == 'bad-row':
                    run.activation['initrd_sha256'] = '0' * 64
                run.records[3] = run.activation
                run.active = target
                run.bridge = Mock()
                run.bridge.load_session.return_value = {
                    'auth_mode': 'v3', 'guest_boot_id': 'a' * 32, 'host': '192.0.2.1',
                    'operator_key_file': 'operator-key',
                }
                run.bridge.doctor.return_value = {
                    'probe_stage': 'verified', 'reachable': True, 'identity_matches': True,
                }
                run.status = Mock(return_value={'root_payload': 'legacy', 'markers': '', 'exit': 0})

                def job(session, operation_id, **_):
                    if run.bridge.job.call_count == 1:
                        return {'state': 'running', 'stdout': {'text': 'HWUPDATE_LISTENING\n'}}
                    return {'state': 'completed', 'exit': {'code': 0}, 'session': session,
                            'guest_boot_id': 'a' * 32, 'operation_id': operation_id, 'stdout': {
                                'eof': True, 'text': f'HWRTXUP_UPDATED payload=set-4 catalog_slot={target}\n'}}

                def stream_set(*_, replies, **options):
                    if case in ('lost', 'bad-row'):
                        raise ConnectionError('lost final response')
                    replies.append({'state': 'updated', 'catalog_slot': (
                        target if case == 'matched' else slot(8)['id'])})

                run.bridge.job.side_effect = job
                signer = Mock()
                signer.verify_key.encode.return_value = bytes(32)
                with (patch.object(rtx, 'load_set', return_value=(blobs, {'payload_id': 'set-4'})),
                      patch.object(rtx, 'signing_key', return_value=signer),
                      patch.object(rtx, 'sign', return_value=b'sig'),
                      patch.object(rtx, 'binary_manifest', return_value=b'manifest'),
                      patch.object(rtx, 'stream_set', side_effect=stream_set),
                      patch('binary_bridge.receiver_key')):
                    result = run.push('original', self.receipt, None, 1235, False, False, 180)
                success = case in ('matched', 'lost')
                self.assertEqual(result['state'], 'updated' if success else 'needs_inspection')
                self.assertEqual(result.get('catalog_slot'), target if success else None)
                if case == 'lost':
                    self.assertTrue(result['receipt_recovered'])
                    self.assertTrue(result['update']['recovered_from_job'])
                if case == 'bad-row':
                    self.assertFalse(result['receipt_recovered'])
                self.assertEqual(run.restarts, [])

    def test_missing_or_invalid_dell_metadata_rejected(self):
        fields = ('candidate', '-', 'a' * 40, '1731900000')
        self.assertEqual(validate_dell_metadata(fields), fields)
        for invalid in (('-flag', *fields[1:]), ('oversized' * 6, *fields[1:]),
                        (fields[0], 'space here', *fields[2:]), (*fields[:3], str(1 << 64))):
            with self.subTest(invalid=invalid), self.assertRaises(ValueError):
                validate_dell_metadata(invalid)


class SequenceMachine:
    def __init__(self, platform):
        self.platform = platform
        self.slots = {row['id']: row for row in (slot(i) for i in range(1, 4))}
        self.active = self.running = slot(1)['id']
        self.slots[self.running].update(verified_order=1, verified_date=10)
        self.slots[slot(3)['id']].update(verified_order=2, verified_date=20)
        self.session = 'boot-0'
        self.boots = 0
        self.generation = 5
        self.events = []
        self.fallback = {}
        self.fail_hooks = {}
        self.new_initrd = None


class SequenceRun(Run):
    def __init__(self, machine, output):
        super().__init__(machine, output)
        self.machine = machine

    def slot_session(self, session, mutate=False):
        m = self.machine
        assert session == m.session, (session, m.session)
        return {'guest_boot_id': f'{m.boots + 1:032x}', 'operator_key_file': 'operator-key',
                'guest_capabilities': {'initrd_sha256': m.new_initrd or 'b' * 64}}

    def job(self, session, argv, *, name=None, timeout=120, uid=0):
        m = self.machine
        boot = self.slot_session(session)['guest_boot_id']
        response = {'state': 'completed', 'exit': {'code': 0}, 'session': session,
                    'guest_boot_id': boot, 'operation_id': 'job-id', 'stdout': {'eof': True}}
        if name == 'hook':
            self.save(hook_id='job-id')
            m.events.append(('hook', m.running, argv, timeout, uid))
            outcome = m.fail_hooks.get(argv[0])
            if outcome == 'timeout':
                raise JobWaitExpired('job-id', {**response, 'state': 'running'})
            if outcome == 'unobserved':
                raise JobWaitExpired('job-id', {**response, 'state': 'running', 'observation_error': 'lost reply'})
            if outcome == 'lost':
                response.update(state='lost', guest_boot_id='c' * 32)
            elif outcome == 'failed':
                response['exit']['code'] = 1
            return 'job-id', response
        helper, flag, action, *args = argv
        assert (helper, flag) == (HELPERS[m.platform], '--catalog')
        if action == 'list':
            assert args == ['0', '0']
            payload = {'platform': m.platform, 'generation': m.generation, 'active': m.active,
                       'running': m.running, 'free_bytes': 700000000, 'space_warning': False,
                       'next': None, 'slots': list(m.slots.values())}
            prefix = 'BOOT_CATALOG'
        else:
            assert action == 'activate'
            m.active = args[0]
            m.generation += 1
            m.events.append(('activate', m.active))
            payload = {**m.slots[m.active], 'action': action, 'restart_required': m.active != m.running}
            prefix = 'BOOT_CATALOG_ACTION'
        response['stdout']['text'] = prefix + ' ' + json.dumps(payload) + '\n'
        return 'job-id', response

    def restart(self, session, data, operator_file, boot, timeout, reason):
        m = self.machine
        assert self.slot_session(session)['guest_boot_id'] == boot
        assert reason == 'boot_update'
        m.running = m.fallback.get(m.active, m.active)
        m.boots += 1
        m.session = f'boot-{m.boots}'
        m.events.append(('boot', m.running))
        current = self.slot_session(m.session)
        return {'session': m.session, 'guest_boot_id': current['guest_boot_id'],
                'guest': current['guest_capabilities']}

    def payload_id(self, session):
        return self.machine.slots[self.machine.running]['name']


class SequenceTests(unittest.TestCase):
    def setUp(self):
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.directory = Path(temp.name)

    def run_sequence(self, machine, steps, restore='set-1', output='matrix'):
        plan = self.directory / 'plan.json'
        plan.write_text(json.dumps({'return': restore, 'steps': steps}))
        run = SequenceRun(machine, self.directory / output)
        return execute_sequence(run, machine.platform, machine.session, plan, manage,
                                new_run=SequenceRun, sleep=lambda delay: machine.events.append(('dwell', delay)))

    def test_ordered_matrix_and_return_on_rtx_and_dell(self):
        for platform in ('rtx', 'dell'):
            with self.subTest(platform=platform):
                machine = SequenceMachine(platform)
                result = self.run_sequence(machine,
                    [{'slot': 'set-1'}, {'slot': 'set-2', 'hook': ['/boot/CHECK', '--quick']},
                     {'slot': 'set-3', 'timeout_s': 2}], output=platform)
                one, two, three = (slot(i)['id'] for i in range(1, 4))
                self.assertEqual(machine.events,
                    [('activate', one), ('boot', one), ('activate', two), ('boot', two),
                     ('hook', two, ['/boot/CHECK', '--quick'], 60, 1000),
                     ('activate', three), ('boot', three), ('dwell', 2), ('activate', one), ('boot', one)])
                self.assertEqual(result['state'], 'sequence_complete')
                self.assertEqual(result['return_step']['session'], 'boot-4')
                self.assertEqual([step['state'] for step in result['steps']], ['booted', 'passed', 'elapsed'])
                receipt = self.directory / platform
                self.assertEqual(json.loads((receipt/'receipt.json').read_text()), result)
                self.assertEqual(json.loads((receipt/'002/receipt.json').read_text())['hook_id'], 'job-id')

    def test_failed_and_timed_out_hooks_continue_and_restore(self):
        machine = SequenceMachine('rtx')
        machine.fail_hooks.update({'/fail': 'failed', '/slow': 'timeout'})
        result = self.run_sequence(machine, [{'slot': 'set-2', 'hook': ['/fail']},
                                             {'slot': 'set-1', 'hook': ['/slow'], 'timeout_s': 3}])
        self.assertEqual(result['state'], 'sequence_failed')
        self.assertEqual([step['state'] for step in result['steps']], ['failed', 'timeout'])
        self.assertEqual(result['steps'][1]['hook_result']['operation_id'], 'job-id')
        self.assertEqual(result['return_step']['session'], 'boot-3')
        self.assertEqual(machine.running, slot(1)['id'])

    def test_authenticated_fallback_skips_failed_step_hook(self):
        machine = SequenceMachine('dell')
        machine.fallback[slot(2)['id']] = slot(1)['id']
        result = self.run_sequence(machine, [{'slot': 'set-2', 'hook': ['/wrong']},
                                             {'slot': 'set-3', 'hook': ['/right']}])
        self.assertEqual(result['state'], 'sequence_failed')
        self.assertEqual(result['steps'][0]['reason'], 'firmware_fallback')
        self.assertEqual(result['steps'][0]['fallback_slot'], slot(1)['id'])
        self.assertEqual([event[2] for event in machine.events if event[0] == 'hook'], [['/right']])
        self.assertEqual(machine.running, slot(1)['id'])

    def test_refuses_unverified_return_and_ambiguous_or_repeated_trial(self):
        machine = SequenceMachine('rtx')
        for steps, restore in (([{'slot': 'set-3'}], 'set-2'),
                               ([{'slot': 'missing'}], 'set-1'),
                               ([{'slot': 'set-2'}, {'slot': 'set-2'}], 'set-1'),
                               ([{'slot': 'set-2', 'timeout_s': True}], 'set-1'),
                               ([{'slot': 'set-2', 'hook': ['relative']}], 'set-1')):
            with self.subTest(steps=steps, restore=restore), self.assertRaises(ValueError):
                self.run_sequence(machine, steps, restore)
        self.assertEqual(machine.events, [])

    def test_unattested_boot_and_lost_hook_do_not_advance(self):
        machine = SequenceMachine('dell')
        machine.new_initrd = 'a' * 64
        with self.assertRaisesRegex(RuntimeError, 'Unexpected sequence boot'):
            self.run_sequence(machine, [{'slot': 'set-2', 'hook': ['/skip']}, {'slot': 'set-3'}])
        self.assertEqual(len(machine.events), 2)
        machine = SequenceMachine('rtx')
        machine.fail_hooks['/lost'] = 'lost'
        with self.assertRaisesRegex(RuntimeError, 'lost evidence'):
            self.run_sequence(machine, [{'slot': 'set-2', 'hook': ['/lost']}, {'slot': 'set-3'}],
                              output='lost')
        self.assertEqual([event[0] for event in machine.events], ['activate', 'boot', 'hook'])


    def test_activation_rechecks_payload_and_rejects_reused_id(self):
        machine = SequenceMachine('rtx')
        target = {**machine.slots[slot(2)['id']]}
        machine.slots[target['id']]['kernel_sha256'] = 'c' * 64
        run = SequenceRun(machine, self.directory / 'stale')
        with self.assertRaisesRegex(RuntimeError, 'identity changed before activation'):
            manage(run, 'rtx', machine.session, 'activate', target['id'], expected=target, restart=True)
        self.assertEqual(machine.events, [])
        self.assertFalse(run.output.exists())

    def test_transport_timeout_is_not_a_confirmed_hook_timeout(self):
        machine = SequenceMachine('rtx')
        machine.fail_hooks['/uncertain'] = 'unobserved'
        with self.assertRaisesRegex(RuntimeError, 'lost evidence'):
            self.run_sequence(machine, [{'slot': 'set-2', 'hook': ['/uncertain']}, {'slot': 'set-3'}])
        self.assertEqual([event[0] for event in machine.events], ['activate', 'boot', 'hook'])


if __name__ == '__main__':
    unittest.main()
