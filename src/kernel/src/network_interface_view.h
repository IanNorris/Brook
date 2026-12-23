#pragma once
#include <stdint.h>

namespace brook {
struct InterfaceView {
    uint32_t index, flags, mtu, address, netmask;
    uint16_t hardwareType;
    uint8_t mac[6];
    char name[16];
    // Default gateway (network order) on this interface, or 0.
    uint32_t gateway = 0;
    // RFC 2863 operational state (IF_OPER_*): 0 unknown, 2 down, 6 up.
    uint8_t operState = 0;
    // Address came from DHCP (route protocol 16) rather than static setup.
    bool dynamic = false;
};

} // namespace brook
