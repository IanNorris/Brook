"""Run an operator-supplied boot test matrix over the guarded catalog API."""

import json
import time

from boot_catalog_protocol import Catalog, SELECTOR, checked_catalog_boot
from jobs import request_bytes
from rtx_smoke_update import JobWaitExpired, Run


MAX_STEPS = 64
MAX_TIMEOUT = 900
IDENTITY = ('id', 'kernel_sha256', 'initrd_sha256')


def read_plan(path):
    with path.open('rb') as stream:
        data = stream.read(65537)
    if len(data) > 65536:
        raise ValueError('Sequence plans are limited to 64 KiB')
    plan = json.loads(data)
    if not isinstance(plan, dict) or set(plan) != {'return', 'steps'}:
        raise ValueError('Sequence plans require return and steps fields')
    steps = plan['steps']
    if not isinstance(steps, list) or not 1 <= len(steps) <= MAX_STEPS:
        raise ValueError(f'A sequence requires 1–{MAX_STEPS} steps')
    selectors = [plan['return']]
    for step in steps:
        if not isinstance(step, dict) or 'slot' not in step or set(step) - {'slot', 'hook', 'timeout_s'}:
            raise ValueError('A step requires slot and can specify hook and timeout_s')
        selectors.append(step['slot'])
        if 'timeout_s' in step and (type(step['timeout_s']) is not int
                                    or not 1 <= step['timeout_s'] <= MAX_TIMEOUT):
            raise ValueError(f'Step timeouts must be 1–{MAX_TIMEOUT} seconds')
        if 'hook' in step:
            request_bytes(step['hook'], cwd='/tmp', uid=1000)
    if any(not isinstance(selector, str) or not SELECTOR.fullmatch(selector) for selector in selectors):
        raise ValueError('Use catalog IDs or unique slot names in a sequence')
    return plan


def resolve(rows, selector):
    found = [row for row in rows if row['id'] == selector]
    if not found:
        found = [row for row in rows if row['name'] == selector]
    if len(found) != 1:
        raise ValueError(f'Sequence slot {selector!r} must match exactly one catalog entry')
    return found[0]


def run_hook(child, session, argv, timeout):
    data = child.slot_session(session, mutate=True)
    timed_out = False
    try:
        ident, observed = child.job(session, argv, timeout=timeout, name='hook', uid=1000)
    except JobWaitExpired as error:
        ident, observed = child.receipt['hook_id'], error.observation
        timed_out = True
    if (observed.get('operation_id') != ident or observed.get('session') != session
            or observed.get('guest_boot_id') != data['guest_boot_id']
            or observed.get('cached') or observed.get('observation_error')
            or observed.get('state') not in (
                ('running',) if timed_out else ('completed', 'failed', 'rejected'))):
        raise RuntimeError(f'Hook {ident} lost evidence for the pinned guest boot')
    if timed_out:
        # The next checked restart disposes of unfinished work.
        return {'state': 'timeout', 'operation_id': ident, 'result': observed}
    exit_status = observed.get('exit') or {}
    success = observed['state'] == 'completed' and exit_status.get('code') == 0
    return {'state': 'passed' if success else 'failed', 'operation_id': ident,
            'result': observed}


def attest_running(run, catalog, session, target, activation, boot, *, require_active=True):
    before = run.slot_session(session, mutate=True)
    guest = before['guest_capabilities']
    inventory = catalog.inventory(session)
    current = resolve(inventory['slots'], target['id'])
    if (before['guest_boot_id'] != boot or (require_active and inventory['active'] != target['id'])
            or any(current[field] != target[field] for field in IDENTITY)
            or (target['verified_order'] and not current['verified_order'])
            or not checked_catalog_boot(guest, inventory['running'], *(target[field] for field in IDENTITY),
                                        runtime_initrd_sha256=activation.get('running_initrd_sha256'))):
        raise RuntimeError('Expected sequence slot is not active on the authenticated boot')


def execute_sequence(run, platform, session, path, activate, *, boot_timeout=180,
                     operator_key=None, new_run=Run, sleep=time.sleep):
    """Synchronously advance on a single authenticated machine.

    The latest boot and the intent for every mutation are persisted. An I/O
    failure leaves the receipts for inspection and never repeats the mutation.
    """
    if not 1 <= boot_timeout <= MAX_TIMEOUT:
        raise ValueError(f'Boot observation timeout must be 1–{MAX_TIMEOUT} seconds')
    plan = read_plan(path)
    catalog = Catalog(run, platform)
    original = run.slot_session(session, mutate=True)
    inventory = catalog.inventory(session)
    slots = inventory['slots']
    restore = resolve(slots, plan['return'])
    if not restore['verified_order']:
        raise ValueError('The return slot must already be verified')
    schedule = [{**step, 'slot': resolve(slots, step['slot'])} for step in plan['steps']]
    previous = inventory['running']
    for step in schedule:
        target = step['slot']
        if target['id'] == previous and not target['verified_order']:
            raise ValueError('Place another slot between boots of the same unverified trial')
        previous = target['id']
    intents = [{'target': step['slot'], 'state': 'queued',
                **{key: step[key] for key in ('hook', 'timeout_s') if key in step}}
               for step in schedule]
    run.output.mkdir(parents=True, exist_ok=False, mode=0o700)
    run.save(state='sequence_running', platform=platform, session=session,
             guest_boot_id=original['guest_boot_id'], steps=intents, return_slot=restore)
    boot = original['guest_boot_id']
    unfinished_hook = False
    failed = False
    for index, entry in enumerate([*intents, {'target': restore, 'state': 'queued'}], 1):
        returning = index > len(intents)
        if returning:
            run.save(return_step=entry)
        entry.update(state='activating', receipt=f'{index:03d}' + ('-return' if returning else ''))
        run.save()
        child = new_run(run.bridge, run.output / entry['receipt'])
        target = entry['target']
        activation = activate(child, platform, session, 'activate', target['id'], expected=target,
                              restart=True, boot_timeout=boot_timeout, operator_key=operator_key,
                              verified_only=returning, restart_if_running=not returning or unfinished_hook)
        state = activation['state']
        if state == 'new_boot_verified':
            session, boot = activation['new_session'], activation['new_guest_boot_id']
            run.save(session=session, guest_boot_id=boot)
        elif state == 'new_boot_unexpected' and not returning:
            session, boot = activation['new_session'], activation['new_guest_boot_id']
            run.save(session=session, guest_boot_id=boot)
            # A firmware fallback may advance the matrix only when it
            # actually booted a previously verified, preflight-known pair.
            fallback = next((row for row in slots if row['id'] == activation['new_catalog_slot']
                             and row['verified_order']), None)
            if fallback is None or fallback['id'] == target['id']:
                raise RuntimeError('Unexpected sequence boot; inspect the activation receipt before proceeding')
            attest_running(run, catalog, session, fallback, {}, boot, require_active=False)
            entry.update(state='failed', reason='firmware_fallback', fallback_slot=fallback['id'],
                         session=session, guest_boot_id=boot)
            failed = True
            unfinished_hook = False
            run.save()
            continue
        elif state != 'already_running':
            if activation.get('new_session'):
                run.save(session=activation['new_session'], guest_boot_id=activation['new_guest_boot_id'])
            raise RuntimeError('Unexpected sequence return boot; inspect the activation receipt')

        attest_running(run, catalog, session, target, activation['target'], boot)
        entry.update(state='running', session=session, guest_boot_id=boot)
        run.save()
        if 'hook' in entry:
            hook = run_hook(child, session, entry['hook'], entry.get('timeout_s', 60))
            entry.update(state=hook['state'], hook_result=hook)
            attest_running(run, catalog, session, target, activation['target'], boot)
        elif 'timeout_s' in entry:
            sleep(entry['timeout_s'])
            attest_running(run, catalog, session, target, activation['target'], boot)
            entry['state'] = 'elapsed'
        else:
            entry['state'] = 'booted'
        failed |= entry['state'] in ('timeout', 'failed')
        unfinished_hook = entry['state'] == 'timeout'
        if returning:
            entry['state'] = 'restored'
        run.save()
    run.save(state='sequence_failed' if failed else 'sequence_complete')
    return run.receipt
