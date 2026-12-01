"""Host validation for the boot-pinned catalog helpers."""

import json
import re


HELPERS = {'rtx': '/boot/HWRTXUP.ELF', 'dell': '/boot/HWUPSYS.ELF'}
CATALOG_ID = re.compile(r'(?!0{16})[0-9a-f]{16}\Z')
SHA256 = re.compile(r'[0-9a-f]{64}\Z')
SELECTOR = re.compile(r'[A-Za-z0-9._-]{1,47}\Z')
U64_MAX = (1 << 64) - 1


def is_id(value):
    return isinstance(value, str) and CATALOG_ID.fullmatch(value) is not None


def is_sha256(value):
    return isinstance(value, str) and SHA256.fullmatch(value) is not None


def is_uint(value):
    return type(value) is int and 0 <= value <= U64_MAX


def safe_string(value, limit, *, empty=False):
    return (isinstance(value, str) and (empty or bool(value)) and len(value) <= limit
            and all(32 <= ord(ch) < 127 for ch in value))


def validate_dell_metadata(fields):
    name, tag, commit, epoch = fields
    if (not SELECTOR.fullmatch(name) or name.startswith('-')
            or not re.fullmatch(r'[A-Za-z0-9._-]{1,31}', tag)
            or not re.fullmatch(r'(?:[0-9a-f]{7,40}|-)', commit)
            or not re.fullmatch(r'[0-9]{1,20}', epoch) or not is_uint(int(epoch))):
        raise ValueError('Invalid Dell catalog name, tag, commit or build time')
    return name, tag, commit, epoch


def read_record(text, prefix):
    matches = [line[len(prefix) + 1:] for line in text.splitlines()
               if line.startswith(prefix + ' ')]
    if len(matches) != 1:
        raise ValueError(f'Expected one {prefix} record')
    value = json.loads(matches[0])
    if not isinstance(value, dict):
        raise ValueError(f'Invalid {prefix} record')
    return value


def parse_page(text, platform, offset, generation):
    page = read_record(text, 'BOOT_CATALOG')
    if (page.get('platform') != platform or not is_uint(page.get('generation'))
            or (offset != 0 and page['generation'] != generation)
            or any(field not in page or (page[field] is not None and not is_id(page[field]))
                   for field in ('active', 'running'))
            or not is_uint(page.get('free_bytes')) or type(page.get('space_warning')) is not bool):
        raise ValueError('Invalid catalog page header or catalog changed during listing')
    slots, cursor = page.get('slots'), page.get('next')
    if ('next' not in page or not isinstance(slots, list)
            or (cursor is not None and (not is_uint(cursor) or not slots
                                        or cursor != offset + len(slots)))):
        raise ValueError('Invalid catalog page cursor')
    for slot in slots:
        if (not isinstance(slot, dict) or not is_id(slot.get('id'))
                or not safe_string(slot.get('name'), 47)
                or not safe_string(slot.get('tag'), 31, empty=True)
                or not safe_string(slot.get('commit'), 47, empty=True)
                or any(field not in slot or (slot[field] is not None and
                       (not is_uint(slot[field]) or not slot[field]))
                       for field in ('build_time', 'verified_date'))
                or not is_uint(slot.get('verified_order'))
                or (slot['verified_date'] is not None and not slot['verified_order'])
                or (slot.get('manual_approved_date') is not None and
                    (not is_uint(slot['manual_approved_date']) or
                     not slot['manual_approved_date'] or not slot['verified_order']))
                or type(slot.get('pinned')) is not bool
                or any(not is_sha256(slot.get(field)) for field in ('kernel_sha256', 'initrd_sha256'))):
            raise ValueError('Invalid catalog slot record')
    return page


def parse_action(text, action, selector=None):
    result = read_record(text, 'BOOT_CATALOG_ACTION')
    slot = result.get('id')
    requires_slot = action in ('activate', 'verify', 'pin', 'unpin', 'remove')
    if ('id' not in result or result.get('action') != action
            or (not is_id(slot) and (slot is not None or requires_slot))
            or type(result.get('restart_required')) is not bool
            or (action != 'activate' and result['restart_required'])
            or (is_id(selector) and slot != selector)):
        raise ValueError('Invalid catalog action result or unexpected slot')
    if action == 'activate':
        if (not safe_string(result.get('name'), 47)
                or any(not is_sha256(result.get(field))
                       for field in ('kernel_sha256', 'initrd_sha256'))
                or (selector is not None and not is_id(selector) and result['name'] != selector)):
            raise ValueError('Invalid activation identity')
        runtime = result.get('running_initrd_sha256')
        if runtime is not None and not is_sha256(runtime):
            raise ValueError('Invalid expected runtime initrd digest')
    return result


def complete_job(job, session, boot, operation):
    stdout = job.get('stdout') or {}
    return (job.get('state') == 'completed' and job.get('session') == session
            and job.get('guest_boot_id') == boot and job.get('operation_id') == operation
            and not job.get('cached') and not job.get('observation_error')
            and (job.get('exit') or {}).get('code') == 0 and stdout.get('eof')
            and not stdout.get('gaps') and not stdout.get('dropped_bytes')
            and not stdout.get('read_error') and not stdout.get('read_timed_out')
            and stdout.get('requested_offset', 0) == 0 and stdout.get('start_offset', 0) == 0)


class Catalog:
    def __init__(self, run, platform):
        self.run = run
        self.platform = platform
        self.helper = HELPERS[platform]

    def job(self, session, data, action, *args):
        argv = [self.helper, '--catalog', action, *args]
        ident, result = self.run.job(session, argv, name=None if action == 'list' else action + '_catalog_job')
        stdout = result.get('stdout') or {}
        if not complete_job(result, session, data['guest_boot_id'], ident):
            if action != 'list':
                self.run.save(catalog_job=result)
            detail = ((result.get('stderr') or {}).get('text') or stdout.get('text') or '').strip()
            raise RuntimeError(f'Catalog {action} failed or returned incomplete evidence. Inspect job {ident}. {detail}')
        if action != 'list':
            self.run.save(catalog_job=result)
        return stdout['text']

    def first_page(self, session, data=None):
        data = data or self.run.slot_session(session)
        return self.page(session, data, 0, 0)

    def page(self, session, data, offset, generation):
        text = self.job(session, data, 'list', str(offset), str(generation))
        return parse_page(text, self.platform, offset, generation)

    def inventory(self, session):
        data = self.run.slot_session(session)
        first = self.first_page(session, data)
        slots = list(first['slots'])
        page = first
        while page['next'] is not None:
            page = self.page(session, data, page['next'], first['generation'])
            if any(page[field] != first[field] for field in ('active', 'running')):
                raise ValueError('Catalog boot identities changed during listing')
            slots.extend(page['slots'])
        ids = {slot['id'] for slot in slots}
        if len(ids) != len(slots) or (first['active'] is not None and first['active'] not in ids):
            raise ValueError('Catalog has duplicate IDs or its active slot is missing')
        return {**first, 'slots': slots, 'next': None}

    def action(self, session, data, action, selector=None):
        if selector is not None and (not isinstance(selector, str) or not SELECTOR.fullmatch(selector)):
            raise ValueError('Use a slot ID or name from catalog list')
        args = (selector,) if selector is not None else ()
        return parse_action(self.job(session, data, action, *args), action, selector)


def checked_catalog_boot(guest, running, slot, kernel_sha256, initrd_sha256, *, runtime_initrd_sha256=None):
    if (guest.get('initrd_sha256') != (runtime_initrd_sha256 or initrd_sha256)
            or (guest.get('kernel_sha256') is not None and guest['kernel_sha256'] != kernel_sha256)):
        return False
    return running == slot
