#!/usr/bin/env python3
"""Validate explicit boot module requests against the files shipped in FAT."""
import re
import subprocess
import sys

_TOKEN = re.compile(r'\s*(?:"([^"]*)"|([^\s]+))')


def boot_tokens(line):
    offset = 0
    while match := _TOKEN.match(line, offset):
        quoted, bare = match.groups()
        if bare is not None and bare.startswith('#'):
            break
        yield quoted if quoted is not None else bare
        offset = match.end()


def fat_read(image, path):
    result = subprocess.run(['mtype', '-i', str(image), '::' + path], capture_output=True)
    return None if result.returncode else result.stdout


def validate_initrd(image):
    startup = fat_read(image, '/BOOT/INIT.RC') or b''
    requests = []
    if fat_read(image, '/ETC/sched-policy-eevdf') is not None:
        requests.append(('/etc/sched-policy-eevdf', ('/DRIVERS/sched_eevdf.mod',)))
    for number, line in enumerate(startup.decode('utf-8').splitlines(), 1):
        fields = list(boot_tokens(line))
        if len(fields) < 2:
            continue
        command, name = fields[:2]
        if command == 'sched' and name not in {'rr', 'yield-fast', 'wake-idle'}:
            if not re.fullmatch(r'[a-z0-9_]+', name):
                raise ValueError(f'INIT.RC line {number}: invalid scheduler policy {name!r}')
            modules = (f'/DRIVERS/sched_{name}.mod', f'/BOOT/DRIVERS/sched_{name}.mod')
        elif command == 'modload':
            modules = ('/' + name.lstrip('/'),)
        else:
            continue
        if len(fields) != 2 and fields[2:] != ['--optional']:
            raise ValueError(f'INIT.RC line {number}: use a module name and optional --optional marker')
        if fields[2:] != ['--optional']:
            requests.append((f'INIT.RC line {number}', modules))
    for source, modules in requests:
        if not any(fat_read(image, path) for path in modules):
            raise ValueError(f'{source}: required module missing from {image}: {" or ".join(modules)}')


if __name__ == '__main__':
    try:
        validate_initrd(sys.argv[1])
    except ValueError as error:
        raise SystemExit(str(error)) from error
