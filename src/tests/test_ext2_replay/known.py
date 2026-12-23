"""Bugs of the C++ driver, each shown on the smallest list that has it.

A case in CASES that no longer reproduces fails, so that whoever fixes the bug
moves it to FIXED, where it may never show again. A port passes --variant
<name>: then no case may show its bug.
"""
import struct

import image
from model import Model
import run as runner


def replay(bench, name, data, lines, mode='direct'):
    """Runs a list on image bytes; returns (results by line, Log, final path)."""
    directory = bench.scratch / f'known-{name}'
    directory.mkdir(exist_ok=True)
    listed = directory / 'list.ops'
    listed.write_text('\n'.join(lines) + '\n')
    start = directory / 'start.img'
    start.write_bytes(data)
    bench.fixtures[f'known-{name}'] = start
    out, results, error = bench.replay(f'known-{name}', runner.List(listed), f'known-{name}', mode)
    if error:
        raise RuntimeError(error)
    return [results[i + 1] for i in range(len(lines))], runner.Log(out / 'log.bin', 4096), out / 'final.img'


def fixture(bench, name='4k'):
    return bench.fixture(name).read_bytes()


def custom(bench, name, size, arguments, blocks=None):
    path = bench.scratch / f'{name}.img'
    image.make_custom(path, size, arguments, blocks=blocks)
    return path


def rename_fifo(bench):
    _, _, final = replay(bench, 'fifo', fixture(bench), ['fifo /pipe 600', 'rename /pipe /moved'])
    code, text = image.e2fsck(final, '-fn')
    return code != 0, next((l for l in text.splitlines() if 'filetype' in l), text[-200:])


def removed_space(bench):
    results, _, _ = replay(bench, 'orphan', fixture(bench), [
        'create /open 644', 'create /big 644', 'open h /open', 'fill /big 65536 1', 'unlink /big', 'append h 4096 2', 'sync', 'append h 4096 2'])
    return results[5] == -28 and results[7] == 4096, f'append right after removing {results[3]} bytes: {results[5]}; after a sync: {results[7]}'


def full_disk_errors(bench):
    results, _, _ = replay(bench, 'mkdir-full', fixture(bench), ['create /big 644', 'fill /big 4096 1', 'mkdir /d 755'])
    return results[2] == -1, f'mkdir on a full disk returns {results[2]} (EPERM); ENOSPC is -28'


def failed_create_leaves_inode(bench):
    # The directory needs a second block for the last names, and there is none.
    names = [f'/{"n" * 200}{i:02}' for i in range(25)]
    results, _, final = replay(bench, 'create-full', fixture(bench), ['create /big 644', 'fill /big 4096 1', *(f'create {n} 644' for n in names)])
    failed = [r for r in results[2:] if r]
    code, text = image.e2fsck(final, '-fn')
    return bool(failed) and code != 0, f'{len(failed)} creates failed with {sorted(set(failed))}; e2fsck -fn {code}, {text.count("Unattached inode")} inodes left over'


def extra_group(bench):
    # 32 groups fill one 1 KiB descriptor block; the driver counts 33 groups
    # and takes the 33rd descriptor from the block bitmap behind it. That
    # bitmap has to be in use for its bytes to read as a count of free blocks,
    # and the driver has to be mounted again to read them.
    path = custom(bench, 'groups33', (32 * 256 + 1) * 1024, ['-b', '1024', '-g', '256', '-I', '128', '-N', '512', '-O', 'none,filetype,sparse_super'], 32 * 256 + 1)
    _, _, middle = replay(bench, 'groups33', path.read_bytes(), ['create /a 644', 'append /a 400000 1'])
    before = image.e2fsck(middle, '-fn')[0]
    _, _, final = replay(bench, 'groups33-again', middle.read_bytes(), ['create /b 644', 'append /b 5000 1'])
    free = struct.unpack_from('<I', final.read_bytes(), 1024 + 12)[0]
    return not before and free > 32 * 256 + 1, f'after a second mount the superblock says {free} free of {32 * 256 + 1} blocks'


def inherited_attributes(bench):
    path = custom(bench, 'attributes', 16 << 20, ['-b', '4096', '-I', '256', '-N', '1024'])
    image.debugfs(path, 'write /dev/null old', 'ea_set old user.secret value', write=True)
    data = path.read_bytes()
    _, _, final = replay(bench, 'attributes', data, ['unlink /old', 'create /new 644'])
    listed = image.debugfs(final, 'ea_list new')
    return 'user.secret' in listed, 'a new file carries the attributes of the removed one: ' + ' '.join(listed.split())[-60:]


def leaked_attribute_block(bench):
    path = custom(bench, 'acl', 16 << 20, ['-b', '4096', '-I', '128', '-N', '1024'])
    image.debugfs(path, 'write /dev/null old', 'ea_set old user.secret value', write=True)
    _, _, final = replay(bench, 'acl', path.read_bytes(), ['unlink /old'])
    code, text = image.e2fsck(final, '-fn')
    return code != 0, next((l for l in text.splitlines() if 'bitmap' in l), text[-200:])


def symlink_with_attributes(bench):
    # With an attribute block i_blocks is not 0, and the driver takes the
    # target's text for block numbers.
    path = custom(bench, 'linkattr', 16 << 20, ['-b', '4096', '-I', '128', '-N', '1024'])
    image.debugfs(path, 'symlink old target', 'ea_set old security.label value', write=True)
    results, _, _ = replay(bench, 'linkattr', path.read_bytes(), ['unlink /old', 'sync'])
    return results != [0, 0], f'unlink of such a link and the sync after it return {results}'


def subdirectory_limit(bench):
    data = bytearray(fixture(bench))
    struct.pack_into('<H', data, image.Super(data).inode_offset(data, 2) + 26, 65535)
    results, _, _ = replay(bench, 'links', bytes(data), ['mkdir /d 755', 'create /f 644'])
    return results == [0, -2], f'mkdir in a directory with 65,535 links returns {results[0]}; the next create there {results[1]}'


def listing_hides_errors(bench):
    lines = ['mkdir /d 755'] + [f'create /d/{"n" * 200}{i} 644' for i in range(40)] + ['sync', 'list /d']
    results, _, final = replay(bench, 'listing', fixture(bench), lines)
    data = bytearray(final.read_bytes())
    reader = image.Reader(final)
    number = reader.resolve('/d')
    reader.close()
    struct.pack_into('<I', data, image.Super(data).inode_offset(data, number) + 44, 0xfffffff0)   # its second block
    broken, _, _ = replay(bench, 'listing2', bytes(data), ['list /d'])
    return 0 <= broken[0] < results[-1], f'{results[-1]} names; with an unreadable second block {broken[0]} names and no error'


def old_directory_handle(bench):
    lines = ['mkdir /d 755', 'opendir h /d'] + [f'create /d/{"n" * 200}{i} 644' for i in range(40)] + ['list h', 'list /d', 'close h']
    results, _, _ = replay(bench, 'rewind', fixture(bench), lines)
    return results[-3] < results[-2], f'a directory opened before it grew lists {results[-3]} names after a rewind, a new handle {results[-2]}'


def clean_flag(bench):
    """What a USB stick looks like when it is pulled out inside five seconds."""
    lines = ['create /first 644', 'append /first 200000 1', 'mkdir /more 755']
    _, log, _ = replay(bench, 'pulled', fixture(bench), lines)
    data = bytearray(fixture(bench))
    for offset, size, at in log.pieces[:log.done[-1][0]]:
        data[offset:offset + size] = log.data[at:at + size]
    state = struct.unpack_from('<H', data, 1024 + 58)[0]
    _, _, final = replay(bench, 'pulled-again', bytes(data), ['create /second 644', 'append /second 200000 2', 'sync'])
    model = Model()
    model.apply(['create', '/first', '644'], 0)
    model.apply(['append', '/first', '200000', '1'], 200000)
    tree = image.tree(final)
    whole = tree.get('/first') == model.tree()['/first']
    return state == 1 and not whole, f's_state is {state} (clean) after the pull; the next session writes over /first: {"whole" if whole else "destroyed"}'


CASES = [rename_fifo, failed_create_leaves_inode, removed_space, full_disk_errors, inherited_attributes, leaked_attribute_block,
         symlink_with_attributes, subdirectory_limit, listing_hides_errors, old_directory_handle, clean_flag]


FIXED = [extra_group]


def run(bench):
    for case in CASES + FIXED:
        fixed = case in FIXED or bench.arguments.variant != 'cpp'
        if bench.arguments.only not in case.__name__:
            continue
        shown, text = case(bench)
        print(f'{case.__name__}: {"SHOWN" if shown else "not shown"}: {text}')
        if shown == fixed:
            bench.fail(f'{case.__name__}: ' + ('still there' if fixed else 'no longer shown; move it to FIXED'))
