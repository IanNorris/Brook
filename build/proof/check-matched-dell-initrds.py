import hashlib
import json
from pathlib import Path
import sys

# Single normal Dell diagnostic arm: profile dell-diagnostic, matched full xHCI, USB hot-plug marker.
out, builder, kernel_tip, builder_tip, old_image = sys.argv[1:]
out, builder, old_image = Path(out), Path(builder), Path(old_image)
sys.path.insert(0, str(builder/'scripts'))
from boot_module_requirements import fat_read
from bridge_keyless_image import fat_entries
from build_dell_generic_initrd import (DIAGNOSTIC_PROFILE, DIAGNOSTIC_XHCI, USB_HOTPLUG_MARKER,
                                       XHCI_SKIP_MARKER, verify_initrd)

def sha(data):
    return hashlib.sha256(data).hexdigest()

normal = out/'normal/INITRD.IMG'
verify_initrd(normal.read_bytes(), profile=DIAGNOSTIC_PROFILE)
try:
    verify_initrd(normal.read_bytes(), profile='default')
except ValueError as error:
    assert 'does not match' in str(error) or 'only admitted' in str(error)
else:
    raise AssertionError('diagnostic arm accepted as Recovery/default')
entries = {x.upper() for x in fat_entries(normal)}
old = {x.upper() for x in fat_entries(old_image)}
assert entries - old == {'::/'+DIAGNOSTIC_XHCI, '::/'+USB_HOTPLUG_MARKER}, entries - old
assert '::/'+XHCI_SKIP_MARKER not in entries
assert fat_read(normal, '/'+USB_HOTPLUG_MARKER) == b'1\n'
modules = {'DRIVERS/XHCI.MOD': 'xhci_bootstrap.mod', 'DRIVERS/PS2_KBD.MOD': 'ps2_kbd.mod',
           'DRIVERS/PS2_MOUSE.MOD': 'ps2_mouse.mod', 'DRIVERS/SCHED_EEVDF.MOD': 'sched_eevdf.mod',
           DIAGNOSTIC_XHCI: 'xhci.mod'}
for entry in sorted(x for x in fat_entries(normal) if not x.endswith('/')):
    member = entry[2:]
    name = member.removeprefix('/').upper()
    data = fat_read(normal, member)
    if name in modules:
        assert data == (out/'modules'/modules[name]).read_bytes(), member
    elif name != USB_HOTPLUG_MARKER:
        assert data == fat_read(old_image, member), member

kernel = (out/'BROOK.elf').read_bytes()
record = {'scope': 'unsigned Dell input diagnostic input (single normal arm), no boot proof',
          'kernel_source': kernel_tip, 'installer_source': builder_tip, 'kernel_bytes': len(kernel),
          'kernel_sha256': sha(kernel), 'normal_initrd_sha256': sha(normal.read_bytes()),
          'profile': DIAGNOSTIC_PROFILE, 'fat_members_added_to_reference': [DIAGNOSTIC_XHCI, USB_HOTPLUG_MARKER],
          'reference_initrd_sha256': sha(old_image.read_bytes()),
          'modules': {m.name: sha(m.read_bytes()) for m in sorted((out/'modules').glob('*.mod'))}}
(out/'MODULES.json').write_text(json.dumps(record, indent=2)+'\n')
print(json.dumps(record, indent=2))
