#pragma once

#include "chrome_shell_model.h"
#include "../../shared/brook_notification.h"
#include "../../shared/brook_clearwater_service.h"
#include <stddef.h>

namespace brook {

inline constexpr uint64_t ShellServiceSyscall = BROOK_SYS_CLEARWATER_SHELL;
// Wire 33: self-describing sectioned snapshot and schema hash at Register
// (below). Wire 31/32 sent a fixed snapshot size and feature row count.
inline constexpr uint32_t ShellServiceVersion = 33;
inline constexpr uint32_t ShellCommandLimit = 1536;
inline constexpr uint32_t ShellTextLimit = 4096;
// One 24x24 icon per launcher row, plus room for the material gradient.
inline constexpr uint32_t ShellAssetLimit = 128 * 24 * 24 + 256;
// TrayMediaPlayers (tray child): bytes = MPRIS player count, no payload. Added
// without a version bump: an older kernel refuses it, an older shell never sends it.
enum class ShellServiceOp : uint64_t { Register, Receive, Present, TrayPublish, TrayNextInput, TrayMediaPlayers, SystemNoticePost = 16, SystemNoticeQuery, NoticeEvent = BROOK_SHELL_NOTICE_EVENT, RobotPublish = 19, RobotRequest = 20, TrayMediaPanel = 21, TrayMediaClear = 22, TrayMediaAvailable = 23 };

// Host-root system services share the kernel's retained notification queue.
struct ShellSystemNotice {
    uint32_t key;
    uint32_t severity; // 0 info, 1 warning, 2 critical
    ChromeNotice notice; // id must be zero; action labels are display text
};

struct ShellSystemNoticeResult {
    int32_t result; // -3 producer-resolved, -2 pending, -1 closed, >=0 action index
};

struct ShellExchange {
    uint64_t sequence;
    uint32_t kind;
    uint32_t version;
};

struct ShellSnapshot {
    ChromeShellConfig config;
    ChromeShellModel model;
};

// ---- Self-describing snapshot (wire 33) -----------------------------------
//
// Receive no longer copies one fixed-size struct. The kernel writes a header,
// a table of named sections (one per ShellSnapshot member: name, size,
// alignment, flags, offset into the payload) and then its ShellSnapshot bytes.
// The reader copies each section it knows by name when name, size and
// alignment agree, leaves the others at their zero defaults, and ignores
// sections it does not know. Only a missing or changed *required* section
// (one the shell cannot draw a taskbar without) is incompatible.
//
// Register exchanges the schema hash (section names, sizes, alignments and
// flags; not offsets). Equal hashes take the fast path. Different hashes are
// accepted when the shell's required sections all match; the kernel logs the
// section names that differ either way (CLEARWATER_SHELL_SCHEMA lines).
//
// Adding a feature flag, a Settings row or a new optional model member never
// needs a wire bump. Bump ShellServiceVersion only when this framing itself
// (header, entry, Present list) changes. A change inside one section that
// keeps its size is NOT detected: rename the member (or the section) when a
// section's meaning changes. Host-tested in src/tests/test_clearwater_registration.
inline constexpr uint32_t ShellSnapshotMagic = 0x4e535342u; // "BSSN"
inline constexpr uint32_t ShellSectionNameBytes = 32;
inline constexpr uint32_t ShellSectionLimit = 256;
inline constexpr uint32_t ShellSectionRequired = 1;
inline constexpr uint32_t ShellSectionOptional = 0;
inline constexpr uint64_t ShellReceiveCapacity = 1024 * 1024;

struct ShellSectionEntry {
    uint32_t nameHash, flags, offset, size, align, reserved;
    char name[ShellSectionNameBytes];
};
struct ShellSnapshotHeader {
    uint32_t magic, headerBytes, sectionCount, payloadBytes;
    uint64_t schemaHash;
};
static_assert(sizeof(ShellSectionEntry) == 56 && sizeof(ShellSnapshotHeader) == 24);

constexpr uint32_t ShellNameHash(const char* name)
{
    uint32_t h = 2166136261u;
    for (; *name; ++name) h = (h ^ uint8_t(*name)) * 16777619u;
    return h;
}

constexpr uint64_t ShellHashWord(uint64_t h, uint64_t value)
{
    for (unsigned i = 0; i < 8; ++i) h = (h ^ ((value >> (8 * i)) & 0xff)) * 1099511628211ull;
    return h;
}

// Every ShellSnapshot member in declaration order. Required sections are the
// ones a taskbar or launcher cannot be drawn without.
#define BROOK_SHELL_MODEL_SECTIONS(X) \
    X(icons, ShellSectionRequired) X(entries, ShellSectionRequired) \
    X(telemetry, ShellSectionOptional) X(compactTelemetry, ShellSectionOptional) \
    X(boot, ShellSectionOptional) X(tray, ShellSectionOptional) \
    X(taskbar, ShellSectionRequired) X(dock, ShellSectionOptional) \
    X(launcherModel, ShellSectionRequired) X(launcherFrame, ShellSectionRequired) \
    X(launcherBuild, ShellSectionOptional) X(volume, ShellSectionOptional) \
    X(diskLayout, ShellSectionOptional) X(disk, ShellSectionOptional) \
    X(statsLayout, ShellSectionOptional) X(detailedStats, ShellSectionOptional) \
    X(statsPanel, ShellSectionOptional) X(firstCoreRow, ShellSectionOptional) \
    X(calendarLayout, ShellSectionOptional) X(calendarMonth, ShellSectionOptional) \
    X(calendarToday, ShellSectionOptional) X(calendar, ShellSectionOptional) \
    X(buildLayout, ShellSectionOptional) X(buildInfo, ShellSectionOptional) \
    X(buildFirstRow, ShellSectionOptional) X(buildPopup, ShellSectionOptional) \
    X(robotPopup, ShellSectionOptional) X(agentBusy, ShellSectionOptional) \
    X(robotUnread, ShellSectionOptional) X(robot, ShellSectionOptional) \
    X(robotWorker, ShellSectionOptional) X(robotComposer, ShellSectionOptional) \
    X(robotPairing, ShellSectionOptional) X(kind, ShellSectionRequired) \
    X(noticeSeverity, ShellSectionOptional) X(noticeRects, ShellSectionOptional) \
    X(rect, ShellSectionRequired) X(mouseX, ShellSectionRequired) X(mouseY, ShellSectionRequired) \
    X(uptimeMs, ShellSectionOptional) X(hudTick, ShellSectionOptional) \
    X(volumeControl, ShellSectionOptional) X(launcherOpen, ShellSectionOptional) \
    X(networkConnected, ShellSectionOptional) X(volumeAvailable, ShellSectionOptional) \
    X(agentShown, ShellSectionOptional) X(agentStale, ShellSectionOptional) \
    X(pairingCode, ShellSectionOptional) X(shutdownActive, ShellSectionOptional) \
    X(prompt, ShellSectionOptional) X(promptRestart, ShellSectionOptional) \
    X(confirmFocused, ShellSectionOptional) X(network, ShellSectionOptional) \
    X(diskPopup, ShellSectionOptional) X(dockPinned, ShellSectionOptional) \
    X(dockResizing, ShellSectionOptional) X(popupPinnable, ShellSectionOptional) \
    X(popupPinned, ShellSectionOptional) X(text, ShellSectionOptional) \
    X(detail, ShellSectionOptional) X(forceApps, ShellSectionOptional) \
    X(shutdownFailed, ShellSectionOptional) X(retryShutdown, ShellSectionOptional) \
    X(forcePowerOff, ShellSectionOptional) X(forceRestart, ShellSectionOptional) \
    X(buildNotes, ShellSectionOptional) X(media, ShellSectionOptional)

struct ShellSectionSpec {
    const char* name;
    uint32_t offset, size, align, flags;
};

inline constexpr ShellSectionSpec ShellSnapshotSectionSpecs[] = {
    {"config", uint32_t(__builtin_offsetof(ShellSnapshot, config)), uint32_t(sizeof(ChromeShellConfig)),
     uint32_t(alignof(ChromeShellConfig)), ShellSectionRequired},
#define BROOK_SHELL_SECTION_SPEC(member, flags) \
    {#member, uint32_t(__builtin_offsetof(ShellSnapshot, model) + __builtin_offsetof(ChromeShellModel, member)), \
     uint32_t(sizeof(ChromeShellModel::member)), uint32_t(alignof(decltype(ChromeShellModel::member))), flags},
    BROOK_SHELL_MODEL_SECTIONS(BROOK_SHELL_SECTION_SPEC)
#undef BROOK_SHELL_SECTION_SPEC
};
inline constexpr uint32_t ShellSnapshotSectionCount =
    sizeof(ShellSnapshotSectionSpecs) / sizeof(ShellSnapshotSectionSpecs[0]);
static_assert(ShellSnapshotSectionCount <= ShellSectionLimit);

// The table must name every member: sections in offset order, each one at the
// first offset its alignment allows after the previous one, and the last one
// ending at the struct's tail padding. A member left out of the list leaves a
// gap and fails here (a lone bool hidden in alignment padding is the one case
// this cannot see).
constexpr bool ShellSectionsCoverSnapshot()
{
    uint64_t end = 0;
    for (uint32_t i = 0; i < ShellSnapshotSectionCount; ++i) {
        const auto& s = ShellSnapshotSectionSpecs[i];
        uint64_t align = s.align;
        if (i == 1 && alignof(ChromeShellModel) > align) align = alignof(ChromeShellModel);
        if (!align || s.offset != (end + align - 1) / align * align) return false;
        for (uint32_t j = 0; j < i; ++j)
            if (ShellNameHash(ShellSnapshotSectionSpecs[j].name) == ShellNameHash(s.name)) return false;
        end = uint64_t(s.offset) + s.size;
    }
    constexpr uint64_t align = alignof(ShellSnapshot);
    return (end + align - 1) / align * align == sizeof(ShellSnapshot);
}
static_assert(ShellSectionsCoverSnapshot(), "BROOK_SHELL_MODEL_SECTIONS must list every ChromeShellModel member in order");

struct ShellSectionTable {
    ShellSectionEntry entries[ShellSnapshotSectionCount];
};

constexpr ShellSectionTable MakeShellSectionTable()
{
    ShellSectionTable table{};
    for (uint32_t i = 0; i < ShellSnapshotSectionCount; ++i) {
        const auto& s = ShellSnapshotSectionSpecs[i];
        auto& e = table.entries[i];
        e.nameHash = ShellNameHash(s.name);
        e.flags = s.flags;
        e.offset = s.offset;
        e.size = s.size;
        e.align = s.align;
        for (uint32_t j = 0; s.name[j] && j + 1 < ShellSectionNameBytes; ++j) e.name[j] = s.name[j];
    }
    return table;
}
inline constexpr ShellSectionTable ShellLocalSections = MakeShellSectionTable();

constexpr uint64_t ShellSchemaHashOf(const ShellSectionEntry* entries, uint32_t count)
{
    uint64_t h = 14695981039346656037ull;
    for (uint32_t i = 0; i < count; ++i) {
        h = ShellHashWord(h, entries[i].nameHash);
        h = ShellHashWord(h, entries[i].size);
        h = ShellHashWord(h, entries[i].align);
        h = ShellHashWord(h, entries[i].flags);
    }
    return h;
}
inline constexpr uint64_t ShellSchemaHash = ShellSchemaHashOf(ShellLocalSections.entries, ShellSnapshotSectionCount);

inline constexpr ShellSnapshotHeader ShellLocalSnapshotHeader{
    ShellSnapshotMagic, uint32_t(sizeof(ShellSnapshotHeader) + sizeof(ShellSectionTable)),
    ShellSnapshotSectionCount, uint32_t(sizeof(ShellSnapshot)), ShellSchemaHash,
};
inline constexpr uint64_t ShellSnapshotWireBytes = uint64_t(ShellLocalSnapshotHeader.headerBytes) + sizeof(ShellSnapshot);
static_assert(ShellSnapshotWireBytes <= ShellReceiveCapacity);


enum class ShellSectionDiff : uint8_t { Missing, Changed, Extra };

struct ShellSchemaReport {
    uint32_t missing, changed, extra, requiredBroken;
    bool Compatible() const { return requiredBroken == 0; }
};

inline bool ShellSectionNameEqual(const ShellSectionEntry& a, const ShellSectionEntry& b)
{
    if (a.nameHash != b.nameHash) return false;
    for (uint32_t i = 0; i < ShellSectionNameBytes; ++i) {
        if (a.name[i] != b.name[i]) return false;
        if (!a.name[i]) return true;
    }
    return true;
}

inline const ShellSectionEntry* FindShellSection(const ShellSectionEntry& want,
                                                 const ShellSectionEntry* entries, uint32_t count)
{
    for (uint32_t i = 0; i < count; ++i)
        if (ShellSectionNameEqual(want, entries[i])) return &entries[i];
    return nullptr;
}

// reader: the sections the shell draws from (its flags decide what is
// required). writer: the sections the kernel sends. note(kind, name, required,
// readerSize, writerSize) is called once per differing section. Entry names
// must be NUL-terminated (SanitizeShellSections).
template<class Note>
ShellSchemaReport CompareShellSchema(const ShellSectionEntry* reader, uint32_t readerCount,
                                     const ShellSectionEntry* writer, uint32_t writerCount, Note note)
{
    ShellSchemaReport report{};
    for (uint32_t i = 0; i < readerCount; ++i) {
        const auto& r = reader[i];
        const bool required = r.flags & ShellSectionRequired;
        const auto* w = FindShellSection(r, writer, writerCount);
        if (!w) {
            ++report.missing;
            report.requiredBroken += required;
            note(ShellSectionDiff::Missing, r.name, required, r.size, 0u);
        } else if (w->size != r.size || w->align != r.align) {
            ++report.changed;
            report.requiredBroken += required;
            note(ShellSectionDiff::Changed, r.name, required, r.size, w->size);
        }
    }
    for (uint32_t i = 0; i < writerCount; ++i)
        if (!FindShellSection(writer[i], reader, readerCount)) {
            ++report.extra;
            note(ShellSectionDiff::Extra, writer[i].name, false, 0u, writer[i].size);
        }
    return report;
}

inline void SanitizeShellSections(ShellSectionEntry* entries, uint32_t count)
{
    for (uint32_t i = 0; i < count; ++i) entries[i].name[ShellSectionNameBytes - 1] = 0;
}

inline const char* ShellSectionDiffName(ShellSectionDiff diff)
{
    return diff == ShellSectionDiff::Missing ? "missing" : diff == ShellSectionDiff::Changed ? "changed" : "extra";
}

// Reader side of Receive: decode a kernel snapshot into this build's layout.
// Unknown sections are skipped, missing or changed optional ones stay zero.
// Returns false on a malformed buffer or a missing/changed required section.
template<class Note>
bool DecodeShellSnapshot(const uint8_t* data, uint64_t bytes, ShellSnapshot& out, Note note)
{
    ShellSnapshotHeader header{};
    if (bytes < sizeof(header)) return false;
    __builtin_memcpy(&header, data, sizeof(header));
    if (header.magic != ShellSnapshotMagic || !header.sectionCount || header.sectionCount > ShellSectionLimit ||
        header.headerBytes != sizeof(header) + uint64_t(header.sectionCount) * sizeof(ShellSectionEntry) ||
        uint64_t(header.headerBytes) + header.payloadBytes > bytes) return false;
    const uint8_t* payload = data + header.headerBytes;
    ShellSectionEntry writer[ShellSectionLimit];
    __builtin_memcpy(writer, data + sizeof(header), uint64_t(header.sectionCount) * sizeof(ShellSectionEntry));
    SanitizeShellSections(writer, header.sectionCount);
    for (uint32_t i = 0; i < header.sectionCount; ++i)
        if (uint64_t(writer[i].offset) + writer[i].size > header.payloadBytes) return false;
    if (header.schemaHash == ShellSchemaHash && header.payloadBytes == sizeof(ShellSnapshot)) {
        __builtin_memcpy(static_cast<void*>(&out), payload, sizeof(out));
        return true;
    }
    const auto report = CompareShellSchema(ShellLocalSections.entries, ShellSnapshotSectionCount,
                                           writer, header.sectionCount, note);
    if (!report.Compatible()) return false;
    __builtin_memset(static_cast<void*>(&out), 0, sizeof(out));
    auto* target = reinterpret_cast<uint8_t*>(&out);
    for (const auto& local : ShellLocalSections.entries) {
        const auto* w = FindShellSection(local, writer, header.sectionCount);
        if (w && w->size == local.size && w->align == local.align)
            __builtin_memcpy(target + local.offset, payload + w->offset, local.size);
    }
    return true;
}

struct ShellWireCommand {
    ChromeOp op;
    int32_t x, y, w, h;
    uint32_t color, arg;
    int32_t dx, dy;
    DesktopRect clip;
    uint32_t asset;
};
struct ShellWireList {
    uint32_t count, textBytes, assetWords;
    ShellWireCommand commands[ShellCommandLimit];
    char text[ShellTextLimit];
    uint32_t assets[ShellAssetLimit];
};

inline bool PackShellList(const ChromeDisplayList& list, ShellWireList& wire)
{
    if (list.Overflowed() || list.Count() > ShellCommandLimit) return false;
    wire.count = list.Count();
    wire.textBytes = wire.assetWords = 0;
    for (uint32_t i = 0; i < wire.count; ++i) {
        const auto& c = list.At(i);
        auto& dst = wire.commands[i];
        dst = {c.op, c.x, c.y, c.w, c.h, c.color, c.arg, c.dx, c.dy, c.clip, 0};
        if (c.op == ChromeOp::Text) {
            dst.arg = wire.textBytes;
            const char* str = list.TextAt(c.arg);
            char ch;
            do {
                if (wire.textBytes == ShellTextLimit) return false;
                ch = *str++;
                wire.text[wire.textBytes++] = ch;
            } while (ch);
        }
        if (c.op == ChromeOp::Rows || c.op == ChromeOp::Icon) {
            const uint32_t words = c.op == ChromeOp::Rows ? uint32_t(c.h) : 24 * 24;
            if (!c.data || words > ShellAssetLimit - wire.assetWords) return false;
            dst.asset = wire.assetWords;
            const auto* source = static_cast<const uint32_t*>(c.data);
            for (uint32_t j = 0; j < words; ++j) wire.assets[wire.assetWords++] = source[j];
        }
    }
    return true;
}

inline bool DecodeShellCommand(const ShellWireCommand& c,
                               const char* text, uint32_t textBytes,
                               const uint32_t* assets, uint32_t assetWords,
                               ChromeCmd& out)
{
    auto coordinate = [](int32_t v) { return v >= -8192 && v <= 8192; };
    if (!coordinate(c.x) || !coordinate(c.y) || !coordinate(c.w) || !coordinate(c.h) ||
        !coordinate(c.dx) || !coordinate(c.dy) || !coordinate(c.clip.x) ||
        !coordinate(c.clip.y) || !coordinate(c.clip.w) || !coordinate(c.clip.h)) return false;
    const void* data = nullptr;
    uint32_t words = 0;
    switch (c.op) {
    case ChromeOp::FadeX:
    case ChromeOp::Fill:
        break;
    case ChromeOp::Clip:
        if (c.w < 0 || c.h < 0) return false;
        break;
    case ChromeOp::Rows:
        if (c.h < 0 || c.h > 256) return false;
        words = c.h;
        break;
    case ChromeOp::Icon:
        if (c.w < 1 || c.w > 128 || c.arg > 255) return false;
        words = 24 * 24;
        break;
    case ChromeOp::CornerFill:
    case ChromeOp::MaterialOutline:
    case ChromeOp::MaterialRect:
        if (c.arg > 128) return false;
        break;
    case ChromeOp::Squares:
        if (c.arg > 512) return false;
        break;
    case ChromeOp::Text: {
        if (c.dx < 0 || c.dx > 1 || c.dy < 0 || c.dy >= int32_t(ChromeFont::Count) ||
            c.arg >= textBytes) return false;
        uint32_t end = c.arg;
        while (end < textBytes && text[end]) ++end;
        if (end == textBytes) return false;
        break;
    }
    default:
        return false;
    }
    if (words) {
        if (c.asset > assetWords || words > assetWords - c.asset) return false;
        data = assets + c.asset;
    }
    out = {c.op, c.x, c.y, c.w, c.h, c.color, c.arg, c.dx, c.dy, c.clip, data};
    return true;
}

// The shell process's other fixed-size kernel structs (tray child, Present
// list, system notices). They are not snapshot sections: the kernel checks
// their exact size per op. Their sizes go into the marker's aux hash so a
// build refuses a shell whose tray/present/notice layout differs.
struct ShellAuxStruct {
    const char* name;
    uint64_t size;
};
inline constexpr ShellAuxStruct ShellAuxStructs[] = {
    {"ChromeTrayState", sizeof(ChromeTrayState)},
    {"TrayInput", sizeof(TrayInput)},
    {"ShellWireList", sizeof(ShellWireList)},
    {"ShellExchange", sizeof(ShellExchange)},
    {"ShellSystemNotice", sizeof(ShellSystemNotice)},
    {"ShellSystemNoticeResult", sizeof(ShellSystemNoticeResult)},
};
constexpr uint64_t MakeShellAuxHash()
{
    uint64_t h = 14695981039346656037ull;
    for (const auto& s : ShellAuxStructs) {
        h = ShellHashWord(h, ShellNameHash(s.name));
        h = ShellHashWord(h, s.size);
    }
    return h;
}
inline constexpr uint64_t ShellAuxHash = MakeShellAuxHash();

// "BROOK_SHELL_SCHEMA wire=33 hash=<16 hex> sections=<n> aux=<16 hex>": printed by both the
// kernel (Register) and the shell (startup), so builds can compare the two
// binaries (scripts/check_wire_schema.py) without running them.
struct ShellSchemaMarkerText {
    char text[104];
};
constexpr ShellSchemaMarkerText MakeShellSchemaMarker()
{
    ShellSchemaMarkerText m{};
    uint32_t n = 0;
    const auto add = [&](const char* s) { while (*s && n + 1 < sizeof(m.text)) m.text[n++] = *s++; };
    const auto number = [&](uint64_t v) {
        char digits[24]{};
        uint32_t d = 0;
        do { digits[d++] = char('0' + v % 10); v /= 10; } while (v);
        while (d && n + 1 < sizeof(m.text)) m.text[n++] = digits[--d];
    };
    add("BROOK_SHELL_SCHEMA wire=");
    number(ShellServiceVersion);
    add(" hash=");
    for (int shift = 60; shift >= 0; shift -= 4) m.text[n++] = "0123456789abcdef"[(ShellSchemaHash >> shift) & 15];
    add(" sections=");
    number(ShellSnapshotSectionCount);
    add(" aux=");
    for (int shift = 60; shift >= 0; shift -= 4) m.text[n++] = "0123456789abcdef"[(ShellAuxHash >> shift) & 15];
    return m;
}
inline constexpr ShellSchemaMarkerText ShellSchemaMarker = MakeShellSchemaMarker();

} // namespace brook
