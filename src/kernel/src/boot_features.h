#pragma once
#include "../../shared/update/feature_flags.h"
namespace brook {
struct BootProtocol;
void BootFeaturesCapture(const BootProtocol* protocol);
void BootFeaturesInspect();
features::Text BootFeatureOverride(const char* name, features::Platform platform = features::Platform::Any);
void BootFeatureApplied(const char* name);
void BootFeaturesStartKeepWorker();
bool BootFeatureVerifyRemote(features::Record record, const uint8_t esp[16], features::Config& config);
} // namespace brook
