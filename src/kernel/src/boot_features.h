#pragma once
#include <stddef.h>
#include "../../shared/update/feature_flag_history.h"
#include "../../shared/update/feature_flag_mask.h"
#include "../../shared/brook_feature_control.h"
namespace brook {
struct BootProtocol;
struct BootFeatureStatus {
    features::Journal journal;
    features::Config selected;
    // Small inline copies keep a returned status snapshot stable after the
    // next runtime commit. Boot Config pointers still refer to the handoff.
    bool runtimeOverlay = false;
    char savedRuntime[features::kFlagCount][8]{};
    features::AdmissionMask applied;
    features::AdmissionMask acknowledgedGlassOverlay;
    features::AdmissionMask unverifiedGlass;
    uint64_t proposalRequestedAt = 0;
    char proposalActor[features::kActorBytes]{};
    features::Origin proposalOrigin = features::Origin::Image;
    bool safe = false;
    bool signedRequests = false;
    bool localChanges = false;
    bool hasEsp = false;
    bool rootStick = false;
    uint8_t esp[16]{};
};
BootFeatureStatus BootFeaturesStatus();
void BootFeatureDescribe(const BootFeatureStatus& status, unsigned index, BrookFeatureRow& row);
inline bool BootFeatureGlassControl(unsigned index) {
    using namespace features;
    return index==Lookup({"nv-glass-blur",sizeof("nv-glass-blur")-1}) ||
           index==Lookup({"nv-glass-latch-ready",sizeof("nv-glass-latch-ready")-1});
}
inline features::Text BootFeatureSaved(const BootFeatureStatus& status, unsigned index) {
    const auto& live = status.savedRuntime[index];
    if (!status.runtimeOverlay ||
        (features::kFlags[index].phase != features::Phase::Runtime && !BootFeatureGlassControl(index)))
        return status.selected.saved[index];
    return live[0] ? features::Text{live, features::Length(live)} : features::Text{};
}

struct BootFeatureHistoryPage {
    uint64_t index = 0, count = 0;
    features::HistoryBytes bytes;
    features::HistoryEntry entry;
    features::Config before, proposed;
    bool beforeAvailable = false, proposedAvailable = false;
};
int BootFeaturesReadHistory(uint64_t index, BootFeatureHistoryPage& page);
void BootFeatureGlassAppliedUnverified(unsigned index, bool unverified);
void BootFeaturesPublishJournal(const features::Journal& journal, const features::Config* proposal = nullptr,
                                unsigned acknowledgedGlassIndex = features::kFlagCount);
void BootFeaturesCapture(const BootProtocol* protocol);
void BootFeaturesInspect();
bool BootFeatureXwaylandDri3Requested();
features::Text BootFeatureTrial2cRuntimeDefault(const char* name);
features::Text BootFeatureOverride(const char* name, features::Platform platform = features::Platform::Any);
features::Text BootFeatureRuntimeInitial(const char* name, features::Platform platform);
void BootFeatureApplied(const char* name);
void BootFeaturesStartKeepWorker();
bool BootFeatureVerifyRemote(features::Record record, const uint8_t esp[16], features::Config& config);
bool BootVerifyRtxUpdateSignature(const uint8_t* bytes, size_t length, const uint8_t* signature);
} // namespace brook
