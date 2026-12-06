#pragma once

#include <stddef.h>
#include <stdint.h>

namespace brook {

enum class DrmSysKind { Missing, Directory, Link, Attribute };

struct DrmSysEntry {
    DrmSysKind kind{};
    const char* text{};
    unsigned minor{};
};

struct DrmDiscoveryNode {
    unsigned minor{};
    const char* name{};
    const char* driver{};
    char device[48]{};
    char pciAlias[40]{};
    char render[65]{};
    char driverLink[40]{};
    char vendor[8]{}, product[8]{}, subVendor[8]{}, subProduct[8]{}, revision[6]{};
    char classId[10]{};
    char uevent[80]{};
    char devNumber[10]{};
    char renderEvent[80]{};

    void Set(unsigned nodeMinor, const char* nodeName, const char* driverName,
             unsigned bus, unsigned slot, unsigned function, unsigned ven, unsigned id,
             unsigned subVen, unsigned subId, unsigned rev, unsigned pciClass)
    {
        minor = nodeMinor;
        name = nodeName;
        driver = driverName;
        char bdf[] = "0000:00:00.0";
        Hex(bdf + 5, 2, bus);
        Hex(bdf + 8, 2, slot);
        Hex(bdf + 11, 1, function);
        Join(device, "/sys/devices/pci0000:00/", bdf);
        Join(pciAlias, "/sys/bus/pci/devices/", bdf);
        Join(render, device, "/drm/", name);
        Join(driverLink, "/sys/bus/pci/drivers/", driver);
        Attribute(vendor, ven, 4);
        Attribute(product, id, 4);
        Attribute(subVendor, subVen, 4);
        Attribute(subProduct, subId, 4);
        Attribute(revision, rev, 2);
        Attribute(classId, pciClass, 6);
        Join(uevent, "DRIVER=", driver, "\nPCI_SLOT_NAME=", bdf, "\n");
        Join(devNumber, "226:", name + 7, "\n");
        Join(renderEvent, "MAJOR=226\nMINOR=", name + 7, "\nDEVNAME=dri/", name, "\nDEVTYPE=drm_minor\n");
    }

    DrmSysEntry Lookup(const char* path) const
    {
        if (!name) return {};
        const char* tail = After(path, "/sys/dev/char/226:");
        if (tail) tail = After(tail, name + 7);
        if (!tail) {
            tail = After(path, "/sys/class/drm/");
            if (tail) tail = After(tail, name);
        }
        if (tail && !*tail) return {DrmSysKind::Link, render, minor};
        if (!tail) tail = After(path, render);
        if (tail) {
            if (!*tail) return {DrmSysKind::Directory, nullptr, minor};
            if (Equal(tail, "/subsystem")) return {DrmSysKind::Link, "/sys/class/drm", minor};
            if (Equal(tail, "/dev")) return {DrmSysKind::Attribute, devNumber, minor};
            if (Equal(tail, "/uevent")) return {DrmSysKind::Attribute, renderEvent, minor};
            if (const char* deviceTail = After(tail, "/device")) {
                if (!*deviceTail) return {DrmSysKind::Link, device, minor};
                return PciEntry(deviceTail);
            }
        }
        if (const char* suffix = After(path, device)) return PciEntry(suffix);
        if (const char* suffix = After(path, pciAlias)) {
            if (!*suffix) return {DrmSysKind::Link, device, minor};
            return PciEntry(suffix);
        }
        if (Equal(path, driverLink)) return {DrmSysKind::Directory, nullptr, minor};
        return {};
    }

    static bool Equal(const char* left, const char* right)
    {
        const auto* end = After(left, right);
        return end && !*end;
    }

private:
    static const char* After(const char* text, const char* prefix)
    {
        while (*prefix) if (*text++ != *prefix++) return nullptr;
        return text;
    }
    template<size_t Capacity, typename... String>
    static void Join(char (&out)[Capacity], String... pieces)
    {
        size_t pos = 0;
        const char* const parts[] = {pieces...};
        for (const char* part : parts)
            while (*part && pos + 1 < Capacity) out[pos++] = *part++;
        out[pos] = 0;
    }
    static void Hex(char* out, unsigned places, unsigned value)
    {
        constexpr char digits[] = "0123456789abcdef";
        while (places) {
            out[--places] = digits[value & 15];
            value >>= 4;
        }
    }
    static void Attribute(char* out, unsigned value, unsigned places)
    {
        out[0] = '0';
        out[1] = 'x';
        Hex(out + 2, places, value);
        out[2 + places] = '\n';
        out[3 + places] = 0;
    }
    DrmSysEntry PciEntry(const char* suffix) const
    {
        if (!*suffix || Equal(suffix, "/drm")) return {DrmSysKind::Directory, nullptr, minor};
        if (Equal(suffix, "/driver")) return {DrmSysKind::Link, driverLink, minor};
        if (Equal(suffix, "/subsystem")) return {DrmSysKind::Link, "/sys/bus/pci", minor};
        const char* attribute = nullptr;
        if (Equal(suffix, "/vendor")) attribute = vendor;
        else if (Equal(suffix, "/device")) attribute = product;
        else if (Equal(suffix, "/subsystem_vendor")) attribute = subVendor;
        else if (Equal(suffix, "/subsystem_device")) attribute = subProduct;
        else if (Equal(suffix, "/revision")) attribute = revision;
        else if (Equal(suffix, "/class")) attribute = classId;
        else if (Equal(suffix, "/uevent")) attribute = uevent;
        return attribute ? DrmSysEntry{DrmSysKind::Attribute, attribute, minor} : DrmSysEntry{};
    }
};

} // namespace brook
