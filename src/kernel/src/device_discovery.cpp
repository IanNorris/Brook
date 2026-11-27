#include "device_discovery.h"

#include "mount_namespace.h"
#include "scheduler.h"
#include "serial.h"
#include "string.h"
#include "syscall_drm.h"
#include "syscall_netlink.h"
#include "tmpfs.h"
#include "udev_event.h"
#include "vfs.h"
#include "vfs_path.h"

namespace brook {
namespace {

constexpr uint16_t Directory = 0040555, Link = 0120777, File = 0100444;
Tmpfs* sysfs;
Tmpfs* database;
VfsPath sysfsAnchor, databaseAnchor;
uint64_t sequence = 0;

template <unsigned Capacity>
struct Text {
    char bytes[Capacity]{};
    unsigned size = 0;
    bool valid = true;

    void Add(const char* value)
    {
        while (*value) {
            if (size + 1 >= Capacity) { valid = false; return; }
            bytes[size++] = *value++;
        }
        bytes[size] = 0;
    }
    void Number(uint64_t value, unsigned base = 10, unsigned width = 1)
    {
        char reverse[24]{};
        unsigned count = 0;
        do {
            reverse[count++] = "0123456789ABCDEF"[value % base];
            value /= base;
        } while (value || count < width);
        while (count) {
            const char ch[] = {reverse[--count], 0};
            Add(ch);
        }
    }
    void Property(const char* name, const char* value)
    {
        Add(name);
        Add("=");
        Add(value);
        if (size + 1 >= Capacity) { valid = false; return; }
        ++size;
        bytes[size] = 0;
    }
};

const char* LastPart(const char* path)
{
    const char* leaf = path;
    while (*path) if (*path++ == '/') leaf = path;
    return leaf;
}

int Seed(Tmpfs* fs, const char* path, uint16_t mode, const char* text = nullptr,
         const void* bytes = nullptr, uint32_t count = 0)
{
    if (!fs) return -19;
    const int error = TmpfsSeedMetadata(fs, path, mode, text, bytes, count);
    if (error) SerialPrintf("DEVICE_DISCOVERY seed %s error=%d\n", path, error);
    return error;
}

int Child(Tmpfs* fs, const char* parent, const char* name, uint16_t mode,
          const char* value = nullptr, const void* bytes = nullptr, uint32_t count = 0)
{
    Text<128> path;
    path.Add(parent);
    path.Add("/");
    path.Add(name);
    if (!path.valid) return -36;
    return Seed(fs, path.bytes, mode, value, bytes, count);
}

int Attribute(const char* parent, const char* name, const char* value)
{
    return Child(sysfs, parent, name, File, nullptr, value, strlen(value));
}

int Mount(Tmpfs* fs, const char* path, VfsPath& anchor)
{
    VfsPath root{}, target{};
    int error = VfsPathRoot(&root);
    if (!error) {
        error = VfsPathResolve(root, root, path, &target);
        if (error == -2) {
            error = VfsMkdirAt(root, root, path, 0755, 0);
            if (!error) error = VfsPathResolve(root, root, path, &target);
        }
        if (!error)
            error = VfsMountNamespaceMountDeviceMetadata(VfsMountNamespaceInitial(), target,
                                                        TmpfsOperations(), fs);
        if (!error && !VfsPathResolve(root, root, path, &anchor))
            VfsPathBrokerTransparentRegister(anchor);
    }
    VfsPathRelease(target);
    VfsPathRelease(root);
    return error;
}

Text<28> DatabasePath(const char* number)
{
    Text<28> result;
    result.Add("data/c");
    while (*number && *number != '\n') {
        const char ch[] = {*number++, 0};
        result.Add(ch);
    }
    return result;
}

int Register(const char* number, bool hid)
{
    const auto path = DatabasePath(number);
    const char* properties = hid ? "I:1\nE:ID_BUS=usb\nE:ID_FIDO_TOKEN=1\n" : "I:1\n";
    return path.valid ? Seed(database, path.bytes, File, nullptr, properties, strlen(properties)) : -36;
}

void Unregister(const char* number)
{
    auto path = DatabasePath(number);
    if (path.valid) TmpfsRemoveMetadata(database, path.bytes);
}

void Notify(const char* action, const char* sysPath, const char* subsystem, const char* name,
            const char* major, const char* minor, const char* devtype)
{
    struct Message { UdevEventHeader header; Text<512> text; } message;
    auto& props = message.text;
    props.Property("ACTION", action);
    props.Property("DEVPATH", sysPath + 4); // strip /sys
    props.Property("SUBSYSTEM", subsystem);
    props.Property("DEVNAME", name);
    props.Property("MAJOR", major);
    props.Property("MINOR", minor);
    if (*devtype) props.Property("DEVTYPE", devtype);
    Text<24> serial;
    serial.Number(__atomic_add_fetch(&sequence, 1, __ATOMIC_RELAXED));
    props.Property("SEQNUM", serial.bytes);
    if (!props.valid) return;
    message.header.propertiesLength = props.size;
    message.header.subsystemHash = __builtin_bswap32(UdevStringHash(subsystem));
    message.header.deviceTypeHash = __builtin_bswap32(UdevStringHash(devtype));
    NetlinkPublishUdev(&message, sizeof(message.header) + props.size);
}

struct HidPaths {
    Text<10> name;
    Text<16> number;
    Text<13> minor;
    Text<80> parent, node;
    Text<96> absolute, parentAbsolute;

    HidPaths(unsigned index, uint32_t identity, uint16_t vendor, uint16_t product)
    {
        name.Add("hidraw");
        name.Number(index);
        minor.Number(identity);
        number.Add("240:");
        number.Add(minor.bytes);
        number.Add("\n");
        parent.Add("devices/virtual/hid/0003:");
        parent.Number(vendor, 16, 4);
        parent.Add(":");
        parent.Number(product, 16, 4);
        parent.Add(".");
        parent.Number(identity, 16, 8);
        node.Add(parent.bytes);
        node.Add("/hidraw/");
        node.Add(name.bytes);
        absolute.Add("/sys/");
        absolute.Add(node.bytes);
        parentAbsolute.Add("/sys/");
        parentAbsolute.Add(parent.bytes);
    }
};

void RemoveHid(const HidPaths& paths)
{
    Text<128> alias;
    alias.Add("class/hidraw/");
    alias.Add(paths.name.bytes);
    TmpfsRemoveMetadata(sysfs, alias.bytes);
    alias = {};
    alias.Add("dev/char/");
    alias.Add(paths.number.bytes);
    alias.bytes[alias.size - 1] = 0;
    TmpfsRemoveMetadata(sysfs, alias.bytes);
    alias = {};
    alias.Add("bus/hid/devices/");
    alias.Add(LastPart(paths.parent.bytes));
    TmpfsRemoveMetadata(sysfs, alias.bytes);
    TmpfsRemoveMetadata(sysfs, paths.parent.bytes);
    Unregister(paths.number.bytes);
}

struct PublishedHid {
    uint32_t identity;
    uint16_t vendor, product;
};
PublishedHid hids[8]; // Serialized by the FIDO registry's publication lock.

struct DrmPaths {
    Text<16> alias, number;
    Text<24> name;
    explicit DrmPaths(const DrmDiscoveryNode& node)
    {
        alias.Add("226:");
        alias.Add(node.name + 7);
        number.Add(alias.bytes);
        number.Add("\n");
        name.Add("dri/");
        name.Add(node.name);
    }
};

void RemoveDrm(const DrmDiscoveryNode& node)
{
    DrmPaths paths(node);
    Text<128> alias;
    alias.Add("class/drm/");
    alias.Add(node.name);
    TmpfsRemoveMetadata(sysfs, alias.bytes);
    alias = {};
    alias.Add("dev/char/");
    alias.Add(paths.alias.bytes);
    TmpfsRemoveMetadata(sysfs, alias.bytes);
    alias = {};
    alias.Add("bus/pci/devices/");
    alias.Add(LastPart(node.device));
    TmpfsRemoveMetadata(sysfs, alias.bytes);
    TmpfsRemoveMetadata(sysfs, node.device + 5);
    Unregister(paths.number.bytes);
}

bool PublishDrm(const DrmDiscoveryNode& node)
{
    const DrmPaths paths(node);
    const char* pci = node.device + 5;
    const char* render = node.render + 5;
    const char* bdf = LastPart(node.device);
    const int driver = Seed(sysfs, node.driverLink + 5, Directory);
    const bool success = (driver == 0 || driver == -17) &&
        !Seed(sysfs, pci, Directory) && !Child(sysfs, pci, "drm", Directory) &&
        !Seed(sysfs, render, Directory) &&
        !Child(sysfs, pci, "subsystem", Link, "/sys/bus/pci") &&
        !Child(sysfs, pci, "driver", Link, node.driverLink) &&
        !Attribute(pci, "vendor", node.vendor) && !Attribute(pci, "device", node.product) &&
        !Attribute(pci, "subsystem_vendor", node.subVendor) &&
        !Attribute(pci, "subsystem_device", node.subProduct) &&
        !Attribute(pci, "revision", node.revision) && !Attribute(pci, "uevent", node.uevent) &&
        !Child(sysfs, "bus/pci/devices", bdf, Link, node.device) &&
        !Child(sysfs, render, "subsystem", Link, "/sys/class/drm") &&
        !Child(sysfs, render, "device", Link, node.device) &&
        !Attribute(render, "dev", node.devNumber) && !Attribute(render, "uevent", node.renderEvent) &&
        !Register(paths.number.bytes, false) &&
        !Child(sysfs, "dev/char", paths.alias.bytes, Link, node.render) &&
        !Child(sysfs, "class/drm", node.name, Link, node.render);
    if (!success) {
        RemoveDrm(node);
        return false;
    }
    Notify("add", node.render, "drm", paths.name.bytes, "226", node.name + 7, "drm_minor");
    return true;
}

void DiscoveryWorker(void*)
{
    const DrmDiscoveryNode* published[3]{};
    for (;;) {
        for (unsigned i = 0; i < 3; ++i) {
            const auto* node = DrmDiscoveryActiveNode(128 + i);
            if (!node && published[i]) {
                const auto& old = *published[i];
                DrmPaths paths(old);
                RemoveDrm(old);
                Notify("remove", old.render, "drm", paths.name.bytes, "226", old.name + 7, "drm_minor");
                published[i] = nullptr;
            } else if (node && !published[i] && PublishDrm(*node)) {
                published[i] = node;
            }
        }
        SchedulerSleepMs(500);
    }
}

} // namespace

void DeviceDiscoveryMountBoot()
{
    int error = 0;
    auto* fs = TmpfsCreateMetadataFs(&error, true);
    if (!fs) { SerialPrintf("DEVICE_DISCOVERY sysfs create error=%d\n", error); return; }
    const char* directories[] = {
        "class", "class/hidraw", "class/drm", "bus", "bus/hid", "bus/hid/devices",
        "bus/pci", "bus/pci/devices", "bus/pci/drivers", "dev", "dev/char",
        "devices", "devices/pci0000:00", "devices/virtual", "devices/virtual/hid",
        "devices/system", "devices/system/cpu",
    };
    for (const auto* path : directories) {
        error = Seed(fs, path, Directory);
        if (error) { TmpfsDestroy(fs); return; }
    }
    error = Mount(fs, "/sys", sysfsAnchor);
    if (error) { SerialPrintf("DEVICE_DISCOVERY sysfs mount error=%d\n", error); TmpfsDestroy(fs); return; }
    if (!sysfsAnchor.object) return;
    sysfs = fs;
    VfsPath root{};
    error = VfsPathRoot(&root);
    if (!error) {
        VnodeStat st{};
        if (VfsStatAt(root, root, "/run", &st) == -2)
            error = VfsMkdirAt(root, root, "/run", 0755, 0);
    }
    VfsPathRelease(root);
    if (error) { SerialPrintf("DEVICE_DISCOVERY /run create error=%d\n", error); return; }
    auto* db = TmpfsCreateMetadataFs(&error, false);
    if (!db) { SerialPrintf("DEVICE_DISCOVERY udev database create error=%d\n", error); return; }
    // libudev checks for an event producer before joining multicast group 2.
    // This readonly presence marker does not provide a daemon control socket.
    if (Seed(db, "data", Directory) || Seed(db, "control", File) ||
        Mount(db, "/run/udev", databaseAnchor)) {
        TmpfsDestroy(db);
        return;
    }
    if (!databaseAnchor.object) return;
    database = db;
    SerialPrintf("DEVICE_DISCOVERY sysfs and initialized udev database mounted\n");
}

void DeviceDiscoveryStart()
{
    if (!sysfs || !database) return;
    if (auto* worker = KernelThreadCreate("device-discovery", DiscoveryWorker, nullptr))
        SchedulerAddProcess(worker);
}

void DeviceDiscoveryAddHidraw(unsigned index, uint32_t identity, uint16_t vendor, uint16_t product,
                              const void* descriptor, unsigned length)
{
    if (!sysfs || !database || index >= sizeof(hids) / sizeof(hids[0])) return;
    const HidPaths paths(index, identity, vendor, product);
    Text<128> properties;
    properties.Add("HID_ID=0003:");
    properties.Number(vendor, 16, 8);
    properties.Add(":");
    properties.Number(product, 16, 8);
    properties.Add("\nHID_NAME=Brook FIDO authenticator\nHID_PHYS=brook-usb/hidraw/");
    properties.Number(identity);
    properties.Add("\nHID_UNIQ=\n");
    Text<64> event;
    event.Add("MAJOR=240\nMINOR=");
    event.Number(identity);
    event.Add("\nDEVNAME=");
    event.Add(paths.name.bytes);
    event.Add("\n");
    char dev[16];
    memcpy(dev, paths.number.bytes, paths.number.size);
    dev[paths.number.size - 1] = 0;
    const char* parent = paths.parent.bytes;
    const char* node = paths.node.bytes;
    const bool success =
        properties.valid && event.valid &&
        !Seed(sysfs, parent, Directory) && !Child(sysfs, parent, "hidraw", Directory) &&
        !Seed(sysfs, node, Directory) &&
        !Attribute(parent, "uevent", properties.bytes) &&
        !Child(sysfs, parent, "subsystem", Link, "/sys/bus/hid") &&
        !Child(sysfs, parent, "report_descriptor", File, nullptr, descriptor, length) &&
        !Child(sysfs, "bus/hid/devices", LastPart(parent), Link, paths.parentAbsolute.bytes) &&
        !Child(sysfs, node, "subsystem", Link, "/sys/class/hidraw") &&
        !Child(sysfs, node, "device", Link, paths.parentAbsolute.bytes) &&
        !Attribute(node, "uevent", event.bytes) && !Attribute(node, "dev", paths.number.bytes) &&
        !Register(paths.number.bytes, true) &&
        !Child(sysfs, "dev/char", dev, Link, paths.absolute.bytes) &&
        !Child(sysfs, "class/hidraw", paths.name.bytes, Link, paths.absolute.bytes);
    if (!success) {
        RemoveHid(paths);
        return;
    }
    hids[index] = {identity, vendor, product};
    Notify("add", paths.absolute.bytes, "hidraw", paths.name.bytes, "240", paths.minor.bytes, "");
}

void DeviceDiscoveryRemoveHidraw(unsigned index, uint32_t identity)
{
    if (index >= sizeof(hids) / sizeof(hids[0]) || hids[index].identity != identity) return;
    const HidPaths paths(index, identity, hids[index].vendor, hids[index].product);
    RemoveHid(paths);
    hids[index] = {};
    Notify("remove", paths.absolute.bytes, "hidraw", paths.name.bytes, "240", paths.minor.bytes, "");
}

} // namespace brook
