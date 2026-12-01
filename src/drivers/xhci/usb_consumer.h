#pragma once

#include <stddef.h>
#include <stdint.h>
#include "../../kernel/src/media_keys.h"
#include "../../kernel/src/mouse.h"

// USB HID report-protocol input. A keyboard or wireless receiver can place
// pointer, keyboard and Consumer and System Control collections on one
// interface. Parsing and decoding are independent of USB transport.
namespace brook {

inline constexpr unsigned UsbConsumerDescriptorLimit = 1024;
inline constexpr unsigned UsbConsumerReportLimit = 64;
inline constexpr unsigned UsbConsumerMaxFields = 16;
inline constexpr unsigned UsbConsumerMaxUsages = 32;

// Media key slots: one bit each in a pressed mask.
inline constexpr uint8_t UsbConsumerKeys[] = {SC_MUTE, SC_VOLUMEDOWN, SC_VOLUMEUP, SC_NEXTSONG,
                                              SC_PLAYPAUSE, SC_PREVIOUSSONG, SC_STOPCD,
                                              116, 142, 143}; // KEY_POWER, KEY_SLEEP, KEY_WAKEUP
inline constexpr unsigned UsbConsumerKeyCount = sizeof(UsbConsumerKeys);
inline uint16_t UsbConsumerKeyBit(uint8_t evdev)
{
    for (unsigned i = 0; i < UsbConsumerKeyCount; ++i)
        if (UsbConsumerKeys[i] == evdev) return uint16_t(1u << i);
    return 0;
}

inline uint8_t UsbHidControlKey(uint16_t page, uint16_t usage)
{
    if (page == 0x0c) return HidConsumerMediaKey(usage);
    if (page == 1 && usage >= 0x81 && usage <= 0x83)
        return UsbConsumerKeys[7 + usage - 0x81];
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
    uint16_t page = 0;
    uint16_t owned = 0;           // key bits this field can report

    // Usage for element i (variable) or for array value v. 0 = none.
    uint16_t UsageAt(uint32_t index) const
    {
        if (usageCount) {
            if (index < usageCount) return usages[index];
            return array ? 0 : usages[usageCount - 1];
        }
        const uint32_t usage = uint32_t(usageMin) + index;
        return usage <= usageMax ? uint16_t(usage) : 0;
    }
};

struct UsbHidInputReport {
    uint8_t id = 0;
    uint16_t bits = 0;
};

struct UsbConsumerLayout {
    UsbConsumerField fields[UsbConsumerMaxFields];
    uint8_t fieldCount = 0;
    bool reportIds = false;
    bool pointer = false;
    bool extendedPointer = false;
    bool keyboard = false;
    uint8_t collections = 0;
    uint8_t reportCount = 0;
    uint8_t usagePageCount = 0;
    uint16_t usagePages[16]{};
    UsbHidInputReport reports[16]{};
    bool ParsedReportProtocol() const { return reportIds || collections > 1 || Owned(0) || extendedPointer; }
    bool HasControl() const {
        for (unsigned i = 0; i < fieldCount; ++i) if (fields[i].owned) return true;
        return false;
    }
    uint16_t Owned(uint8_t reportId) const
    {
        uint16_t owned = 0;
        for (unsigned i = 0; i < fieldCount; ++i)
            if (fields[i].reportId == reportId) owned |= fields[i].owned;
        return owned;
    }
};

struct UsbConsumerInterface {
    uint8_t number = 0, in = 0, interval = 0;
    uint8_t subclass = 0, protocol = 0;
    uint16_t packet = 0, descriptorBytes = 0;
};

// The next HID interface (alternate 0) at or after `first` with an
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
            active = length >= 9 && d[2] >= first && d[3] == 0 && d[5] == 3;
            if (active) {
                candidate.number = d[2]; candidate.subclass = d[6]; candidate.protocol = d[7];
            }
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

// Parse bounded HID input reports for keyboards, relative pointers and controls.
// Keep the input lengths for unrelated IDs so a truncated report can be ignored.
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
    unsigned collectionDepth = 0;
    uint32_t application = 0;
    auto reportFor = [&](uint8_t id) -> UsbHidInputReport* {
        for (unsigned i = 0; i < out.reportCount; ++i)
            if (out.reports[i].id == id) return &out.reports[i];
        if (out.reportCount == 16) return nullptr;
        auto& report = out.reports[out.reportCount++];
        report.id = id;
        return &report;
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
            if (tag == 0xA) { // Collection
                if (++collectionDepth == 1) {
                    application = usageCount ? usages[0] : 0;
                    if (out.collections < 2) ++out.collections;
                }
            } else if (tag == 0xC) { // End Collection
                if (!collectionDepth) return false;
                if (!--collectionDepth) application = 0;
            } else if (tag == 0x8) { // Input
                auto* report = reportFor(g.id);
                if (!report || g.size > 32 || g.count > UsbConsumerReportLimit * 8)
                    return false;
                const uint32_t width = g.size * g.count;
                const unsigned maxBits = (UsbConsumerReportLimit - unsigned(out.reportIds)) * 8;
                if (report->bits + width > maxBits) return false;
                const bool constant = value & 1, variable = value & 2, relative = value & 4;
                const uint16_t page = uint16_t(usageCount ? usages[0] >> 16 :
                                               haveMin ? usageMin >> 16 : g.page);
                bool knownPage = false;
                for (unsigned u = 0; u < out.usagePageCount; ++u)
                    knownPage |= out.usagePages[u] == page;
                if (!constant && !knownPage && out.usagePageCount < 16)
                    out.usagePages[out.usagePageCount++] = page;
                const bool control = page == 0x0c || (page == 1 && application == 0x10080);
                const bool pointer = application == 0x10002 && variable &&
                    (((page == 1 || page == 0x0c) && relative && g.size <= 16) ||
                     (page == 9 && g.size == 1));
                const bool keyboard = application == 0x10006 && page == 7 && g.size <= 8;
                if (!constant && (control || pointer || keyboard) && g.size && g.count &&
                    g.count <= 255) {
                    UsbConsumerField f{};
                    f.reportId = g.id; f.array = !variable; f.bitSize = uint8_t(g.size); f.count = uint8_t(g.count);
                    f.bitOffset = report->bits; f.logicalMin = g.logicalMin; f.logicalMax = g.logicalMax;
                    f.page = page;
                    if (usageCount) {
                        for (unsigned u = 0; u < usageCount; ++u) {
                            if (usages[u] >> 16 != page) continue;
                            f.usages[u] = uint16_t(usages[u]);
                        }
                        f.usageCount = uint8_t(usageCount);
                    } else if (haveMin && haveMax && usageMin >> 16 == page && usageMax >> 16 == page &&
                               usageMax >= usageMin) {
                        f.usageMin = uint16_t(usageMin); f.usageMax = uint16_t(usageMax);
                    }
                    const uint32_t span = f.usageCount ? f.usageCount : uint32_t(f.usageMax - f.usageMin) + 1;
                    if (control) {
                        for (uint32_t u = 0; u < span && u < 0x1000; ++u)
                            f.owned |= UsbConsumerKeyBit(UsbHidControlKey(page, f.UsageAt(u)));
                    }
                    if (f.owned || pointer || keyboard) {
                        if (pointer) {
                            for (unsigned e = 0; e < f.count; ++e) {
                                const uint16_t usage = f.UsageAt(e);
                                if ((page == 9 && usage >= 4 && usage <= MOUSE_BTN_COUNT) ||
                                    (page == 0x0c && usage == 0x238)) {
                                    out.extendedPointer = true;
                                    break;
                                }
                            }
                        }
                        if (out.fieldCount == UsbConsumerMaxFields) return false;
                        out.fields[out.fieldCount++] = f;
                        out.pointer |= pointer;
                        out.keyboard |= keyboard;
                    }
                }
                report->bits += width;
            }
            clearLocal();
        }
    }
    if (out.reportIds) {
        for (unsigned i = 0; i < out.reportCount; ++i)
            if (!out.reports[i].id) return false;
    }
    return !collectionDepth && !depth && out.reportCount;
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

struct UsbHidDecoded {
    uint16_t owned = 0, pressed = 0;
    uint8_t buttons = 0, buttonMask = 0;
    int16_t dx = 0, dy = 0, wheel = 0, pan = 0;
    bool pointer = false, keyboard = false;
    uint8_t keys[8]{};
};

inline bool UsbHidDecode(const UsbConsumerLayout& layout, const uint8_t* report, size_t bytes,
                         UsbHidDecoded& out)
{
    if (!report || !bytes) return false;
    out = {};
    uint8_t id = 0;
    if (layout.reportIds) { id = report[0]; ++report; --bytes; }
    bool complete = false;
    for (unsigned i = 0; i < layout.reportCount; ++i) {
        const auto& r = layout.reports[i];
        if (r.id == id && bytes * 8 >= r.bits) complete = true;
    }
    if (!complete) return false;
    unsigned keyCount = 0;
    bool rollover = false;
    for (unsigned i = 0; i < layout.fieldCount; ++i) {
        const auto& f = layout.fields[i];
        if (f.reportId != id) continue;
        out.owned |= f.owned;
        for (unsigned e = 0; e < f.count; ++e) {
            const uint32_t raw = UsbConsumerBits(report, bytes, f.bitOffset + e * f.bitSize, f.bitSize);
            int32_t v = int32_t(raw);
            if (f.logicalMin < 0 && f.bitSize < 32 && raw >> (f.bitSize - 1))
                v = int32_t(raw | ~((1u << f.bitSize) - 1));
            const uint16_t usage = !f.array ? f.UsageAt(e) :
                v >= f.logicalMin && v <= f.logicalMax ? f.UsageAt(uint32_t(int64_t(v) - f.logicalMin)) : 0;
            if (f.owned) {
                if (f.array || raw) out.pressed |= UsbConsumerKeyBit(UsbHidControlKey(f.page, usage));
            } else if (f.page == 7) {
                out.keyboard = true;
                if (!usage || (!f.array && !raw)) continue;
                if (usage >= 0xe0 && usage <= 0xe7) out.keys[0] |= 1u << (usage - 0xe0);
                else if (usage <= 3 || keyCount == 6) rollover = true;
                else if (usage <= 255) out.keys[2 + keyCount++] = uint8_t(usage);
            } else if (f.page == 9 && usage >= 1 && usage <= MOUSE_BTN_COUNT) {
                out.pointer = true;
                out.buttonMask |= 1u << (usage - 1);
                if (raw) out.buttons |= 1u << (usage - 1);
            } else if (f.page == 1) {
                out.pointer = true;
                if (usage == 0x30) out.dx = int16_t(v);
                if (usage == 0x31) out.dy = int16_t(v);
                if (usage == 0x38) out.wheel = int16_t(v);
            } else if (f.page == 0x0c && usage == 0x238) {
                out.pointer = true;
                out.pan = int16_t(v);
            }
        }
    }
    if (rollover) out.keyboard = false; // keep the preceding valid key state
    out.pressed &= out.owned;
    return out.pointer || out.keyboard || out.owned;
}

inline bool UsbConsumerDecode(const UsbConsumerLayout& layout, const uint8_t* report, size_t bytes,
                              uint16_t* owned, uint16_t* pressed)
{
    UsbHidDecoded decoded{};
    UsbHidDecode(layout, report, bytes, decoded);
    *owned = decoded.owned;
    *pressed = decoded.pressed;
    return *owned;
}

// Per-device held state: emits evdev press/release edges.
class UsbConsumerState {
public:
    template<typename Emit> void Update(uint16_t owned, uint16_t pressed, Emit&& emit)
    {
        const uint16_t next = uint16_t((held_ & ~owned) | (pressed & owned));
        const uint16_t changed = uint16_t(next ^ held_);
        held_ = next;
        for (unsigned i = 0; i < UsbConsumerKeyCount; ++i)
            if (changed & (1u << i)) emit(UsbConsumerKeys[i], (next >> i) & 1u);
    }
    template<typename Emit> void ReleaseAll(Emit&& emit) { Update(0xffff, 0, emit); }
    uint16_t Held() const { return held_; }
private:
    uint16_t held_ = 0;
};

} // namespace brook
