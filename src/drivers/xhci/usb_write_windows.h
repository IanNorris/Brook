#pragma once

#include "device.h"

namespace brook {
// Serialized by the MSC I/O lock, including all byte-to-block writes.
struct UsbWriteWindows {
    DeviceWriteWindow update{}, system{};
    // BRKVOL target extent (one partition, e.g. the owner's P4). The kernel
    // opens it only after checking the live GPT (usb_system.cpp); it never
    // overlaps another window and never closes for the rest of the boot. It
    // does not need the system window: a no-mount boot leaves P2 read-only. Writes, flushes and UNMAP are admitted here
    // exactly as for the system window; everything else stays read-only.
    DeviceWriteWindow encrypted{};
    bool heldSystem=false;
    // No-mount USB system boot: the kernel identified this device as the boot
    // disk without opening the system window (DEVICE_IOCTL_USB_BOOT_IDENTIFIED).
    bool identifiedBoot=false;

    // Removable-stick volumes on a USB-system machine (volumes.cpp): one
    // window per read-write partition, opened at mount and closed at unmount
    // or removal. A device is either the boot disk or a stick, never both.
    static constexpr unsigned MaxVolumes = 4;
    DeviceWriteWindow volume[MaxVolumes]{};

    bool CanOpenUpdate(bool systemBoot) const {
        return !HasVolume() && (!systemBoot || heldSystem || identifiedBoot);
    }
    bool HasVolume() const {
        for (const auto& v : volume) if (v.length) return true;
        return false;
    }
    // Any sign that this is (or was) the boot/system disk.
    bool BootRole() const {
        return heldSystem || identifiedBoot || system.length || update.length || encrypted.length;
    }
    bool OpenVolume(DeviceWriteWindow requested,uint64_t bytes,uint32_t block) {
        if(BootRole() || !block || !requested.length || requested.start%block || requested.length%block ||
           requested.start>bytes || requested.length>bytes-requested.start)return false;
        DeviceWriteWindow* slot=nullptr;
        for(auto& v:volume) {
            if(v.length && v.start==requested.start && v.length==requested.length)return true;
            if(Overlaps(v,requested))return false;
            if(!v.length && !slot)slot=&v;
        }
        if(!slot)return false;
        *slot=requested;
        return true;
    }
    bool CloseVolume(DeviceWriteWindow requested) {
        for(auto& v:volume)
            if(v.length && v.start==requested.start && v.length==requested.length) {v={};return true;}
        return false;
    }

    static bool Contains(const DeviceWriteWindow& window,uint64_t start,uint64_t length) {
        return window.length && length && start>=window.start && length<=window.length &&
            start-window.start<=window.length-length;
    }
    bool Allows(uint64_t start,uint64_t length) const {
        if(Contains(update,start,length) || Contains(system,start,length) ||
           Contains(encrypted,start,length))return true;
        for(const auto& v:volume) if(Contains(v,start,length)) return true;
        return false;
    }
    int CheckUnmap(const UsbUnmapBatch& batch) const {
        if(!batch.ranges || !batch.count || batch.count>UsbUnmapMaxRanges)return -22;
        for(uint32_t i=0;i<batch.count;++i)
            if(!Contains(system,batch.ranges[i].start,batch.ranges[i].length) &&
               !Contains(encrypted,batch.ranges[i].start,batch.ranges[i].length))return -30;
        return 0;
    }
    bool CanReadDma(const UsbDmaRead& request,uint32_t block,uint32_t burst,uint64_t limit) const {
        return request.physical && request.physical<limit && request.bytes<=limit-request.physical &&
            block && request.bytes<=burst && !(request.bytes%block) && !(request.offset%block) &&
            Contains(system,request.offset,request.bytes);
    }
    static bool Overlaps(const DeviceWriteWindow& a,const DeviceWriteWindow& b) {
        return a.length && b.length && a.start<b.start+b.length && b.start<a.start+a.length;
    }
    // Open once: the exact extent, 512-byte sectors, no overlap with any
    // other window. A repeat with identical bounds is a no-op.
    bool SetEncrypted(DeviceWriteWindow requested,uint64_t bytes,uint32_t block) {
        if(block!=512 || !requested.length ||
           requested.start%block || requested.length%block ||
           requested.start>bytes || requested.length>bytes-requested.start)return false;
        if(encrypted.length)return encrypted.start==requested.start && encrypted.length==requested.length;
        if(HasVolume())return false;
        if(Overlaps(requested,system) || Overlaps(requested,update))return false;
        encrypted=requested;
        return true;
    }
    bool Set(bool persistent,DeviceWriteWindow requested,uint64_t bytes,uint32_t block) {
        auto& selected=persistent?system:update;
        const auto& other=persistent?update:system;
        if(requested.length) {
            if(HasVolume())return false;
            if(!block || requested.start%block || requested.length%block ||
               requested.start>bytes || requested.length>bytes-requested.start)return false;
            if(other.length && requested.start<other.start+other.length &&
               other.start<requested.start+requested.length)return false;
            if(Overlaps(requested,encrypted))return false;
            if(selected.length && (selected.start!=requested.start || selected.length!=requested.length))
                return false;
        }
        selected=requested.length?requested:DeviceWriteWindow{};
        if(persistent && requested.length)heldSystem=true;
        return true;
    }
};
inline int UsbDmaTransferFailure(UsbDmaRead& request,bool quarantined) {
    request.retain=quarantined;
    return -5;
}
}
