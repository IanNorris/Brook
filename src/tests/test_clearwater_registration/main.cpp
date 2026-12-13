// Wire 33: the self-describing shell snapshot (chrome_shell_wire.h).
#include "chrome_shell_wire.h"

#include <cassert>
#include <cstdio>
#include <cstring>
#include <memory>
#include <string>
#include <vector>

using namespace brook;

namespace {

struct Diff {
    ShellSectionDiff kind;
    std::string name;
    bool required;
};

// A kernel snapshot as the kernel's Receive writes it, from an edited table.
std::vector<uint8_t> Wire(const std::vector<ShellSectionEntry>& sections, const std::vector<uint8_t>& payload)
{
    ShellSnapshotHeader header{ShellSnapshotMagic,
                               uint32_t(sizeof(ShellSnapshotHeader) + sections.size() * sizeof(ShellSectionEntry)),
                               uint32_t(sections.size()), uint32_t(payload.size()),
                               ShellSchemaHashOf(sections.data(), uint32_t(sections.size()))};
    std::vector<uint8_t> out(sizeof(header));
    std::memcpy(out.data(), &header, sizeof(header));
    const auto* table = reinterpret_cast<const uint8_t*>(sections.data());
    out.insert(out.end(), table, table + sections.size() * sizeof(ShellSectionEntry));
    out.insert(out.end(), payload.begin(), payload.end());
    return out;
}

std::vector<ShellSectionEntry> Local()
{
    return {ShellLocalSections.entries, ShellLocalSections.entries + ShellSnapshotSectionCount};
}

ShellSectionEntry& Named(std::vector<ShellSectionEntry>& table, const char* name)
{
    for (auto& e : table)
        if (!std::strcmp(e.name, name)) return e;
    assert(!"section not found");
    return table[0];
}

std::vector<uint8_t> Payload(const ShellSnapshot& snapshot, size_t extra = 0)
{
    std::vector<uint8_t> out(sizeof(snapshot) + extra);
    std::memcpy(out.data(), &snapshot, sizeof(snapshot));
    return out;
}

} // namespace

int main()
{
    static_assert(ShellServiceVersion == 33);
    static_assert(ShellSectionsCoverSnapshot());
    assert(ShellSchemaHash == ShellSchemaHashOf(ShellLocalSections.entries, ShellSnapshotSectionCount));
    const std::string marker = ShellSchemaMarker.text;
    assert(marker.rfind("BROOK_SHELL_SCHEMA wire=33 hash=", 0) == 0);
    assert(marker.find(" sections=" + std::to_string(ShellSnapshotSectionCount)) != std::string::npos);
    assert(marker.size() == marker.find(" aux=") + 5 + 16); // aux hash closes the marker
    static_assert(sizeof(ShellAuxStructs) / sizeof(ShellAuxStructs[0]) == 6);

    // Adding a feature flag does not change the snapshot: rows have a fixed
    // capacity and carry the kernel's flag name.
    static_assert(features::kFlagCount <= DesktopBuildFeatures::RowCapacity,
                  "raise DesktopBuildFeatures::RowCapacity (an optional-section change, no wire bump)");

    auto snapshot = std::make_unique<ShellSnapshot>();
    std::memset(static_cast<void*>(snapshot.get()), 0, sizeof(*snapshot));
    snapshot->model.kind = ChromeShellKind::Taskbar;
    snapshot->model.mouseX = 17;
    snapshot->model.uptimeMs = 1234;
    std::strcpy(snapshot->model.buildInfo.features.values[0].name, "future-flag");
    snapshot->model.buildInfo.features.rowCount = 1;
    auto decoded = std::make_unique<ShellSnapshot>();
    std::vector<Diff> diffs;
    const auto note = [&](ShellSectionDiff kind, const char* name, bool required, uint32_t, uint32_t) {
        diffs.push_back({kind, name, required});
    };

    // Same schema: fast path, byte-identical.
    auto wire = Wire(Local(), Payload(*snapshot));
    assert(DecodeShellSnapshot(wire.data(), wire.size(), *decoded, note));
    assert(!std::memcmp(decoded.get(), snapshot.get(), sizeof(*snapshot)) && diffs.empty());

    // A newer kernel: one extra section, one optional section grown. The
    // shell ignores the extra, defaults the grown one, keeps the rest.
    {
        auto table = Local();
        auto payload = Payload(*snapshot, 64);
        ShellSectionEntry extra{};
        std::strcpy(extra.name, "futureWidget");
        extra.nameHash = ShellNameHash(extra.name);
        extra.offset = uint32_t(sizeof(ShellSnapshot));
        extra.size = 32;
        extra.align = 4;
        table.push_back(extra);
        Named(table, "uptimeMs").size = 4; // pretend the kernel shrank it
        wire = Wire(table, payload);
        diffs.clear();
        assert(DecodeShellSnapshot(wire.data(), wire.size(), *decoded, note));
        assert(decoded->model.kind == ChromeShellKind::Taskbar && decoded->model.mouseX == 17);
        assert(decoded->model.uptimeMs == 0); // changed optional section: default
        assert(!std::strcmp(decoded->model.buildInfo.features.values[0].name, "future-flag"));
        assert(diffs.size() == 2);
        assert(diffs[0].kind == ShellSectionDiff::Changed && diffs[0].name == "uptimeMs" && !diffs[0].required);
        assert(diffs[1].kind == ShellSectionDiff::Extra && diffs[1].name == "futureWidget");
    }

    // An older kernel without an optional section: defaulted, logged.
    {
        auto table = Local();
        for (auto it = table.begin(); it != table.end(); ++it)
            if (!std::strcmp(it->name, "hudTick")) { table.erase(it); break; }
        snapshot->model.hudTick = 99;
        wire = Wire(table, Payload(*snapshot));
        diffs.clear();
        assert(DecodeShellSnapshot(wire.data(), wire.size(), *decoded, note));
        assert(decoded->model.hudTick == 0 && decoded->model.mouseX == 17);
        assert(diffs.size() == 1 && diffs[0].kind == ShellSectionDiff::Missing && diffs[0].name == "hudTick");
    }

    // A required section changed: incompatible, and named.
    {
        auto table = Local();
        Named(table, "taskbar").size += 8;
        wire = Wire(table, Payload(*snapshot, 8));
        diffs.clear();
        assert(!DecodeShellSnapshot(wire.data(), wire.size(), *decoded, note));
        assert(diffs.size() == 1 && diffs[0].name == "taskbar" && diffs[0].required);
        const auto report = CompareShellSchema(ShellLocalSections.entries, ShellSnapshotSectionCount,
                                               table.data(), uint32_t(table.size()), note);
        assert(!report.Compatible() && report.changed == 1 && report.requiredBroken == 1);
    }

    // Malformed buffers.
    wire = Wire(Local(), Payload(*snapshot));
    assert(!DecodeShellSnapshot(wire.data(), wire.size() - 1, *decoded, note));
    wire[0] ^= 1;
    assert(!DecodeShellSnapshot(wire.data(), wire.size(), *decoded, note));
    {
        auto table = Local();
        Named(table, "buildNotes").offset = uint32_t(sizeof(ShellSnapshot));
        wire = Wire(table, Payload(*snapshot));
        assert(!DecodeShellSnapshot(wire.data(), wire.size(), *decoded, note));
    }
    std::puts("clearwater registration: wire 33 schema OK");
}
