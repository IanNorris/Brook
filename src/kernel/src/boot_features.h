#pragma once
namespace brook {
struct BootProtocol;
void BootFeaturesCapture(const BootProtocol* protocol);
void BootFeaturesInspect();
} // namespace brook
