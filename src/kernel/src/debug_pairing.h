#pragma once

#include <stdint.h>

namespace brook::debug_pairing {

constexpr unsigned LocalOperatorLimit = 2;

enum class LocalAction : uint8_t { EnableOrPair, NewCode, Dismiss, Disable, Remove };
enum class LocalState : uint8_t { Unavailable, Off, Ready, CodeVisible, Enrolling, Paired };

struct OperatorStatus {
    char fingerprint[65]{};
};

struct LocalStatus {
    LocalState state = LocalState::Unavailable;
    uint8_t operatorCount = 0;
    uint64_t stateGeneration = 0;
    uint64_t expiryMs = 0;
    OperatorStatus operators[LocalOperatorLimit]{};
    uint8_t error = 0;
};

// The native modal owns this view. Never put it in a Settings ABI, shell
// snapshot, app-managed Wayland buffer, debug reply, clipboard or log.
struct LocalView {
    uint64_t stateGeneration = 0;
    uint64_t codeGeneration = 0;
    uint64_t expiryMs = 0;
    char fingerprint[65]{};
    char address[23]{};
    char words[97]{};
    char qr[321]{};
};

struct ActionTarget {
    LocalAction action{};
    uint8_t operatorIndex = 0;
    uint64_t stateGeneration = 0;
};

// Status contains no secret. ReadLocalView is for the native pairing modal
// while it owns the protected scene. ApplyLocalAction is called by that
// modal only after checking fresh LocalDevice provenance, and the backend
// must reject stale stateGeneration and removal targets.
LocalStatus ReadStatus();
bool ReadLocalView(LocalView& view);
int ApplyLocalAction(const ActionTarget& target);

} // namespace brook::debug_pairing
