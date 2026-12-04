#!/usr/bin/env python3
import errno
import hashlib
import json
from pathlib import Path
import struct
import tempfile
import unittest

from nacl.signing import SigningKey

from brook_features import (COMMAND, HELPER, HISTORY_COMMAND, build_record, prepare_values, read_history, stage,
                            verify_applied_controls)
from rtx_smoke_update import signing_key


def snapshot():
    return dict(feature_api=1, revision=9, phase='kept', boot_selected=4, known_good=4, proposal=4,
                signer_configured=True, safe_mode=False, root_stick=True, esp_guid_bytes='12'*16,
                flags=[dict(name='ext2-writeback-mib', kind='unsigned', limit=16, boot_override='4'),
                       dict(name='ext2-stream-io', kind='switch', boot_override='off'),
                       dict(name='nv-drm-bar1-programs', kind='programs', limit=256, boot_override=None)])


class Guest:
    def __init__(self, key):
        self.status = snapshot()
        self.key = key
        self.launches = []
        self.transport_fails = False

    def load_session(self, session):
        return {'auth_mode': 'v3'}

    def command(self, session, command):
        assert command == COMMAND
        return self.status

    def guest_run(self, session, ident, argv, cwd, uid, wait_s):
        self.launches.append(ident)
        assert argv[:2] == [HELPER, '--feature-stage-hex'] and uid == 0
        record = bytes.fromhex(''.join(argv[2:]))
        self.key.verify_key.verify(record[:-64], record[-64:])
        _, generation = struct.unpack_from('<8sQ', record)
        self.status.update(phase='pending', proposal=generation, revision=10,
                           proposal_sha256=hashlib.sha256(record).hexdigest())
        if self.transport_fails:
            raise TimeoutError('Job delivery uncertain')

    def job(self, session, ident, **_):
        assert ident == self.launches[-1]
        return {'state': 'completed', 'exit': {'code': 0}}


class FeaturesTest(unittest.TestCase):
    def test_snapshot_set_and_reset(self):
        status = snapshot()
        self.assertEqual(prepare_values(status, 'set', ['ext2-writeback-mib=0']),
                         {'ext2-writeback-mib': '0', 'ext2-stream-io': 'off'})
        self.assertEqual(prepare_values(status, 'reset', ['ext2-writeback-mib']), {'ext2-stream-io': 'off'})
        self.assertEqual(prepare_values(status, 'reset', []), {})
        for invalid in ('ext2-writeback-mib=17', 'ext2-writeback-mib=00', 'ext2-stream-io=1',
                        'ext2-writeback-mib', 'nv-drm-bar1-programs=one,two,', 'missing=off'):
            with self.subTest(invalid=invalid), self.assertRaises(ValueError):
                prepare_values(status, 'set', [invalid])

    def test_boot_edit_preserves_a_saved_runtime_value(self):
        status = snapshot()
        status['flags'].append(dict(name='nv-drm-gpu-stats', kind='switch',
                                    boot_override='off', saved_override='on', live_value='off'))
        values = prepare_values(status, 'set', ['ext2-writeback-mib=0'])
        self.assertEqual(values['nv-drm-gpu-stats'], 'on')

    def test_controls_report_actual_apply_route_and_effective_value(self):
        before = {'flags': [dict(name='nv-drm-gpu-stats', application='live', boot_override=None)]}
        row = dict(name='nv-drm-gpu-stats', application='live', requested_value='on', applied_value='on')
        observed = {'feature_controls': 1, 'flags': [row]}
        verify_applied_controls(before, observed, {'nv-drm-gpu-stats': 'on'})
        for change in ({'applied_value': None}, {'applied_value': 'off'}, {'application': 'restart'}):
            with self.subTest(change=change), self.assertRaises(RuntimeError):
                verify_applied_controls(before, {**observed, 'flags': [row | change]}, {'nv-drm-gpu-stats': 'on'})
        status = snapshot()
        status['flags'][0]['supported'] = False
        with self.assertRaises(ValueError):
            prepare_values(status, 'set', ['ext2-writeback-mib=0'])

    def test_aux_live_reset_requires_actual_image_default_readback(self):
        before = {'flags': [
            dict(name='nv-aux-frame-unlock', boot_override='on'),
            dict(name='nv-glass-import-cache', boot_override='off'),
        ]}
        rows = [
            dict(name='nv-aux-frame-unlock', application='live', requested_value=None,
                 applied_value='off', image_default='off'),
            dict(name='nv-glass-import-cache', application='live', requested_value=None,
                 applied_value='on', image_default='on'),
        ]
        observed = {'feature_controls': 1, 'flags': rows}
        verify_applied_controls(before, observed, {})
        rows[1]['applied_value'] = 'off'
        with self.assertRaisesRegex(RuntimeError, 'nv-glass-import-cache'):
            verify_applied_controls(before, observed, {})

    def test_history_can_page_past_a_corrupt_slot(self):
        class HistoryGuest(Guest):
            def command(self, session, command):
                index = 2 if command == HISTORY_COMMAND else int(command.rsplit(' ', 1)[1])
                page = dict(feature_history_api=1, slots=3, index=index)
                if index == 1:
                    page['errno'] = errno.EBADMSG
                else:
                    page.update(generation=index + 1, phase='kept', actor='ian', changes=[])
                return page

        bridge = HistoryGuest(None)
        latest = read_history(bridge, 'id', limit=2)
        self.assertEqual(latest, {'entries': [
            {'index': 2, 'generation': 3, 'phase': 'kept', 'actor': 'ian', 'changes': []},
            {'index': 1, 'errno': errno.EBADMSG}], 'next_before': 1})
        older = read_history(bridge, 'id', before=latest['next_before'])
        self.assertEqual(older, {'entries': [
            {'index': 0, 'generation': 1, 'phase': 'kept', 'actor': 'ian', 'changes': []}], 'next_before': None})
        with self.assertRaises(ValueError):
            read_history(bridge, 'id', limit=101)

    def test_record_is_bound_to_the_esp_and_complete(self):
        key = SigningKey(bytes(32))
        status = snapshot()
        generation, record = build_record(status, {'ext2-writeback-mib':'0'}, key, 'ian', 42)
        self.assertEqual(generation, 5)
        fields = struct.unpack_from('<8sQ16sIIQ32s', record)
        self.assertEqual(fields[:6], (b'BRKFEAT2', 5, bytes.fromhex('12'*16), 21, 0, 42))
        self.assertEqual(record[80:-64], b'ext2-writeback-mib=0\n')
        key.verify_key.verify(record[:-64], record[-64:])
        for fields in ({'safe_mode': True}, {'root_stick': False}, {'phase': 'pending'},
                       {'signer_configured': False}, {'esp_guid_bytes': None},
                       {'unrecognized_overrides': 1}):
            with self.subTest(fields=fields), self.assertRaises(ValueError):
                build_record({**status, **fields}, {}, key, 'ian', 42)

    def test_runtime_receipt_does_not_request_reboot(self):
        with tempfile.TemporaryDirectory(prefix='brook-features-test-') as tmp:
            root = Path(tmp)
            key_file = root/'key'
            key_file.write_bytes(b'fixture-test-key-data')

            class RuntimeGuest(Guest):
                def guest_run(self, *args, **kwargs):
                    super().guest_run(*args, **kwargs)
                    self.status.update(phase='kept', runtime_commit=True, known_good=self.status['proposal'])

            bridge = RuntimeGuest(signing_key(key_file))
            bridge.status['flags'].append(dict(name='nv-drm-gpu-stats', kind='switch', boot_override=None))
            receipt = stage(bridge, 'id', 'set', ['nv-drm-gpu-stats=on'], key_file, 'ian', root/'out')
            self.assertEqual(receipt['state'], 'applied')
            self.assertFalse(receipt['reboot_required'])

    def test_staging_receipt_tracks_exact_generation_and_uncertainty(self):
        with tempfile.TemporaryDirectory(prefix='brook-features-test-') as tmp:
            root = Path(tmp)
            key_file = root/'key'
            key_file.write_bytes(b'fixture-test-key-data')
            for lost in (False, True):
                bridge = Guest(signing_key(key_file))
                bridge.transport_fails = lost
                out = root/f'out-{lost}'
                if lost:
                    with self.assertRaises(TimeoutError):
                        stage(bridge, 'id', 'set', ['ext2-writeback-mib=0'], key_file, 'ian', out)
                else:
                    stage(bridge, 'id', 'set', ['ext2-writeback-mib=0'], key_file, 'ian', out)
                receipt = json.loads((out/'receipt.json').read_text())
                self.assertEqual(receipt['state'], 'needs_inspection' if lost else 'staged')
                self.assertEqual(receipt['stage_id'], bridge.launches[0])
                self.assertEqual(receipt['record_sha256'], bridge.status['proposal_sha256'])
                self.assertEqual(len(bridge.launches), 1)


if __name__ == '__main__':
    unittest.main()
