import hashlib
import json
from pathlib import Path
import sys

out, builder, kernel_tip, builder_tip, old_image = sys.argv[1:]
out, builder, old_image = Path(out), Path(builder), Path(old_image)
sys.path.insert(0, str(builder/'scripts'))
from boot_module_requirements import fat_read
from bridge_keyless_image import fat_entries
from build_dell_generic_initrd import DIAGNOSTIC_PROFILE, DIAGNOSTIC_XHCI, XHCI_SKIP_MARKER, XHCI_SKIP_PROFILE, verify_initrd

def sha(data):
    return hashlib.sha256(data).hexdigest()

normal = out/'normal/INITRD.IMG'
skip = out/'skip/INITRD.IMG'
verify_initrd(normal.read_bytes(), profile=DIAGNOSTIC_PROFILE)
verify_initrd(skip.read_bytes(), profile=XHCI_SKIP_PROFILE)
for image in (normal, skip):
    try:
        verify_initrd(image.read_bytes(), profile='default')
    except ValueError as error:
        assert 'does not match' in str(error)
    else:
        raise AssertionError('diagnostic arm accepted as Recovery/default')

a, b = set(fat_entries(normal)), set(fat_entries(skip))
assert b-a == {'::/'+XHCI_SKIP_MARKER.lower()} or {x.upper() for x in b-a} == {'::/'+XHCI_SKIP_MARKER}
assert a <= b
assert fat_read(skip, '/'+XHCI_SKIP_MARKER) == b'1\n'
modules = {'DRIVERS/XHCI.MOD': 'xhci_bootstrap.mod', 'DRIVERS/PS2_KBD.MOD': 'ps2_kbd.mod',
           'DRIVERS/PS2_MOUSE.MOD': 'ps2_mouse.mod', 'DRIVERS/SCHED_EEVDF.MOD': 'sched_eevdf.mod',
           DIAGNOSTIC_XHCI: 'xhci.mod'}
assert {('::/'+m).upper() for m in modules} <= {x.upper() for x in a}
for entry in sorted(x for x in a if not x.endswith('/')):
    member = entry[2:]
    original = fat_read(normal, member)
    assert original == fat_read(skip, member), member
    name = member.removeprefix('/').upper()
    if name in modules:
        assert original == (out/'modules'/modules[name]).read_bytes(), member
    else:
        assert original == fat_read(old_image, member), member

kernel = (out/'BROOK.elf').read_bytes()
record = {'scope': 'unsigned Dell input diagnostic inputs, no boot proof', 'kernel_source': kernel_tip,
          'installer_source': builder_tip, 'kernel_bytes': len(kernel), 'kernel_sha256': sha(kernel),
          'normal_initrd_sha256': sha(normal.read_bytes()), 'skip_initrd_sha256': sha(skip.read_bytes()),
          'only_fat_member_delta': XHCI_SKIP_MARKER, 'reference_initrd_sha256': sha(old_image.read_bytes()),
          'modules': {m.name: sha(m.read_bytes()) for m in sorted((out/'modules').glob('*.mod'))}}
(out/'MODULES.json').write_text(json.dumps(record, indent=2)+'\n')
print(json.dumps(record, indent=2))
