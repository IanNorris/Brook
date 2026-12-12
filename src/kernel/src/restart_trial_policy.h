#pragma once
// restart_trial_policy.h -- one restart rule for every machine (PLAN
// quirks-12dec step 5; Ian, 12 Dec answer 2).
//
// A restart while a trial build is running carries an explicit choice made by
// the agent that issues it:
//   keep     boot the same trial again, still unconfirmed (the default)
//   confirm  accept the running trial before anything closes, then restart
//   fallback let the loader return to the last confirmed build
// An unauthenticated or lifecycle restart can never confirm and defaults to
// keep: nothing auto-confirms a trial. A crash (no orderly restart, so no
// keep record) still falls back to the last confirmed build.
//
// The forced-restart commit rule is the same everywhere: only an
// authenticated bridge `restart_force` commits by itself after the checked
// sync; any other restart stops at Ready until an explicit `commit`. A
// forced restart that takes over a stuck request still escalates at once.
//
// Pure: host-tested in src/tests/test_shutdown.
#include <stdint.h>

namespace brook {

enum class RestartTrialChoice : uint8_t { Default, Keep, Confirm, Fallback };

inline const char* RestartTrialChoiceName(RestartTrialChoice c) {
    switch (c) {
    case RestartTrialChoice::Default: return "default";
    case RestartTrialChoice::Keep: return "keep";
    case RestartTrialChoice::Confirm: return "confirm";
    case RestartTrialChoice::Fallback: return "fallback";
    }
    return "invalid";
}

// "keep" | "confirm" | "fallback"; false for anything else.
inline bool ParseRestartTrialChoice(const char* text, RestartTrialChoice& out) {
    auto is = [&](const char* s) {
        const char* t = text;
        while (*s && *t == *s) { ++s; ++t; }
        return !*s && !*t;
    };
    if (!text) return false;
    if (is("keep")) out = RestartTrialChoice::Keep;
    else if (is("confirm")) out = RestartTrialChoice::Confirm;
    else if (is("fallback")) out = RestartTrialChoice::Fallback;
    else return false;
    return true;
}

// The effective choice for a request from the bridge or lifecycle channel,
// or -1 (EPERM) when the caller may not make it.
inline int ResolveRestartTrialChoice(RestartTrialChoice requested, bool authenticated, RestartTrialChoice& out) {
    if (requested == RestartTrialChoice::Confirm && !authenticated) return -1;
    out = requested == RestartTrialChoice::Default ? RestartTrialChoice::Keep : requested;
    return 0;
}

// Whether a fresh restart commits by itself once the checked sync is Ready.
inline bool RestartAutoCommits(bool forceRestart, bool fromBridge, bool authenticated) {
    return forceRestart && fromBridge && authenticated;
}

} // namespace brook
