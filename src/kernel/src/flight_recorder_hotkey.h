#pragma once

#include "input.h"

namespace brook {
struct FlightRecorderHotkey {
    enum : uint8_t { Down = 1, Consumed = 2 };
    uint8_t state{};
    bool superChord{};

    template<class Save>
    bool Key(bool enabled, InputOrigin origin, bool locked, InputEvent& event, Save save)
    {
        if (!enabled || origin != InputOrigin::LocalDevice) return false;
        if (event.scanCode == SC_LSUPER || event.scanCode == SC_RSUPER) {
            if (event.type == InputEventType::KeyRelease &&
                __atomic_exchange_n(&superChord, false, __ATOMIC_ACQ_REL))
                event.modifiers |= INPUT_MOD_FLIGHT_CHORD;
            return false;
        }
        if (event.scanCode != 0x19) return false;
        if (event.type == InputEventType::KeyRelease)
            return __atomic_exchange_n(&state, 0, __ATOMIC_ACQ_REL) & Consumed;
        if (event.type != InputEventType::KeyPress) return false;
        const auto mods = event.modifiers;
        const bool chord = !locked && (mods & INPUT_MOD_SUPER) && (mods & INPUT_MOD_SHIFT) &&
                           !(mods & (INPUT_MOD_CTRL | INPUT_MOD_ALT | INPUT_MOD_ALTGR));
        uint8_t expected = 0;
        const uint8_t next = Down | (chord ? Consumed : 0);
        if (!__atomic_compare_exchange_n(&state, &expected, next, false,
                                         __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
            return expected & Consumed;
        if (chord) {
            __atomic_store_n(&superChord, true, __ATOMIC_RELEASE);
            save();
        }
        return chord;
    }
};
}
