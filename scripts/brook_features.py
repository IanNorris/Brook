#!/usr/bin/env python3
"""Inspect and stage feature flags through an existing authenticated Brook session."""
import argparse
import errno
import hashlib
import json
from pathlib import Path
import re
import struct
import time

from rtx_smoke_update import Run, signing_key
from hardware import Hardware


COMMAND = 'bridge features list'
HISTORY_COMMAND = 'bridge features history'
HELPER = '/boot/HWRTXUP.ELF'
MAX_PAYLOAD = 4096
NAME = re.compile(r'[a-z][a-z0-9-]*\Z')
ACTOR = re.compile(r'[a-zA-Z0-9_.-]{1,31}\Z')
PROGRAM = re.compile(r'[a-zA-Z0-9_.-]{1,64}\Z')


def read_status(bridge, session):
    if bridge.load_session(session).get('auth_mode') != 'v3':
        raise ValueError('Features require an authenticated v3 session')
    status = bridge.command(session, COMMAND)
    if status.get('feature_api') != 1:
        raise RuntimeError(status.get('feature_error', 'Guest does not provide feature status'))
    return status


def read_history(bridge, session, limit=20, before=None):
    if bridge.load_session(session).get('auth_mode') != 'v3':
        raise ValueError('Features require an authenticated v3 session')
    if not 1 <= limit <= 100 or (before is not None and not 0 <= before < (1 << 64) - 1):
        raise ValueError('History limit must be 1–100 and the cursor must be a valid archive index')
    entries = []
    index = None if before is None else before - 1
    while len(entries) < limit and (index is None or index >= 0):
        command = HISTORY_COMMAND if index is None else f'{HISTORY_COMMAND} {index}'
        page = bridge.command(session, command)
        if page.get('feature_history_api') != 1:
            raise RuntimeError(page.get('feature_error', 'Guest does not provide feature history'))
        if page.get('empty') is True:
            index = -1
            break
        error = page.get('errno')
        if error is not None and error != errno.EBADMSG:
            raise OSError(error, 'Could not read the feature archive')
        actual = page.get('index')
        if not isinstance(actual, int) or not 0 <= actual < page.get('slots', 0) or (index is not None and actual != index):
            raise RuntimeError('Guest returned an invalid history cursor')
        entries.append({name: value for name, value in page.items() if name not in ('feature_history_api', 'slots')})
        index = actual - 1
    return {'entries': entries, 'next_before': index + 1 if index is not None and index >= 0 else None}


def valid_value(flag, value):
    kind = flag['kind']
    if kind == 'switch':
        return value in ('on', 'off')
    if kind == 'choice':
        return value in flag['choices'].split('|')
    if kind == 'unsigned':
        return (re.fullmatch(r'0|[1-9][0-9]*', value) is not None and
                len(value) <= 10 and int(value) <= flag['limit'])
    if kind == 'programs':
        return len(value) <= flag['limit'] and (not value or all(PROGRAM.fullmatch(part) for part in value.split(',')))
    return False


def prepare_values(status, action, edits):
    flags = {row['name']: row for row in status['flags']}
    values = {}
    for name, flag in flags.items():
        value = flag.get('saved_override', flag['boot_override'])
        if value is not None:
            values[name] = value
    if action == 'reset' and not edits:
        return {}
    touched = set()
    for edit in edits:
        if action == 'set':
            name, separator, value = edit.partition('=')
            if not separator:
                raise ValueError('Set values use NAME=VALUE')
        else:
            name = edit
        if name not in flags or name in touched or not NAME.fullmatch(name):
            raise ValueError(f'Unknown or repeated feature {name!r}')
        touched.add(name)
        if action == 'reset':
            values.pop(name, None)
        else:
            if flags[name].get('supported') is False or flags[name].get('application') == 'unavailable':
                raise ValueError(f'No feature control is available for {name} on this boot')
            if not valid_value(flags[name], value):
                raise ValueError(f'Invalid value for {name}')
            values[name] = value
    return values


def verify_applied_controls(before, observed, values):
    if observed.get('feature_controls') != 1:
        return
    rows = {row['name']: row for row in observed['flags']}
    for previous in before['flags']:
        name = previous['name']
        old_value = previous.get('saved_override', previous['boot_override'])
        value = values.get(name)
        if old_value == value:
            continue
        current = rows.get(name, {})
        expected = current.get('image_default') if value is None else value
        if (current.get('application') != 'live' or current.get('requested_value') != value or
                expected is None or current.get('applied_value') != expected):
            raise RuntimeError(f'Guest did not verify an effective live value for {name}')


def build_record(status, values, key, actor, now):
    esp = status.get('esp_guid_bytes')
    if not isinstance(esp, str) or not re.fullmatch(r'[0-9a-f]{32}', esp) or esp == '0'*32:
        raise ValueError('Guest did not report a valid loaded ESP identity')
    if not status.get('root_stick'):
        raise ValueError('Feature changes require the running root stick set')
    if not status.get('signer_configured'):
        raise ValueError('Guest image has no feature signing key configured')
    if status.get('safe_mode'):
        raise ValueError('Boot normally before proposing new settings')
    if status.get('unrecognized_overrides'):
        raise ValueError('Boot a set that recognizes all saved features before editing them')
    if status['phase'] in ('pending', 'booting'):
        raise ValueError('A feature trial is already pending or running')
    if not ACTOR.fullmatch(actor):
        raise ValueError('Actor must be a 1–31 character name using letters, numbers, ., _ or -')
    generation = max(status['known_good'], status['proposal'], status['boot_selected']) + 1
    if not 0 < generation < 1 << 64 or not 0 < now < 1 << 64:
        raise ValueError('Feature generation or request time is out of range')
    payload = ''.join(f'{name}={value}\n' for name, value in sorted(values.items())).encode('ascii')
    if len(payload) > MAX_PAYLOAD:
        raise ValueError('Feature values exceed the record size limit')
    header = struct.pack('<8sQ16sIIQ32s', b'BRKFEAT2', generation, bytes.fromhex(esp),
                         len(payload), 0, now, actor.encode('ascii'))
    signed = key.sign(header + payload)
    return generation, bytes(signed.message) + signed.signature


def stage(bridge, session, action, edits, update_key, actor, output):
    status = read_status(bridge, session)
    values = prepare_values(status, action, edits)
    generation, record = build_record(status, values, signing_key(update_key), actor, int(time.time()))
    output = Path(output)
    output.mkdir(mode=0o700)
    run = Run(bridge, output)
    digest = hashlib.sha256(record).hexdigest()
    run.save(state='prepared', session=session, action=action, generation=generation,
             esp_guid_bytes=status['esp_guid_bytes'], expected_revision=status['revision'],
             record_sha256=digest, values=values)
    encoded = record.hex()
    chunks = [encoded[i:i+512] for i in range(0, len(encoded), 512)]
    try:
        _, job = run.job(session, [HELPER, '--feature-stage-hex', *chunks], name='stage')
        code = job.get('exit', {}).get('code')
        if job.get('state') != 'completed' or code is None:
            run.save(stage_job=job)
            raise RuntimeError(f'Feature staging needs inspection. See {output / "receipt.json"}')
        if code != 0:
            run.save(state='refused', stage_job=job)
            raise RuntimeError(f'Guest refused feature staging. See {output / "receipt.json"}')
        run.save(state='staged_unverified', stage_job=job)
        observed = read_status(bridge, session)
        if (observed['proposal'], observed['proposal_sha256']) != (generation, digest):
            raise RuntimeError('Guest did not confirm the exact requested generation')
        if observed['phase'] == 'kept' and observed.get('runtime_commit') and observed['known_good'] == generation:
            verify_applied_controls(status, observed, values)
            run.save(state='applied', observed_revision=observed['revision'], reboot_required=False)
        elif observed['phase'] == 'pending':
            run.save(state='staged', observed_revision=observed['revision'], reboot_required=True)
        else:
            raise RuntimeError('Guest returned an unexpected feature outcome')
    except Exception:
        if run.receipt['state'] != 'refused':
            run.save(state='needs_inspection')
        raise
    return run.receipt


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--session', required=True, help='Existing v3 hardware bridge session ID')
    commands = parser.add_subparsers(dest='action', required=True)
    commands.add_parser('list', help='Read the currently selected settings and trial state')
    history = commands.add_parser('history', help='Read archived feature trials, newest first')
    history.add_argument('--limit', type=int, default=20)
    history.add_argument('--before', type=int, help='Continue from the previous response’s next_before cursor')
    for action in ('set', 'reset'):
        command = commands.add_parser(action, help=f'Submit a signed feature {action}')
        command.add_argument('edits', nargs='+' if action == 'set' else '*', metavar='NAME=VALUE' if action == 'set' else 'NAME')
        command.add_argument('--update-key', required=True, type=Path, help='Host-only RTX update key file')
        command.add_argument('--actor', required=True, help='Name recorded in the signed request')
        command.add_argument('--output', required=True, type=Path, help='New directory for the staging receipt')
    args = parser.parse_args()
    bridge = Hardware()
    try:
        if args.action == 'list':
            result = read_status(bridge, args.session)
        elif args.action == 'history':
            result = read_history(bridge, args.session, args.limit, args.before)
        else:
            result = stage(bridge, args.session, args.action, args.edits, args.update_key, args.actor, args.output)
    except (RuntimeError, ValueError, OSError) as error:
        parser.exit(1, f'{error}\n')
    print(json.dumps(result, indent=2))


if __name__ == '__main__':
    main()
