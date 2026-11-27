#include "../../kernel/src/drm_discovery.h"

#include <cassert>
#include <cstring>

using brook::DrmDiscoveryNode;
using brook::DrmSysKind;

int main()
{
    DrmDiscoveryNode missing{};
    assert(missing.Lookup("/sys/class/drm/renderD128").kind == DrmSysKind::Missing);

    DrmDiscoveryNode virtio{};
    virtio.Set(128, "renderD128", "virtio_gpu", 1, 7, 2, 0x1af4, 0x1050, 0x1af4, 0x1100, 9);
    const auto link = virtio.Lookup("/sys/dev/char/226:128");
    assert(link.minor == 128 && link.kind == DrmSysKind::Link);
    assert(!strcmp(link.text, "/sys/devices/pci0000:00/0000:01:07.2/drm/renderD128"));
    assert(virtio.Lookup(link.text).kind == DrmSysKind::Directory);
    const auto device = virtio.Lookup("/sys/class/drm/renderD128/device");
    assert(device.kind == DrmSysKind::Link);
    assert(!strcmp(device.text, "/sys/devices/pci0000:00/0000:01:07.2"));
    assert(!strcmp(virtio.Lookup("/sys/dev/char/226:128/device/vendor").text, "0x1af4\n"));
    assert(!strcmp(virtio.Lookup("/sys/devices/pci0000:00/0000:01:07.2/revision").text, "0x09\n"));
    assert(!strcmp(virtio.Lookup("/sys/class/drm/renderD128/device/uevent").text,
                   "DRIVER=virtio_gpu\nPCI_SLOT_NAME=0000:01:07.2\n"));
    assert(!strcmp(virtio.Lookup("/sys/class/drm/renderD128/device/subsystem").text, "/sys/bus/pci"));
    assert(!strcmp(virtio.Lookup("/sys/class/drm/renderD128/device/driver").text,
                   "/sys/bus/pci/drivers/virtio_gpu"));
    assert(!strcmp(virtio.Lookup("/sys/class/drm/renderD128/dev").text, "226:128\n"));
    assert(virtio.Lookup("/sys/class/drm/renderD1289").kind == DrmSysKind::Missing);
    assert(virtio.Lookup("/sys/dev/char/226:129").kind == DrmSysKind::Missing);
    assert(virtio.Lookup("/sys/dev/char/226:128/device/uevent/other").kind == DrmSysKind::Missing);

    DrmDiscoveryNode intel{};
    intel.Set(129, "renderD129", "i915", 0, 2, 0, 0x8086, 0x1616, 0x1028, 0x0665, 9);
    assert(!strcmp(intel.Lookup("/sys/class/drm/renderD129/device/subsystem_device").text, "0x0665\n"));

    DrmDiscoveryNode nvidia{};
    nvidia.Set(130, "renderD130", "nouveau", 2, 0, 0, 0x10de, 0x1e87, 0x19da, 0x3500, 0xa1);
    assert(!strcmp(nvidia.Lookup("/sys/dev/char/226:130/device/driver").text, "/sys/bus/pci/drivers/nouveau"));
}
