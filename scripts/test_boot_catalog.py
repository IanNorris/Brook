"""Boot catalog host protocol tests using authenticated job fixtures."""

import json
import tempfile
import unittest
from pathlib import Path

from boot_catalog import manage
from rtx_smoke_update import Run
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

    def test_missing_or_invalid_dell_metadata_rejected(self):
        fields = ('candidate', '-', 'a' * 40, '1731900000')
        self.assertEqual(validate_dell_metadata(fields), fields)
        for invalid in (('-flag', *fields[1:]), ('oversized' * 6, *fields[1:]),
                        (fields[0], 'space here', *fields[2:]), (*fields[:3], str(1 << 64))):
            with self.subTest(invalid=invalid), self.assertRaises(ValueError):
                validate_dell_metadata(invalid)


if __name__ == '__main__':
    unittest.main()
