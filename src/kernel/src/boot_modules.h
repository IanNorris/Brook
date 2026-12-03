#pragma once
#include <stdint.h>

namespace brook {
inline constexpr char BootModuleFailureFile[] = "BOOTFAIL.BIN";

struct BootModuleFailureRecord {
    char reason[160];
    uint32_t checksum;
};

void BootModuleRequiredFailure(const char* kind, const char* name);
bool BootModuleFailed();
bool BootModuleCopyFailureRecord(BootModuleFailureRecord&);
void BootModuleRestoreFailure(const BootModuleFailureRecord&);
void BootModuleReadPreviousFailure();
void BootModulePrependBuildNotes(char* notes, unsigned capacity);
}
