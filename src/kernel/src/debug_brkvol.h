#pragma once
namespace brook {
// "bridge hardware brkvol ..." (see debug_brkvol.cpp). False when the command
// is not a brkvol command; true once a reply was sent.
bool DebugBrkvolCommand(const char* command);
#if defined(BROOK_BRKVOL_QEMU_SCRIPT)
void BrkvolRunQemuScript();
#endif
}
