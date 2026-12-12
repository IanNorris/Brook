#!/usr/bin/env python3
"""RTX boot-slot host workflow tests with a boot-pinned fake bridge."""
import json
import tempfile
import unittest
from pathlib import Path
from unittest.mock import Mock, patch

import rtx_smoke_update as rtx


DIGEST = 'a' * 64
SESSION = '1' * 32
BOOT = '2' * 32
FRESH = '3' * 32


def slot_list():
    return {
        'generation': 7, 'running': 'root', 'free_bytes': 300_000_000,
        'slots': [
            {'slot': 'root', 'payload_id': 'trial', 'confirmed': False, 'pinned': False, 'rank': 0},
            {'slot': 'PREV', 'payload_id': 'vgla4', 'confirmed': True, 'pinned': False, 'rank': 1},
            {'slot': 'PREV2', 'payload_id': 'vgla1', 'confirmed': True, 'pinned': True, 'rank': 2},
        ],
    }


class Bridge:
    def __init__(self):
        self.launches = []
        self.stale = False
        self.promotion_slot = 'PREV2'
        self.selection_is_running = False
        self.read_fault = None

    def load_session(self, session):
        return {'auth_mode': 'v3', 'guest_boot_id': BOOT, 'operator_key_file': Path('operator.pub')}

    def doctor(self, session):
        return {'probe_stage': 'verified', 'reachable': True, 'identity_matches': not self.stale}

    def guest_run(self, session, ident, argv, **kwargs):
        self.launches.append((session, ident, argv))

    def job(self, session, operation_id, **kwargs):
        _, _, argv = self.launches[-1]
        if argv[1] == '--list':
            output = 'HWRTXUP_SLOTS ' + json.dumps(slot_list())
        elif argv[1] == '--pin':
            output = f'HWRTXUP_PINNED slot={argv[2]} payload=vgla1'
        elif argv[1] == '--loader-identity':
            output = ('HWRTXUP_ESP_GUID ' + '4' * 32 + '\nHWRTXUP_DEFAULT_LOADER_SHA256 ' + 'c' * 64 +
                      '\nHWRTXUP_EFI_FILE EFI/BOOT/BOOTX64.EFI ' + 'c' * 64)
        elif argv[1] == '--promote-loader-hex':
            backup = int(self.read_fault != 'loader-backup')
            output = ('HWRTXUP_LOADER_PROMOTION_PREVIOUS ' + 'c' * 64 + '\n'
                      f'HWRTXUP_LOADER_PROMOTION_READBACK default=candidate backup={backup} staged=1 disarmed=1\n'
                      'HWRTXUP_LOADER_BACKUP EFI/BOOT/B' + 'C' * 64 + '.EFI ' + 'c' * 64 + '\n'
                      'HWRTXUP_LOADER_PROMOTED verified=1 restart_required=1')
        elif argv[1] == '--promote':
            restart = int(not self.selection_is_running)
            output = (f'HWRTXUP_PROMOTED slot={self.promotion_slot} restart_required={restart} '
                      f'payload=vgla1 kernel_sha256={DIGEST} initrd_sha256={DIGEST}')
        else:
            output = 'HWRTXUP_UNPINNED'
        return {
            'state': 'completed', 'exit': {'code': 0}, 'operation_id': operation_id, 'session': session,
            'guest_boot_id': 'stale' if self.read_fault == 'epoch' else BOOT,
            'stdout': {'text': output + '\n', 'eof': self.read_fault != 'partial', 'gaps': []},
        }


class SlotTests(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self.tmp.cleanup)
        self.bridge = Bridge()
        self.output = Path(self.tmp.name) / 'receipt'
        self.run = rtx.Run(self.bridge, self.output)
        self.run.restart = Mock(return_value={'session': FRESH, 'guest': {'initrd_sha256': DIGEST}})
        self.run.payload_id = Mock(return_value='vgla1')
        self.run.status = Mock(return_value={'set': 'PREV2', 'trial': 'none', 'exit': 0})

    def test_promote_loader_signs_the_pinned_target_and_requires_readback(self):
        signed = Mock()
        signed.sign.return_value.signature = b'Q' * 64
        with patch.object(rtx, 'signing_key', return_value=signed):
            result = self.run.promote_loader(SESSION, 'b' * 64, Path('local-key'))
        self.assertEqual(result['state'], 'loader_promoted')
        session, transaction, argv = self.bridge.launches[-1]
        self.assertEqual(session, SESSION)
        self.assertEqual(argv[1], '--promote-loader-hex')
        request = bytes.fromhex(''.join(argv[2:]))
        self.assertEqual(len(request), 208)
        self.assertEqual(request[:16], bytes.fromhex('4' * 32))
        self.assertEqual(request[16:48], BOOT.encode())
        self.assertEqual(request[48:80], transaction.encode())
        self.assertEqual(request[80:112], bytes(32))   # V2: previous is reported, never requested
        self.assertEqual(request[112:144], bytes.fromhex('b' * 64))
        self.assertEqual(request[144:], b'Q' * 64)
        signed.sign.assert_called_once_with(rtx.LOADER_PROMOTE_DOMAIN + request[:144])
        self.assertEqual(rtx.LOADER_PROMOTE_DOMAIN, b'BROOK-RTX-LOADER-PROMOTE-V2\0')
        self.assertEqual(result['previous_sha256'], 'c' * 64)
        self.assertEqual(result['default_before'], 'c' * 64)
        self.assertEqual(result['backup_path'], 'EFI/BOOT/B' + 'C' * 64 + '.EFI')
        self.run.restart.assert_not_called()

    def test_promote_loader_rejects_a_stale_identity_before_signing(self):
        self.bridge.read_fault = 'epoch'
        with patch.object(rtx, 'signing_key') as signer:
            with self.assertRaisesRegex(RuntimeError, 'attest'):
                self.run.promote_loader(SESSION, 'b' * 64, Path('local-key'))
            signer.assert_not_called()
        self.assertEqual(len(self.bridge.launches), 1)

    def test_promote_loader_readback_checks_the_independent_backup(self):
        self.bridge.read_fault = 'loader-backup'
        signed = Mock()
        signed.sign.return_value.signature = b'Q' * 64
        with patch.object(rtx, 'signing_key', return_value=signed):
            result = self.run.promote_loader(SESSION, 'b' * 64, Path('local-key'))
        self.assertEqual(result['state'], 'needs_inspection')
        self.run.restart.assert_not_called()

    def test_list_reports_pin_rank_and_free_bytes_without_creating_receipt(self):
        self.assertEqual(self.run.list_slots(SESSION), slot_list())
        self.assertEqual(self.bridge.launches[0][2], ['/boot/HWRTXUP.ELF', '--list'])
        self.assertFalse(self.output.exists())

    def test_list_rejects_two_pins_and_duplicate_ranks(self):
        for field, value in [('pinned', True), ('rank', 2)]:
            inventory = slot_list()
            inventory['slots'][1][field] = value
            with self.assertRaises(ValueError):
                rtx.parse_slot_list('HWRTXUP_SLOTS ' + json.dumps(inventory))

    def test_list_keeps_one_damaged_pin_without_confirming_it(self):
        inventory = slot_list()
        inventory['slots'][2].update(payload_id=None, confirmed=False, rank=0)
        self.assertEqual(rtx.parse_slot_list('HWRTXUP_SLOTS ' + json.dumps(inventory)), inventory)
        inventory['slots'][1]['pinned'] = True
        with self.assertRaisesRegex(ValueError, 'multiple boot slots marked pinned'):
            rtx.parse_slot_list('HWRTXUP_SLOTS ' + json.dumps(inventory))

    def test_pin_and_unpin_pass_canonical_arguments(self):
        receipt = self.run.pin(SESSION, 'prev2')
        self.assertEqual(receipt['state'], 'pinned')
        self.assertEqual(receipt['payload_id'], 'vgla1')
        self.assertEqual(self.bridge.launches[0][2], ['/boot/HWRTXUP.ELF', '--pin', 'PREV2'])
        self.assertEqual(json.loads((self.output / 'receipt.json').read_text()), receipt)
        another_run = rtx.Run(self.bridge, self.output.parent / 'unpin')
        self.assertEqual(another_run.unpin(SESSION)['state'], 'unpinned')
        self.assertEqual(self.bridge.launches[1][2], ['/boot/HWRTXUP.ELF', '--unpin'])

    def test_running_target_skips_reboot_even_if_requested(self):
        self.bridge.selection_is_running = True
        receipt = self.run.promote(SESSION, 'PREV2', restart=True)
        self.assertEqual(receipt['state'], 'already_running')
        self.assertFalse(receipt['target']['restart_required'])
        self.run.restart.assert_not_called()
        self.assertNotIn('new_session', receipt)

    def test_selection_can_be_written_without_reboot(self):
        receipt = self.run.promote(SESSION, 'prev2')
        self.assertEqual(receipt['state'], 'promoted')
        self.assertTrue(receipt['target']['restart_required'])
        self.run.restart.assert_not_called()

    def test_promote_restarts_and_verifies_target(self):
        receipt = self.run.promote(SESSION, 'PREV2', restart=True)
        self.assertEqual(receipt['state'], 'new_boot_verified')
        self.assertEqual(receipt['new_session'], FRESH)
        self.assertEqual(self.run.restart.call_args.kwargs['reason'], 'boot_update')
        self.assertEqual(self.run.restart.call_args.args[2:4], (Path('operator.pub'), BOOT))
        self.assertEqual(self.bridge.launches[0][2], ['/boot/HWRTXUP.ELF', '--promote', 'PREV2'])
        self.run.payload_id.assert_called_once_with(FRESH)

    def test_wrong_digest_is_never_verified(self):
        self.run.restart.return_value['guest']['initrd_sha256'] = 'b' * 64
        self.assertEqual(self.run.promote(SESSION, 'PREV2', restart=True)['state'], 'new_boot_unexpected')

    def test_unexpected_physical_slot_is_never_verified(self):
        self.run.status.return_value['set'] = 'PREV'
        self.assertEqual(self.run.promote(SESSION, 'PREV2', restart=True)['state'], 'new_boot_unexpected')

    def test_matching_legacy_payload_keeps_legacy_result(self):
        self.run.status.return_value['set'] = 'legacy'
        self.assertEqual(self.run.promote(SESSION, 'PREV2', restart=True)['state'], 'new_boot_legacy')

    def test_stale_boot_does_not_launch_mutation(self):
        self.bridge.stale = True
        with self.assertRaisesRegex(RuntimeError, 'pinned boot'):
            self.run.promote(SESSION, 'PREV2', restart=True)
        self.assertEqual(self.bridge.launches, [])
        self.assertFalse(self.output.exists())

    def test_anomalous_receipt_output_never_reboots(self):
        self.bridge.promotion_slot = 'PREV'
        with self.assertRaisesRegex(ValueError, 'unexpected slot'):
            self.run.promote(SESSION, 'PREV2', restart=True)
        self.run.restart.assert_not_called()

    def test_job_boot_mismatch_and_partial_stdout_are_fail_closed(self):
        for fault in ('epoch', 'partial'):
            self.bridge.read_fault = fault
            with self.assertRaisesRegex(RuntimeError, 'incomplete result'):
                self.run.list_slots(SESSION)


if __name__ == '__main__':
    unittest.main()
