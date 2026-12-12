#pragma once
#include <stdint.h>
#include "input.h"
#include "media_keys.h"

// Desktop-wide keyboard shortcuts, decided before any focused client, raw
// grabber or pointer-capturing game sees a key. Pure state machine: the
// compositor feeds every key event and performs the returned action.
//
// Invariants:
//  - Super (either side) never reaches a client, press or release.
//  - Super key-down always requests pointer-capture release, immediately.
//  - A Super tap (press then release with no other key or click in between)
//    toggles the launcher; Super used as a modifier does not.
//  - A consumed press also consumes its matching release, so a client never
//    sees an orphaned release for a key it never saw pressed. A release is
//    never swallowed for a press the client did receive.
namespace brook {

enum class GlobalShortcutAction : uint8_t {
    None,
    ToggleLauncher,
    CloseLauncher,
    CloseVolumePopup,
    CloseFocusedWindow,
    CycleFocus,
    SpawnTerminal,
    OpenFiles,
    OpenTaskManager,
    ToggleGlass,
    CyclePerformanceHud,
    LauncherPromptKey, // Enter/Escape/Tab/Left/Right for the launcher power prompt
    LauncherKey,       // any other key while the launcher is open: it takes every key
    ToggleDock,        // Super+S: open or close the side dock
    DockFocusedWindow, // Super+Shift+D: dock the focused window, or return the page
    CloseDock,         // Escape while the dock is open and unpinned
    CloseWindowMenu,   // Escape while a window menu is open
    VolumeUp,          // volume keys: the desktop owns the master volume;
    VolumeDown,        // Up/Down auto-repeat, Mute toggles once per press
    VolumeMute,
    ToggleAgentChat,
    AgentChatKey,
    OpenSnip,          // Super+Shift+S or Shift+PrtScn: the screenshot overlay
    SaveScreenshot,    // PrtScn: save the full screen now
    PromptShutdown,
};

struct GlobalShortcutResult {
    bool deliver = true;          // route the event to clients as usual
    bool releasePointer = false;  // revoke pointer capture and show the cursor
    GlobalShortcutAction action = GlobalShortcutAction::None;
    uint8_t key = 0;              // scan code for LauncherPromptKey and LauncherKey
    char ascii = 0;               // LauncherKey: the caller fills in the translated character
    uint8_t modifiers = 0;        // and the modifiers
};

struct GlobalShortcutContext {
    bool launcherVisible = false;
    bool volumePopupVisible = false;
    bool launcherPrompt = false;  // launcher power confirmation showing
    bool dockDismissible = false; // side dock open and unpinned: Escape hides it
    bool windowMenuOpen = false;  // a title bar's window menu: Escape closes it
    bool agentChatAvailable = false;
    bool agentChatFocused = false;
    bool localDesktopShutdown = false;
};

class GlobalShortcuts {
public:
    static constexpr uint8_t ScEscape = 0x01, ScTab = 0x0F, ScQ = 0x10, ScE = 0x12,
        ScP = 0x19, ScEnter = 0x1C, ScA = 0x1E, ScS = 0x1F, ScD = 0x20, ScG = 0x22, ScF4 = 0x3E;
    // Print Screen: evdev KEY_SYSRQ, from the PS/2 E0 37 make code and USB usage 0x46.
    static constexpr uint8_t ScPrint = 99;

    static bool IsSuper(uint8_t scan) { return scan == SC_LSUPER || scan == SC_RSUPER; }
    // Shift, Ctrl, Alt and Caps Lock (set 1, both sides): state, not keys.
    static bool IsModifier(uint8_t scan) {
        return scan == 0x2A || scan == 0x36 || scan == 0x1D || scan == 0x38 || scan == 0x3A;
    }

    GlobalShortcutResult Key(bool press, uint8_t scan, uint8_t mods,
                             const GlobalShortcutContext& context) {
        GlobalShortcutResult r{};
        if (IsSuper(scan)) {
            const uint8_t bit = scan == SC_LSUPER ? 1 : 2;
            r.deliver = false;
            if (press) {
                // Auto-repeat re-sends the press; only a fresh hold starts a tap.
                if (!m_super) m_superChord = false;
                m_super |= bit;
                r.releasePointer = true;
            } else {
                const bool held = (m_super & bit) != 0;
                m_super &= static_cast<uint8_t>(~bit);
                if (mods & INPUT_MOD_FLIGHT_CHORD) m_superChord = true;
                if (held && !m_super && !m_superChord && !context.agentChatFocused)
                    r.action = GlobalShortcutAction::ToggleLauncher;
            }
            return r;
        }
        if (!press) {
            if (scan == ScEscape) m_escapeHeld = m_taskManagerChord = false;
            if (Swallowed(scan)) { SetSwallowed(scan, false); r.deliver = false; }
            SetDelivered(scan, false);
            return r;
        }
        if (m_super) m_superChord = true;
        if (IsVolumeKey(scan)) {
            // Never reaches clients (or the launcher), whatever is focused.
            const bool repeat = Swallowed(scan);
            SetSwallowed(scan, true);
            r.deliver = false;
            if (scan == SC_MUTE) r.action = repeat ? GlobalShortcutAction::None : GlobalShortcutAction::VolumeMute;
            else r.action = scan == SC_VOLUMEUP ? GlobalShortcutAction::VolumeUp : GlobalShortcutAction::VolumeDown;
            return r;
        }
        const bool super = m_super || (mods & INPUT_MOD_SUPER);
        const bool alt = (mods & INPUT_MOD_ALT) != 0;
        if (context.localDesktopShutdown && !context.agentChatFocused &&
            scan == SC_EXT_DELETE && alt && !super &&
            (mods & INPUT_MOD_CTRL) && !(mods & (INPUT_MOD_SHIFT | INPUT_MOD_ALTGR)) &&
            !Delivered(scan)) {
            if (!Swallowed(scan)) {
                r.action = GlobalShortcutAction::PromptShutdown;
                r.releasePointer = true;
            }
            SetSwallowed(scan, true);
            r.deliver = false;
            return r;
        }
        if (context.agentChatAvailable && super && scan == ScA) {
            if (!Swallowed(scan) && !Delivered(scan)) r.action = GlobalShortcutAction::ToggleAgentChat;
            if (!Delivered(scan)) SetSwallowed(scan, true);
            r.deliver = false;
            return r;
        }
        if (context.agentChatFocused) {
            // A held key that the app already saw must still release there.
            if (!Delivered(scan)) {
                SetSwallowed(scan, true);
                r.action = GlobalShortcutAction::AgentChatKey;
                r.key = scan;
            }
            r.deliver = false;
            return r;
        }
        if (scan == ScEscape) {
            if (!m_escapeHeld && !super && !alt && (mods & INPUT_MOD_CTRL) && (mods & INPUT_MOD_SHIFT)) {
                m_taskManagerChord = true;
                SetSwallowed(scan, true);
                r.action = GlobalShortcutAction::OpenTaskManager;
                r.releasePointer = true;
            }
            m_escapeHeld = true;
            if (m_taskManagerChord) {
                r.deliver = false;
                return r;
            }
        }
        if (scan == ScPrint && !alt) {
            // Works over the launcher and any client; a held key fires once.
            if (!Swallowed(scan))
                r.action = (mods & INPUT_MOD_SHIFT) || super ? GlobalShortcutAction::OpenSnip
                                                             : GlobalShortcutAction::SaveScreenshot;
            SetSwallowed(scan, true);
            r.deliver = false;
            r.releasePointer = true;
            return r;
        }
        if (context.launcherPrompt && !super && !alt &&
            (scan == ScEscape || scan == ScEnter || scan == ScTab || scan == SC_EXT_LEFT || scan == SC_EXT_RIGHT)) {
            // The prompt owns its keys; Escape dismisses it before closing the launcher.
            r.action = GlobalShortcutAction::LauncherPromptKey;
            r.key = scan;
        }
        else if (scan == ScEscape && context.windowMenuOpen && !super && !alt)
            r.action = GlobalShortcutAction::CloseWindowMenu;
        else if (scan == ScEscape && context.volumePopupVisible) r.action = GlobalShortcutAction::CloseVolumePopup;
        else if (alt && scan == ScP) r.action = GlobalShortcutAction::CyclePerformanceHud;
        else if (context.launcherVisible && !super && !(alt && (scan == ScTab || scan == ScF4)) && !IsModifier(scan)) {
            // Typing anywhere in the open launcher searches, and it owns
            // navigation (Escape unwinds: menu, query, then the launcher).
            // Auto-repeat keeps acting, so held arrows and Backspace repeat.
            r.action = GlobalShortcutAction::LauncherKey;
            r.key = scan;
            SetSwallowed(scan, true);
            r.deliver = false;
            return r;
        }
        else if (scan == ScEscape && context.dockDismissible && !super && !alt)
            r.action = GlobalShortcutAction::CloseDock;
        else if (alt && scan == ScF4) r.action = GlobalShortcutAction::CloseFocusedWindow;
        else if (alt && scan == ScTab) r.action = GlobalShortcutAction::CycleFocus;
        else if (super && scan == ScEnter) r.action = GlobalShortcutAction::SpawnTerminal;
        else if (super && scan == ScE) r.action = GlobalShortcutAction::OpenFiles;
        else if (super && scan == ScQ) r.action = GlobalShortcutAction::CloseFocusedWindow;
        else if (super && scan == ScG) r.action = GlobalShortcutAction::ToggleGlass;
        else if (super && scan == ScS)
            r.action = (mods & INPUT_MOD_SHIFT) ? GlobalShortcutAction::OpenSnip : GlobalShortcutAction::ToggleDock;
        else if (super && scan == ScD && (mods & INPUT_MOD_SHIFT))
            r.action = GlobalShortcutAction::DockFocusedWindow;
        if (r.action != GlobalShortcutAction::None || Swallowed(scan)) {
            // A repeat of a consumed key stays consumed (and does not re-fire
            // window actions); the release is swallowed once.
            if (Swallowed(scan) && r.action != GlobalShortcutAction::CycleFocus)
                r.action = GlobalShortcutAction::None;
            SetSwallowed(scan, true);
            r.deliver = false;
        }
        if (r.deliver) SetDelivered(scan, true);
        return r;
    }

    // A pointer button while Super is held makes it a chord, not a tap.
    void PointerButton() { if (m_super) m_superChord = true; }
    bool SuperHeld() const { return m_super != 0; }

private:
    bool Delivered(uint8_t scan) const { return (m_delivered[scan >> 5] >> (scan & 31)) & 1u; }
    void SetDelivered(uint8_t scan, bool on) {
        const uint32_t bit = 1u << (scan & 31);
        if (on) m_delivered[scan >> 5] |= bit;
        else m_delivered[scan >> 5] &= ~bit;
    }
    uint32_t m_delivered[8]{};
    bool Swallowed(uint8_t scan) const { return (m_swallowed[scan >> 5] >> (scan & 31)) & 1u; }
    void SetSwallowed(uint8_t scan, bool on) {
        const uint32_t bit = 1u << (scan & 31);
        if (on) m_swallowed[scan >> 5] |= bit; else m_swallowed[scan >> 5] &= ~bit;
    }
    uint32_t m_swallowed[8] = {};
    uint8_t m_super = 0;
    bool m_superChord = false;
    bool m_escapeHeld = false, m_taskManagerChord = false;
};

} // namespace brook
