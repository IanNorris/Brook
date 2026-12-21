// Reuse the existing deterministic lifecycle and queue assertions through the
// Rust facade. The C++ test and original implementation remain unchanged.
#include "rust_facade/ArpNeighbor.h"
#define ArpNeighborTable rust_facade::ArpNeighborTable
#include "../test_arp_neighbor/main.cpp"
#undef ArpNeighborTable
