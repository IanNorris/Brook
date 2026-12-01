#!/usr/bin/env python3
"""Manage the RTX or guarded Dell boot catalog through a boot-pinned v3 session."""

import argparse
import json
import sys
from pathlib import Path

from rtx_smoke_update import Run
from boot_catalog_protocol import Catalog, HELPERS, SELECTOR, checked_catalog_boot
from hardware import Hardware
from hardware_update_workflow import RestartRejected
from boot_catalog_sequence import execute_sequence


ACTIONS = ('list', 'activate', 'verify', 'pin', 'unpin', 'remove', 'migrate', 'sequence')
TARGET_ACTIONS = ('activate', 'pin', 'unpin', 'remove')


def slot_selector(value):
    if not SELECTOR.fullmatch(value):
        raise argparse.ArgumentTypeError('Use a slot ID or name from catalog list')
    return value


def manage(run, platform, session, action, selector=None, *, restart=False,
           boot_timeout=180, operator_key=None, verified_only=False, expected=None, restart_if_running=False):
    catalog = Catalog(run, platform)
    if action == 'list':
        return catalog.inventory(session)

    if restart and not 1 <= boot_timeout <= 900:
        raise ValueError('Boot observation timeout must be 1–900 seconds')
    if verified_only or expected is not None:
        inventory = catalog.inventory(session)
        slots = inventory['slots']
        matches = [row for row in slots if row['id'] == selector]
        if not matches:
            matches = [row for row in slots if row['name'] == selector]
        if verified_only and (len(matches) != 1 or not matches[0]['verified_order']):
            raise ValueError('Choose a unique verified slot from catalog list')
        if expected is not None and (len(matches) != 1 or any(
                matches[0][field] != expected[field] for field in ('id', 'kernel_sha256', 'initrd_sha256'))):
            raise RuntimeError('Sequence slot identity changed before activation')
        selector = matches[0]['id']
        if restart_if_running and inventory['running'] == selector and not matches[0]['verified_order']:
            raise ValueError('A running unverified slot must first be left before it can receive a new trial ticket')
    data = run.start_slot_mutation(session, action, selector)
    result = catalog.action(session, data, action, selector)
    if action != 'activate':
        state = {'verify': 'verified', 'pin': 'pinned', 'unpin': 'unpinned',
                 'remove': 'removed', 'migrate': 'migrated'}[action]
        run.save(state=state, result=result)
        return run.receipt
    if expected is not None and any(result[field] != expected[field]
                                    for field in ('id', 'kernel_sha256', 'initrd_sha256')):
        raise RuntimeError('Activation replied with a different sequence slot identity')
    if not result['restart_required'] and not restart_if_running:
        run.save(state='already_running', target=result)
        return run.receipt
    run.save(state='activated', target=result)
    if restart:
        fresh = run.restart(session, data, operator_key or data['operator_key_file'],
                            data['guest_boot_id'], boot_timeout, reason='boot_update')
        new = fresh['session']
        if fresh['guest_boot_id'] == data['guest_boot_id']:
            raise RuntimeError('Restart attachment still reports the previous boot')
        observed = run.payload_id(new)
        # Older retained guests can boot while their catalog control gate is
        # unavailable. A digest match alone cannot establish the physical slot.
        page = catalog.first_page(new)
        current = page['running']
        verified = checked_catalog_boot(fresh['guest'], current, result['id'],
                                        result['kernel_sha256'], result['initrd_sha256'],
                                        runtime_initrd_sha256=result.get('running_initrd_sha256'))
        run.save(state='new_boot_verified' if verified else 'new_boot_unexpected',
                 new_session=new, new_guest_boot_id=fresh['guest_boot_id'],
                 new_payload_id=observed, new_catalog_slot=current)
    return run.receipt


def main(argv=None):
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('--platform', choices=HELPERS, required=True)
    p.add_argument('--session', required=True)
    p.add_argument('--output', type=Path, help='new durable receipt directory for a mutation')
    subs = p.add_subparsers(dest='action', required=True)
    for action in ACTIONS:
        sub = subs.add_parser(action)
        if action in TARGET_ACTIONS:
            sub.add_argument('slot', type=slot_selector)
        if action == 'sequence':
            sub.add_argument('plan', type=Path, help='JSON matrix with an ordered steps list and a verified return slot')
            sub.add_argument('--boot-timeout-s', type=int, default=180)
            sub.add_argument('--operator-key', type=Path, help='v3 operator key for the sequence boots')
        if action == 'activate':
            sub.add_argument('--restart', action='store_true')
            sub.add_argument('--verified-only', action='store_true', help='require an already verified slot')
            sub.add_argument('--boot-timeout-s', type=int, default=180)
            sub.add_argument('--operator-key', type=Path, help='v3 operator key for the target boot')
    args = p.parse_args(argv)
    if args.action != 'list' and args.output is None:
        p.error('--output is required for a catalog mutation')
    if args.action == 'activate' and args.operator_key and not args.restart:
        p.error('--operator-key requires --restart')
    run = Run(Hardware(), args.output)
    try:
        if args.action == 'sequence':
            result = execute_sequence(run, args.platform, args.session, args.plan, manage,
                                      boot_timeout=args.boot_timeout_s, operator_key=args.operator_key)
        else:
            result = manage(run, args.platform, args.session, args.action, getattr(args, 'slot', None),
                            restart=getattr(args, 'restart', False),
                            boot_timeout=getattr(args, 'boot_timeout_s', 180),
                            operator_key=getattr(args, 'operator_key', None),
                            verified_only=getattr(args, 'verified_only', False))
    except KeyboardInterrupt:
        if run.receipt:
            run.save(state='interrupted')
        return 130
    except (OSError, RuntimeError, ValueError, KeyError) as error:
        if run.receipt:
            state = 'restart_rejected' if isinstance(error, RestartRejected) else 'needs_inspection'
            run.save(state=state, error=str(error))
        print(json.dumps(run.receipt or {'state': 'refused', 'error': str(error)}, indent=2))
        return 1
    print(json.dumps(result, indent=2))
    return 1 if result.get('state') in ('new_boot_unexpected', 'sequence_failed') else 0


if __name__ == '__main__':
    sys.exit(main())
