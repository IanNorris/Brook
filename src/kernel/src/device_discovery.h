#pragma once

#include <stdint.h>

namespace brook {

void DeviceDiscoveryMountBoot();
void DeviceDiscoveryStart();
void DeviceDiscoveryAddHidraw(unsigned index, uint32_t identity, uint16_t vendor, uint16_t product,
                              const void* descriptor, unsigned length);
void DeviceDiscoveryRemoveHidraw(unsigned index, uint32_t identity);

} // namespace brook
