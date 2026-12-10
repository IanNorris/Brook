#pragma once

#include "chrome_shell_model.h"
#include "../../shared/brook_notification.h"
#include "../../shared/brook_clearwater_service.h"
#include <stddef.h>

namespace brook {

inline constexpr uint64_t ShellServiceSyscall = BROOK_SYS_CLEARWATER_SHELL;
// Wire 31 requires the compiled snapshot size and feature row count at Register.
inline constexpr uint32_t ShellServiceVersion = 32;
inline constexpr uint32_t ShellCommandLimit = 1536;
inline constexpr uint32_t ShellTextLimit = 4096;
// One 24x24 icon per launcher row, plus room for the material gradient.
inline constexpr uint32_t ShellAssetLimit = 128 * 24 * 24 + 256;
// TrayMediaPlayers (tray child): bytes = MPRIS player count, no payload. Added
// without a version bump: an older kernel refuses it, an older shell never sends it.
enum class ShellServiceOp : uint64_t { Register, Receive, Present, TrayPublish, TrayNextInput, TrayMediaPlayers, SystemNoticePost = 16, SystemNoticeQuery, NoticeEvent = BROOK_SHELL_NOTICE_EVENT, RobotPublish = 19, RobotRequest = 20 };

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

// Register uses three scalar arguments (version, snapshot bytes, feature rows).
// The exchange and payload arguments are zero. No struct is copied at Register.
struct ShellRegistrationLayout {
    uint64_t version, snapshotBytes, featureRows;
};
inline constexpr ShellRegistrationLayout ExpectedShellRegistration{
    ShellServiceVersion, sizeof(ShellSnapshot), features::kFlagCount,
};

enum class ShellRegistrationMismatch : unsigned { None, Wire, Snapshot, Rows };

constexpr ShellRegistrationMismatch ValidateShellRegistration(ShellRegistrationLayout offered)
{
    if (offered.version != ExpectedShellRegistration.version) return ShellRegistrationMismatch::Wire;
    if (offered.snapshotBytes != ExpectedShellRegistration.snapshotBytes) return ShellRegistrationMismatch::Snapshot;
    if (offered.featureRows != ExpectedShellRegistration.featureRows) return ShellRegistrationMismatch::Rows;
    return ShellRegistrationMismatch::None;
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

} // namespace brook
