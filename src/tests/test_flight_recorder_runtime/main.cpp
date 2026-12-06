#include "flight_profile_format.h"
#include "flight_recorder_hotkey.h"
#include "global_shortcuts.h"

#include <algorithm>
#include <cassert>
#include <cstdio>
#include <cstring>
#include <vector>

using namespace brook;
using namespace brook::flight;

static void TestHotkey()
{
    FlightRecorderHotkey hotkey, otherDevice;
    unsigned saves = 0;
    auto send = [&](InputOrigin origin, bool enabled, bool locked, bool pressed, uint8_t mods) {
        InputEvent key{};
        key.type = pressed ? InputEventType::KeyPress : InputEventType::KeyRelease;
        key.scanCode = 0x19;
        key.modifiers = mods;
        return hotkey.Key(enabled, origin, locked, key, [&] { ++saves; });
    };
    constexpr uint8_t chord = INPUT_MOD_SUPER | INPUT_MOD_RSHIFT;
    constexpr auto local = InputOrigin::LocalDevice;
    assert(!send(local, false, false, true, chord));
    assert(!send(InputOrigin::Synthetic, true, false, true, chord));
    assert(!send(InputOrigin::Unknown, true, false, true, chord));
    assert(!send(local, true, true, true, chord));
    assert(!send(local, true, false, true, chord)); // Held through unlock.
    assert(!send(local, true, false, false, 0));
    assert(!send(local, true, false, true, chord | INPUT_MOD_ALTGR));
    assert(!send(local, true, false, false, 0));
    assert(saves == 0);

    GlobalShortcuts shortcuts;
    assert(shortcuts.Key(true, SC_LSUPER, chord, {}).action == GlobalShortcutAction::None);
    assert(send(local, true, false, true, chord));
    assert(send(local, true, false, true, chord));
    assert(!send(InputOrigin::Synthetic, true, false, false, 0));
    assert(send(local, true, false, false, 0));
    InputEvent superUp{};
    superUp.type = InputEventType::KeyRelease;
    superUp.scanCode = SC_LSUPER;
    assert(!otherDevice.Key(true, local, false, superUp, [] { assert(false); }));
    assert(!superUp.modifiers);
    assert(!hotkey.Key(true, local, false, superUp, [] { assert(false); }));
    assert(superUp.modifiers == INPUT_MOD_FLIGHT_CHORD);
    assert(shortcuts.Key(false, SC_LSUPER, superUp.modifiers, {}).action == GlobalShortcutAction::None);
    assert(saves == 1);
    assert(send(local, true, false, true, chord | INPUT_MOD_CAPSLOCK));
    assert(saves == 2);
}

static std::vector<char> TestProfile()
{
    TaskSlot slots[3]{};
    TaskDirectory directory;
    assert(directory.Init(slots, 3));
    const auto a = directory.Register({7, 700, 722, "exited helper"});
    const auto b = directory.Register({8, 800, 800, "running process"});

    Chunk chunks[2][5]{};
    Shard shards[2];
    for (unsigned i = 0; i < 2; ++i)
        assert(shards[i].Init(chunks[i], 5, 1, directory));
    assert(shards[0].Sample(100, a, 0x7fffe0, true));
    assert(shards[0].Switch(101, a, b, 3));
    assert(shards[0].Mark(102, b, Marker::FaultSignal, 37, 0x22));
    assert(shards[1].Sample(103, b, 0xffffffff80000000, false));
    assert(directory.Retire(a));
    ProfileHeader header;
    header.cpuCount = 2;
    header.cutoffUs = 110;
    header.wallSeconds = 1800000000;
    header.identityFlags = BootIdKnown | StoredKernelDigestKnown | CatalogIdKnown;
    std::memset(header.bootId, 'a', sizeof(header.bootId));
    header.storedKernelDigest[0] = 0xff;
    header.catalogId = 50;
    Snapshot views[2];
    for (unsigned i = 0; i < 2; ++i)
        assert(shards[i].TryFreeze(views[i], 1, 110) == FreezeResult::Ready);
    assert(shards[1].Sample(111, b, 0x50, true));
    assert(WriteProfile(header, views, directory, [](const char*, uint32_t) { return 0; }) == -5);
    assert(WriteProfile(header, views, directory, [](const char*, uint32_t) { return -28; }) == -28);
    for (unsigned i = 0; i < 2; ++i)
        assert(shards[i].Release(views[i]));

    for (unsigned i = 0; i < 2; ++i)
        assert(shards[i].TryFreeze(views[i], 2, 110) == FreezeResult::Ready);
    std::vector<char> bytes;
    assert(WriteProfile(header, views, directory, [&](const char* data, uint32_t size) {
        size = std::min(size, 7u);
        bytes.insert(bytes.end(), data, data + size);
        return static_cast<int>(size);
    }) == 0);
    assert(bytes.size() > sizeof(ProfileHeader));
    assert(std::memcmp(bytes.data(), "BRKFLT01", 8) == 0);
    ProfileEnd end{};
    std::memcpy(&end, bytes.data() + bytes.size() - sizeof(end), sizeof(end));
    assert(end.tasks == 2 && end.chunks == 2 && end.records == 5);
    for (unsigned i = 0; i < 2; ++i)
        assert(shards[i].Release(views[i]));
    return bytes;
}

static void TestPublish()
{
    for (int fail = 0; fail < 4; ++fail) {
        unsigned prepare = 0, rename = 0, sync = 0, discard = 0;
        const auto result = PublishProfile([&] { ++prepare; return fail == 1 ? -28 : 0; },
            [&] { ++rename; return fail == 2 ? -17 : 0; },
            [&] { ++sync; return fail == 3 ? -5 : 0; },
            [&] { ++discard; });
        assert(prepare == 1 && rename == (fail != 1) && sync == (fail != 1 && fail != 2));
        assert(result.published == (fail == 0 || fail == 3));
        assert(discard == !result.published);
        assert(bool(result.error) == bool(fail));
    }
}

int main(int argc, char** argv)
{
    TestHotkey();
    TestPublish();
    const auto bytes = TestProfile();
    if (argc == 2) {
        auto* file = std::fopen(argv[1], "wb");
        assert(file && std::fwrite(bytes.data(), 1, bytes.size(), file) == bytes.size());
        assert(std::fclose(file) == 0);
    }
}
