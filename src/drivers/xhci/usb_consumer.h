#pragma once

#include <stddef.h>
#include <stdint.h>
#include "../../kernel/src/media_keys.h"

// HID Consumer Control (usage page 0x0C) for volume and media keys. Keyboards
// and wireless receivers put these on a non-boot HID interface, usually with
// report IDs shared with System Control or vendor reports. Pure parsing and
// decoding; the xHCI driver owns the endpoint.
namespace brook {

inline constexpr unsigned UsbConsumerDescriptorLimit = 1024;
inline constexpr unsigned UsbConsumerReportLimit = 64;
inline constexpr unsigned UsbConsumerMaxFields = 16;
inline constexpr unsigned UsbConsumerMaxUsages = 32;

// Media key slots: one bit each in a pressed mask.
inline constexpr uint8_t UsbConsumerKeys[] = {SC_MUTE, SC_VOLUMEDOWN, SC_VOLUMEUP, SC_NEXTSONG,
                                              SC_PLAYPAUSE, SC_PREVIOUSSONG, SC_STOPCD};
inline constexpr unsigned UsbConsumerKeyCount = sizeof(UsbConsumerKeys);
inline uint8_t UsbConsumerKeyBit(uint8_t evdev)
{
    for (unsigned i = 0; i < UsbConsumerKeyCount; ++i)
        if (UsbConsumerKeys[i] == evdev) return uint8_t(1u << i);
    return 0;
}

struct UsbConsumerField {
    uint8_t reportId = 0;
    bool array = false;
    uint8_t bitSize = 0;
    uint8_t count = 0;
    uint16_t bitOffset = 0;      // after the report ID byte, if any
    int32_t logicalMin = 0, logicalMax = 0;
    uint16_t usageMin = 0, usageMax = 0;  // used when usageCount == 0
    uint8_t usageCount = 0;
    uint16_t usages[UsbConsumerMaxUsages] = {};
    uint8_t owned = 0;           // key bits this field can report

    // Usage for element i (variable) or for array value v. 0 = none.
    uint16_t UsageAt(uint32_t index) const
    {
        if (usageCount) return index < usageCount ? usages[index] : usages[usageCount - 1];
        const uint32_t usage = uint32_t(usageMin) + index;
        return usage <= usageMax ? uint16_t(usage) : 0;
    }
};

struct UsbConsumerLayout {
    UsbConsumerField fields[UsbConsumerMaxFields];
    uint8_t fieldCount = 0;
    bool reportIds = false;
    uint8_t Owned(uint8_t reportId) const
    {
        uint8_t owned = 0;
        for (unsigned i = 0; i < fieldCount; ++i)
            if (fields[i].reportId == reportId) owned |= fields[i].owned;
        return owned;
    }
};

struct UsbConsumerInterface {
    uint8_t number = 0, in = 0, interval = 0;
    uint16_t packet = 0, descriptorBytes = 0;
};

// The next non-boot HID interface (alternate 0) at or after `first` with an
// interrupt IN endpoint and one report descriptor.
inline bool UsbConsumerFindInterface(const uint8_t* config, size_t bytes, unsigned first,
                                     UsbConsumerInterface& result)
{
    UsbConsumerInterface candidate{};
    bool active = false;
    auto accept = [&] {
        if (!active || !candidate.in || !candidate.descriptorBytes ||
            candidate.descriptorBytes > UsbConsumerDescriptorLimit) return false;
        result = candidate;
        return true;
    };
    for (size_t i = 0; config && i + 2 <= bytes;) {
        const uint8_t* d = config + i;
        const unsigned length = d[0];
        if (length < 2 || length > bytes - i) return false;
        i += length;
        if (d[1] == 4) {
            if (accept()) return true;
            candidate = {};
            // class HID, subclass 0 (no boot protocol), alternate 0
            active = length >= 9 && d[2] >= first && d[3] == 0 && d[5] == 3 && d[6] == 0;
            if (active) candidate.number = d[2];
        } else if (active && d[1] == 0x21 && length >= 6) {
            const unsigned entries = d[5];
            if (entries > (length - 6) / 3) { active = false; continue; }
            for (unsigned j = 0; j < entries; ++j) {
                const uint8_t* entry = d + 6 + j * 3;
                if (entry[0] == 0x22 && !candidate.descriptorBytes)
                    candidate.descriptorBytes = uint16_t(entry[1] | (entry[2] << 8));
            }
        } else if (active && d[1] == 5 && length >= 7) {
            if ((d[3] & 3) == 3 && (d[2] & 0x80) && !candidate.in) {
                candidate.in = d[2];
                candidate.packet = uint16_t(d[4] | (d[5] << 8));
                candidate.interval = d[6];
            }
        }
    }
    return accept();
}

// Parse a report descriptor; true when at least one Consumer-page input field
// can report one of the media keys.
inline bool UsbConsumerParse(const uint8_t* data, size_t bytes, UsbConsumerLayout& out)
{
    out = UsbConsumerLayout{};
    if (!data || !bytes || bytes > UsbConsumerDescriptorLimit) return false;
    struct Global { uint32_t page = 0; int32_t logicalMin = 0, logicalMax = 0; uint32_t size = 0, count = 0; uint8_t id = 0; };
    Global g{}, stack[4]{};
    unsigned depth = 0;
    uint32_t usages[UsbConsumerMaxUsages]{};
    unsigned usageCount = 0;
    uint32_t usageMin = 0, usageMax = 0;
    bool haveMin = false, haveMax = false;
    struct Offset { uint8_t id; uint32_t bits; };
    Offset offsets[16]{};
    unsigned offsetCount = 0;
    auto offsetFor = [&](uint8_t id) -> uint32_t* {
        for (unsigned i = 0; i < offsetCount; ++i) if (offsets[i].id == id) return &offsets[i].bits;
        if (offsetCount == 16) return nullptr;
        offsets[offsetCount] = {id, 0};
        return &offsets[offsetCount++].bits;
    };
    auto clearLocal = [&] { usageCount = 0; haveMin = haveMax = false; usageMin = usageMax = 0; };
    auto fullUsage = [&](uint32_t value, unsigned size) { return size == 4 ? value : (g.page << 16) | value; };
    for (size_t i = 0; i < bytes;) {
        const uint8_t prefix = data[i++];
        if (prefix == 0xFE) {  // long item: skip
            if (i + 2 > bytes) return false;
            const unsigned size = data[i];
            i += 2 + size;
            if (i > bytes) return false;
            continue;
        }
        const unsigned size = (prefix & 3) == 3 ? 4 : (prefix & 3);
        if (i + size > bytes) return false;
        uint32_t value = 0;
        for (unsigned b = 0; b < size; ++b) value |= uint32_t(data[i + b]) << (8 * b);
        int32_t svalue = int32_t(value);
        if (size == 1) svalue = int8_t(value);
        else if (size == 2) svalue = int16_t(value);
        i += size;
        const unsigned type = (prefix >> 2) & 3, tag = prefix >> 4;
        if (type == 1) {  // global
            switch (tag) {
            case 0x0: g.page = value; break;
            case 0x1: g.logicalMin = svalue; break;
            case 0x2: g.logicalMax = size < 4 && g.logicalMin >= 0 ? int32_t(value) : svalue; break;
            case 0x7: g.size = value; break;
            case 0x8: if (!value || value > 255) return false; g.id = uint8_t(value); out.reportIds = true; break;
            case 0x9: g.count = value; break;
            case 0xA: if (depth == 4) return false; stack[depth++] = g; break;
            case 0xB: if (!depth) return false; g = stack[--depth]; break;
            default: break;
            }
        } else if (type == 2) {  // local
            switch (tag) {
            case 0x0: if (usageCount < UsbConsumerMaxUsages) usages[usageCount++] = fullUsage(value, size); break;
            case 0x1: usageMin = fullUsage(value, size); haveMin = true; break;
            case 0x2: usageMax = fullUsage(value, size); haveMax = true; break;
            default: break;
            }
        } else if (type == 0) {  // main
            if (tag == 0x8) {  // Input
                uint32_t* bits = offsetFor(g.id);
                if (!bits) return false;
                const uint32_t width = g.size * g.count;
                if (g.size > 32 || width > UsbConsumerReportLimit * 8) return false;
                const bool constant = value & 1, variable = value & 2;
                uint32_t page = usageCount ? usages[0] >> 16 : haveMin ? usageMin >> 16 : g.page;
                if (!constant && page == 0x0C && g.size && g.count && g.count <= 255 &&
                    out.fieldCount < UsbConsumerMaxFields && *bits + width <= UsbConsumerReportLimit * 8) {
                    UsbConsumerField f{};
                    f.reportId = g.id; f.array = !variable; f.bitSize = uint8_t(g.size); f.count = uint8_t(g.count);
                    f.bitOffset = uint16_t(*bits); f.logicalMin = g.logicalMin; f.logicalMax = g.logicalMax;
                    if (usageCount) {
                        for (unsigned u = 0; u < usageCount; ++u) f.usages[u] = uint16_t(usages[u]);
                        f.usageCount = uint8_t(usageCount);
                    } else if (haveMin && haveMax && usageMax >= usageMin) {
                        f.usageMin = uint16_t(usageMin); f.usageMax = uint16_t(usageMax);
                    }
                    const uint32_t span = f.usageCount ? f.usageCount :
                        (haveMin && haveMax && usageMax >= usageMin) ? uint32_t(f.usageMax - f.usageMin) + 1 : 0;
                    for (uint32_t u = 0; u < span && u < 0x1000; ++u)
                        f.owned |= UsbConsumerKeyBit(HidConsumerMediaKey(f.UsageAt(u)));
                    if (f.owned) out.fields[out.fieldCount++] = f;
                }
                *bits += width;
            }
            clearLocal();
        }
    }
    return out.fieldCount != 0;
}

inline uint32_t UsbConsumerBits(const uint8_t* report, size_t bytes, uint32_t offset, unsigned size)
{
    uint32_t value = 0;
    for (unsigned b = 0; b < size; ++b) {
        const uint32_t bit = offset + b;
        if (bit / 8 >= bytes) break;
        value |= uint32_t((report[bit / 8] >> (bit % 8)) & 1u) << b;
    }
    return value;
}

// Decode one input report. Returns false for a report this layout does not
// describe. *owned is the set of keys the report's ID speaks for (keys from
// other report IDs keep their state); *pressed the keys now held.
inline bool UsbConsumerDecode(const UsbConsumerLayout& layout, const uint8_t* report, size_t bytes,
                              uint8_t* owned, uint8_t* pressed)
{
    *owned = *pressed = 0;
    if (!report || !bytes) return false;
    uint8_t id = 0;
    if (layout.reportIds) { id = report[0]; ++report; --bytes; }
    *owned = layout.Owned(id);
    if (!*owned) return false;
    for (unsigned i = 0; i < layout.fieldCount; ++i) {
        const auto& f = layout.fields[i];
        if (f.reportId != id) continue;
        for (unsigned e = 0; e < f.count; ++e) {
            const uint32_t raw = UsbConsumerBits(report, bytes, f.bitOffset + e * f.bitSize, f.bitSize);
            if (!f.array) {
                if (raw) *pressed |= UsbConsumerKeyBit(HidConsumerMediaKey(f.UsageAt(e)));
                continue;
            }
            int32_t v = int32_t(raw);
            if (f.logicalMin < 0 && f.bitSize < 32 && (raw >> (f.bitSize - 1)) & 1) v = int32_t(raw | ~((1u << f.bitSize) - 1));
            if (v < f.logicalMin || v > f.logicalMax) continue;  // out of range: no key
            const uint16_t usage = f.UsageAt(uint32_t(v - f.logicalMin));
            if (usage) *pressed |= UsbConsumerKeyBit(HidConsumerMediaKey(usage));
        }
    }
    *pressed &= *owned;
    return true;
}

// Per-device held state: emits evdev press/release edges.
class UsbConsumerState {
public:
    template<typename Emit> void Update(uint8_t owned, uint8_t pressed, Emit&& emit)
    {
        const uint8_t next = uint8_t((held_ & ~owned) | (pressed & owned));
        const uint8_t changed = uint8_t(next ^ held_);
        held_ = next;
        for (unsigned i = 0; i < UsbConsumerKeyCount; ++i)
            if (changed & (1u << i)) emit(UsbConsumerKeys[i], (next >> i) & 1u);
    }
    template<typename Emit> void ReleaseAll(Emit&& emit) { Update(0xff, 0, emit); }
    uint8_t Held() const { return held_; }
private:
    uint8_t held_ = 0;
};

} // namespace brook
