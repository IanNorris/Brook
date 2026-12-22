// Wire 33: the self-describing shell snapshot (chrome_shell_wire.h).
#include "chrome_shell_wire.h"
#include "../../shared/brook_taskbar_media.h"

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
    static_assert(sizeof(ChromeTaskbarLayout) == 1508 && sizeof(ChromeTrayState) == 25520 && sizeof(TrayInput) == 20);
    assert(brook_taskbar_media_setting(0, "taskbar_media=1") == 1);
    assert(brook_taskbar_media_setting(1, "taskbar_media=0\t") == 0);
    assert(brook_taskbar_media_setting(0, "taskbar_media=10") == 0);
    assert(brook_taskbar_media_setting(1, "taskbar_media=2") == 1);
    assert(brook_taskbar_media_setting(1, "taskbar_metrics=0") == 1);
    // Fixed-size publication and token/queue controls, with wrapped FIFO.
    MediaPanelSnapshot media{};
    media.version = MediaPanelVersion;
    media.generation = 7;
    media.flags = MediaToggle | MediaArtwork;
    std::strcpy(media.title, "Generated Caf\xc3\xa9");
    for (auto& pixel : media.art) pixel = 0xff123456u;
    assert(ValidMediaPanel(media));
    assert(MediaActionAllowed(media, MediaPanelAction::Toggle));
    assert(!MediaActionAllowed(media, MediaPanelAction::Raise));
    media.reserved = 1;
    assert(!ValidMediaPanel(media));
    media.reserved = 0;
    media.art[23] = 0x00123456;
    assert(!ValidMediaPanel(media));
    media.art[23] = 0xff123456;
    media.title[0] = '\n';
    assert(!ValidMediaPanel(media));
    media.title[0] = 'G';
    assert(ValidMediaPanel(media));
    MediaPanelRate rate{};
    assert(rate.Take(0) && rate.Take(0) && !rate.Take(0));
    assert(!rate.Take(249) && rate.Take(250) && !rate.Take(251));
    assert(rate.Take(1000) && rate.Take(1000) && !rate.Take(1000));
    MediaPanelAdoption adoption{};
    assert(adoption.Ready(0, 1));
    adoption.Changed(0);
    assert(!adoption.Ready(249, 2) && !adoption.Ready(249, 3));
    assert(adoption.Ready(250, 3)); // newest staged generation, not a backlog
    adoption.Changed(250);
    assert(adoption.Ready(251, 0)); // immediate removal
    adoption.Changed(251);
    assert(!adoption.Ready(500, 4) && adoption.Ready(501, 4));
    assert(!adoption.Ready(250, 4)); // reversed clock does not bypass cadence
    MediaTaskbarTransition transition{};
    assert(!transition.NeedsSubstitute(false, 0));
    assert(transition.NeedsSubstitute(true, 0) && transition.NeedsSubstitute(false, 1));
    transition.Presented(false, 1);
    assert(transition.NeedsSubstitute(false, 0));
    transition.Presented(true, 0);
    assert(transition.NeedsSubstitute(false, 0));
    transition.Presented(false, 0);
    assert(!transition.NeedsSubstitute(false, 0) && transition.NeedsSubstitute(true, 0));
    TrayInput queue[32]{};
    uint32_t queued = 0;
    constexpr uint32_t head = 25;
    while (MediaPanelQueueRoom(queued)) {
        queue[(head + queued) % 32] = {TrayInputKind::MediaPanelAction, 7, int32_t(MediaPanelAction::Toggle), 0, 0};
        ++queued;
    }
    assert(queued == 24);
    while (queued < 32) {
        queue[(head + queued) % 32] = {TrayInputKind::MediaKey, 0, int32_t(queued), 0, 0};
        ++queued;
    }
    ChromeForgetMediaPanelInput(queue, head, queued);
    assert(queued == 8);
    for (uint32_t i = 0; i < queued; ++i) {
        assert(queue[(head + i) % 32].kind == TrayInputKind::MediaKey);
        assert(queue[(head + i) % 32].argument == int32_t(i + 24));
    }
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

    // Exact previous wire-33 table: optional media is the only added section.
    {
        auto old = Local();
        assert(!std::strcmp(old.back().name, "media") && old.back().flags == ShellSectionOptional);
        old.pop_back();
        assert(old.size() == 67 && ShellSchemaHashOf(old.data(), uint32_t(old.size())) == 0x9a4aa94bf6beabadull);
        const auto oldToNew = CompareShellSchema(old.data(), uint32_t(old.size()), ShellLocalSections.entries,
                                                  ShellSnapshotSectionCount, note);
        const auto newToOld = CompareShellSchema(ShellLocalSections.entries, ShellSnapshotSectionCount, old.data(),
                                                  uint32_t(old.size()), note);
        assert(oldToNew.Compatible() && newToOld.Compatible());
        auto bytes = Payload(*snapshot);
        bytes.resize(458704);
        wire = Wire(old, bytes);
        decoded->model.media.snapshot = media;
        diffs.clear();
        assert(DecodeShellSnapshot(wire.data(), wire.size(), *decoded, note));
        assert(!decoded->model.media.snapshot.generation && decoded->model.mouseX == 17);
        assert(diffs.size() == 1 && diffs[0].name == "media" && !diffs[0].required);
        diffs.clear();
    }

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
