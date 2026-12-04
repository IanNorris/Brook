#pragma once
#include <stddef.h>
#include "../../shared/update/feature_flag_history.h"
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
    uint64_t applied = 0;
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
inline features::Text BootFeatureSaved(const BootFeatureStatus& status, unsigned index) {
    const auto& live = status.savedRuntime[index];
    if (!status.runtimeOverlay || features::kFlags[index].phase != features::Phase::Runtime)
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
void BootFeaturesPublishJournal(const features::Journal& journal, const features::Config* proposal = nullptr);
void BootFeaturesCapture(const BootProtocol* protocol);
void BootFeaturesInspect();
features::Text BootFeatureOverride(const char* name, features::Platform platform = features::Platform::Any);
features::Text BootFeatureRuntimeInitial(const char* name, features::Platform platform);
void BootFeatureApplied(const char* name);
void BootFeaturesStartKeepWorker();
bool BootFeatureVerifyRemote(features::Record record, const uint8_t esp[16], features::Config& config);
bool BootVerifyRtxUpdateSignature(const uint8_t* bytes, size_t length, const uint8_t* signature);
} // namespace brook
