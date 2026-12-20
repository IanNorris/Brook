#include <cassert>
#include <cstring>
#include <initializer_list>

#define BROOK_NV_GSP 1
#define BROOK_NV_DISPLAY 1
#include "nv_gsp_live.h"
#include "nv_aux_lock.h"
#include "update/feature_flags.h"
#include "update/feature_flag_trial2c.h"

namespace brook {
namespace {
bool gpuNode = true, glassProvisioned = true, glassBoot = true, rmDisplay = false;
bool g_rmRunning = true, g_finiDone = false;
unsigned g_busy = 0;
features::Trial2cPreset trial2c = features::Trial2cPreset::None;
NvAuxLock aux;
bool NvDrmNodeEnabled() { return gpuNode; }
bool NvDispGlassBootProvisioned() { return glassProvisioned; }
bool NvDispGlassBootEnabled() { return glassBoot; }
bool NvDispRmBoot() { return rmDisplay; }
NvAuxLock* NvAuxSharedLock() { return &aux; }
bool standbyReady = true, standbyOn = true;
unsigned standbyMinutes = 10;
bool NvDispStandbySupported() { return standbyReady; }
bool NvDispStandbyEnabled() { return standbyOn; }
void NvDispStandbySetEnabled(bool on) { standbyOn = on; }
unsigned NvDispStandbyMinutes() { return standbyMinutes; }
void NvDispStandbySetMinutes(unsigned minutes) { standbyMinutes = minutes; }
bool NvDispStandbyImageDefault() { return true; }

namespace nvperfhold {
enum class Mode { Off, Display, Busy };
const char* ModeName(Mode mode) {
    switch (mode) {
        case Mode::Off: return "off";
        case Mode::Display: return "display";
        case Mode::Busy: return "busy";
    }
    return "";
}
}
struct PerfHold {
    nvperfhold::Mode current = nvperfhold::Mode::Display;
    unsigned cap = 0;
    nvperfhold::Mode mode() const { return current; }
    unsigned MaxHoldS() const { return cap; }
    void SetMaxHoldS(uint64_t value) { cap = unsigned(value); }
} g_perfHold;
struct {
    nvperfhold::Mode mode = nvperfhold::Mode::Display;
    unsigned cap_min = 0;
} g_imagePerfHold;
bool g_imageGpuStats = false;
namespace nvgpustats {
struct GpuStats {
    bool enabled = false;
    bool Enabled() const { return enabled; }
} g_stats;
}
void NvdSetGpuStats(bool on) { nvgpustats::g_stats.enabled = on; }
void PerfHoldSet(nvperfhold::Mode mode) { g_perfHold.current = mode; }
bool EnsurePerfHoldThread(nvperfhold::Mode) { return true; }
unsigned FeatureNumber(features::Text value) {
    unsigned result = 0;
    for (unsigned i = 0; i < value.size; ++i) result = result * 10 + unsigned(value.data[i] - '0');
    return result;
}
void KPrintf(const char*, ...) {}
// Glass priority (T34): the policy bit and a live-apply log, as GlassPrioritySet
// stores the policy before it tries RM.
bool g_nvGlassPriority = false, g_nvGlassImagePriority = true;
unsigned glassPriorityApplies = 0;
void GlassPrioritySet(bool on) { g_nvGlassPriority = on; ++glassPriorityApplies; }
// Light present (T34): the desktop policy bit.
bool lightPolicy = false;
bool DesktopPresentLightEnabled() { return lightPolicy; }
void DesktopPresentLightSet(bool on) { lightPolicy = on; }
}

features::Text BootFeatureTrial2cRuntimeDefault(const char* name)
{
    return features::Trial2cImageDefault(name, features::Platform::Nvidia, features::Phase::Runtime, trial2c);
}

#include "nv_gsp_runtime_features.inc"

namespace {
using features::LiveControl;
template <size_t N>
auto Index(const char (&name)[N]) { return features::Lookup({name, N - 1}); }
const auto unlock = unsigned(Index("nv-aux-frame-unlock"));
const auto cache = unsigned(Index("nv-glass-import-cache"));
const auto stats = unsigned(Index("nv-drm-gpu-stats"));
const auto hold = unsigned(Index("nv-gpu-perf-hold"));
const auto cap = unsigned(Index("nv-gpu-perf-hold-min"));
const auto priority = unsigned(Index("nv-glass-priority"));
const auto light = unsigned(Index("nv-glass-light-present"));

struct Receipt {
    int calls = 0;
    int result = 0;
    bool unlockBefore = false;
    bool cacheBefore = false;
};

int Commit(void* data) {
    auto& receipt = *static_cast<Receipt*>(data);
    ++receipt.calls;
    assert(aux.FrameUnlocked() == receipt.unlockBefore);
    assert(aux.ImportCacheEnabled() == receipt.cacheBefore);
    bool out = false, on = true;
    // Transient access must never slip between persistent commit and application.
    assert(NvGspAuxRuntimeControl(LiveControl::NvidiaAuxFrameUnlock, &on, out) == -16);
    return receipt.result;
}

void Read(unsigned index, const char* expected) {
    char actual[NvRuntimeFeatureValueSize]{};
    assert(NvGspRuntimeFeatureRead(index, actual) == 0);
    assert(!strcmp(actual, expected));
}

void Transaction() {
    assert(unlock < features::kFlagCount && cache < features::kFlagCount);
    aux.SetImageImportCache(true);
    aux.SetImportCache(true);
    Read(unlock, "off");
    Read(cache, "on");
    const NvRuntimeFeatureEdit edited[] = {
        {unlock, "on", 2, "off"}, {cache, "off", 3, "on"},
        {hold, "busy", 4, "display"}, {cap, "2", 1, "0"}, {stats, "on", 2, "off"},
    };
    Receipt receipt{0, -5, false, true};
    assert(NvGspRuntimeFeaturesApply(edited, 5, Commit, &receipt) == -5);
    assert(receipt.calls == 1);
    Read(unlock, "off");
    Read(cache, "on");
    receipt.result = 0;
    assert(NvGspRuntimeFeaturesApply(edited, 5, Commit, &receipt) == 0);
    assert(receipt.calls == 2);
    Read(unlock, "on");
    Read(cache, "off");
    Read(hold, "busy");
    Read(cap, "2");
    Read(stats, "on");
    assert(NvGspRuntimeFeaturesApply(edited, 5, Commit, &receipt) == -116);
    assert(receipt.calls == 2);
    const NvRuntimeFeatureEdit reset[] = {{unlock, nullptr, 0, "on"}, {cache, nullptr, 0, "off"}};
    receipt.unlockBefore = true;
    receipt.cacheBefore = false;
    assert(NvGspRuntimeFeaturesApply(reset, 2, Commit, &receipt) == 0);
    Read(unlock, "off");
    Read(cache, "on");
    assert(receipt.calls == 3);
    bool on = true, effective = false;
    assert(NvGspAuxRuntimeControl(LiveControl::NvidiaAuxFrameUnlock, &on, effective) == 0 && effective);
    Read(unlock, "on");
    assert(receipt.calls == 3);
}

void Trial2cRuntimeReset()
{
    for (const auto arm : {features::Trial2cPreset::All, features::Trial2cPreset::WithoutScheduler,
                           features::Trial2cPreset::WithoutGlass, features::Trial2cPreset::WithoutDrm}) {
        trial2c = arm;
        aux.SetFrameUnlocked(false);  // Explicit persisted Off.
        aux.SetImportCache(true);
        Receipt receipt{0, 0, false, true};
        const NvRuntimeFeatureEdit reset[] = {{unlock, nullptr, 0, "off"}};
        assert(NvGspRuntimeFeaturesApply(reset, 1, Commit, &receipt) == 0);
        assert(receipt.calls == 1);
        Read(unlock, arm == features::Trial2cPreset::WithoutGlass ? "off" : "on");
    }
    trial2c = features::Trial2cPreset::None;
}

// The two T34 live switches: priority follows the image marker when unset,
// light present defaults on (20 Dec); both apply through the same transaction.
void GlassSwitches() {
    assert(priority < features::kFlagCount && light < features::kFlagCount);
    assert(features::kFlags[priority].application == features::ApplyKind::Live &&
           features::kFlags[light].application == features::ApplyKind::Live);
    assert(!strcmp(features::kFlags[light].currentDefault, "on"));
    assert(RuntimeValue(RuntimeOptionFor(priority), {}) == 1);   // the image default follows the marker
    assert(RuntimeValue(RuntimeOptionFor(light), {}) == 1);
    Read(priority, "off");
    Read(light, "off");
    Receipt receipt{0, 0, aux.FrameUnlocked(), aux.ImportCacheEnabled()};
    const NvRuntimeFeatureEdit on[] = {{priority, "on", 2, "off"}, {light, "on", 2, "off"}};
    assert(NvGspRuntimeFeaturesApply(on, 2, Commit, &receipt) == 0);
    Read(priority, "on");
    Read(light, "on");
    assert(glassPriorityApplies == 1 && g_nvGlassPriority && lightPolicy);
    // Unset returns to the image defaults: the marker (on) and on.
    const NvRuntimeFeatureEdit reset[] = {{priority, nullptr, 0, "on"}, {light, nullptr, 0, "on"}};
    assert(NvGspRuntimeFeaturesApply(reset, 2, Commit, &receipt) == 0);
    Read(priority, "on");
    Read(light, "on");
    assert(glassPriorityApplies == 1 && lightPolicy);   // no change, no second RM attempt
    // Off is a saved value and survives as such.
    const NvRuntimeFeatureEdit lightOff[] = {{light, "off", 3, "on"}};
    assert(NvGspRuntimeFeaturesApply(lightOff, 1, Commit, &receipt) == 0);
    Read(light, "off");
    assert(!lightPolicy);
    const NvRuntimeFeatureEdit off[] = {{priority, "off", 3, "on"}};
    assert(NvGspRuntimeFeaturesApply(off, 1, Commit, &receipt) == 0);
    Read(priority, "off");
    assert(glassPriorityApplies == 2);
}

void Unsupported() {
    bool on = true, effective = false;
    Receipt receipt{};
    const NvRuntimeFeatureEdit edited[] = {{unlock, "on", 2, nullptr}, {cache, "on", 2, nullptr}};
    char value[NvRuntimeFeatureValueSize]{};
    for (bool* gate : {&gpuNode, &glassProvisioned, &glassBoot, &g_rmRunning}) {
        *gate = false;
        assert(NvGspRuntimeFeatureRead(cache, value) == -19);
        assert(NvGspAuxRuntimeControl(LiveControl::NvidiaGlassImportCache, &on, effective) == -19);
        assert(NvGspRuntimeFeaturesApply(edited, 2, Commit, &receipt) == -19);
        *gate = true;
    }
    rmDisplay = true;
    assert(!NvGspAuxRuntimeSupported());
    assert(NvGspRuntimeFeaturesApply(edited, 2, Commit, &receipt) == -19);
    rmDisplay = false;
    g_finiDone = true;
    assert(NvGspRuntimeFeaturesApply(edited, 2, Commit, &receipt) == -19);
    g_finiDone = false;
    assert(!effective && receipt.calls == 0);
}
}
}

int main() {
    brook::Transaction();
    brook::Trial2cRuntimeReset();
    brook::GlassSwitches();
    brook::Unsupported();
}
