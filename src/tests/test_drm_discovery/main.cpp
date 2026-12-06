#include "../../kernel/src/drm_discovery.h"

#include <cassert>
#include <cstring>

using brook::DrmDiscoveryNode;
using brook::DrmSysKind;

int main()
{
    DrmDiscoveryNode missing{};
    assert(missing.Lookup("/sys/class/drm/renderD128").kind == DrmSysKind::Missing);
    assert(missing.Lookup("/sys/bus/pci/devices/0000:02:00.0/class").kind == DrmSysKind::Missing);

    DrmDiscoveryNode virtio{};
    virtio.Set(128, "renderD128", "virtio_gpu", 1, 7, 2, 0x1af4, 0x1050, 0x1af4, 0x1100, 9, 0x0380a5);
    const auto link = virtio.Lookup("/sys/dev/char/226:128");
    assert(link.minor == 128 && link.kind == DrmSysKind::Link);
    assert(!strcmp(link.text, "/sys/devices/pci0000:00/0000:01:07.2/drm/renderD128"));
    assert(virtio.Lookup(link.text).kind == DrmSysKind::Directory);
    const auto device = virtio.Lookup("/sys/class/drm/renderD128/device");
    assert(device.kind == DrmSysKind::Link);
    assert(!strcmp(device.text, "/sys/devices/pci0000:00/0000:01:07.2"));
    assert(!strcmp(virtio.Lookup("/sys/dev/char/226:128/device/vendor").text, "0x1af4\n"));
    assert(!strcmp(virtio.Lookup("/sys/devices/pci0000:00/0000:01:07.2/revision").text, "0x09\n"));
    const auto pci = virtio.Lookup("/sys/bus/pci/devices/0000:01:07.2");
    assert(pci.kind == DrmSysKind::Link && pci.minor == 128);
    assert(!strcmp(pci.text, device.text));
    assert(!strcmp(virtio.Lookup("/sys/bus/pci/devices/0000:01:07.2/class").text, "0x0380a5\n"));
    assert(!strcmp(virtio.Lookup("/sys/devices/pci0000:00/0000:01:07.2/class").text, "0x0380a5\n"));
    assert(!strcmp(virtio.Lookup("/sys/class/drm/renderD128/device/uevent").text,
                   "DRIVER=virtio_gpu\nPCI_SLOT_NAME=0000:01:07.2\n"));
    assert(!strcmp(virtio.Lookup("/sys/class/drm/renderD128/device/subsystem").text, "/sys/bus/pci"));
    assert(!strcmp(virtio.Lookup("/sys/class/drm/renderD128/device/driver").text,
                   "/sys/bus/pci/drivers/virtio_gpu"));
    assert(!strcmp(virtio.Lookup("/sys/class/drm/renderD128/dev").text, "226:128\n"));
    assert(virtio.Lookup("/sys/class/drm/renderD1289").kind == DrmSysKind::Missing);
    assert(virtio.Lookup("/sys/dev/char/226:129").kind == DrmSysKind::Missing);
    assert(virtio.Lookup("/sys/dev/char/226:128/device/uevent/other").kind == DrmSysKind::Missing);
    assert(virtio.Lookup("/sys/bus/pci/devices/0000:01:07.1/class").kind == DrmSysKind::Missing);

    DrmDiscoveryNode intel{};
    intel.Set(129, "renderD129", "i915", 0, 2, 0, 0x8086, 0x1616, 0x1028, 0x0665, 9, 0x030000);
    assert(!strcmp(intel.Lookup("/sys/class/drm/renderD129/device/subsystem_device").text, "0x0665\n"));
    assert(!strcmp(intel.Lookup("/sys/class/drm/renderD129/device/class").text, "0x030000\n"));

    DrmDiscoveryNode nvidia{};
    nvidia.Set(130, "renderD130", "nouveau", 2, 0, 0, 0x10de, 0x1e87, 0x19da, 0x3500, 0xa1, 0x030000);
    assert(!strcmp(nvidia.Lookup("/sys/dev/char/226:130/device/driver").text, "/sys/bus/pci/drivers/nouveau"));
    assert(!strcmp(nvidia.Lookup("/sys/dev/char/226:130/device/class").text, "0x030000\n"));
    assert(!strcmp(nvidia.Lookup("/sys/bus/pci/devices/0000:02:00.0/class").text, "0x030000\n"));
    assert(!strcmp(nvidia.Lookup("/sys/bus/pci/devices/0000:02:00.0/vendor").text, "0x10de\n"));
    assert(!strcmp(nvidia.Lookup("/sys/bus/pci/devices/0000:02:00.0/device").text, "0x1e87\n"));
    assert(!strcmp(nvidia.Lookup("/sys/bus/pci/devices/0000:02:00.0/subsystem_vendor").text, "0x19da\n"));
    assert(nvidia.Lookup("/sys/bus/pci/devices/0000:02:00.01/class").kind == DrmSysKind::Missing);
    assert(nvidia.Lookup("/sys/class/drm/card0/device/class").kind == DrmSysKind::Missing);
}
