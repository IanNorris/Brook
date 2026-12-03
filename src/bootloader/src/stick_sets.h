#pragma once
#include <Uefi.h>
#include <stdint.h>
#include "boot_protocol/boot_protocol.h"
namespace brook { namespace bootloader {
bool ReadStickFeatures(EFI_HANDLE image, EFI_BOOT_SERVICES* bs, const BootStick& stick,
                       bool safe, BootFeatureFiles& out, bool catalogActive);
// STICK_SETS=1: verify SET.BIN (root) or PREV/SET.BIN and load that pair.
// Consumes TRIAL.BIN (renamed to TRIAL.RUN) before a trial boot; an
// unconfirmed TRIAL.RUN selects only the confirmed fallback. Fills the volume
// identity. required stays true for journal and trial boots to prevent an
// unverified configured-kernel fallback when no eligible set can load.
void FillStickVolume(EFI_HANDLE image, EFI_BOOT_SERVICES* bs, BootStick& out);
bool LoadStickSet(EFI_HANDLE image, EFI_BOOT_SERVICES* bs, uint8_t*& kernel, UINTN& kernelBytes,
                  uint8_t*& initrd, UINTN& initrdBytes, BootStick& out, bool& required);
}}
