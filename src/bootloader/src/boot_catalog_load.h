#pragma once
#include <Uefi.h>
#include "boot_protocol/boot_protocol.h"

namespace brook { namespace bootloader {
enum class BootCatalogResult { Absent, Loaded, Blocked };
enum : unsigned { BootCatalogRtx = 1, BootCatalogDell = 2 };
BootCatalogResult LoadBootCatalog(EFI_HANDLE, EFI_BOOT_SERVICES*, unsigned platform,
    uint8_t*& kernel, UINTN& kernelBytes, uint8_t*& initrd, UINTN& initrdBytes,
    BootCatalogHandoff& selected, bool* selectedActive = nullptr);
}}
