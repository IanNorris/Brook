#pragma once
#include "../../shared/update/feature_flag_history.h"
namespace brook {
struct BootProtocol;
struct BootFeatureStatus {
    features::Journal journal;
    features::Config selected;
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
} // namespace brook
