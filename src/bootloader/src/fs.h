#pragma once
#include <Uefi.h>
#include <stdint.h>
#include <Protocol/SimpleFileSystem.h>

namespace brook
{
namespace bootloader
{

enum class FileReadState { Failed, Missing, Empty, Read };

// Only the filesystem containing this loaded EFI image.
EFI_FILE_PROTOCOL* OpenLoadedEspRoot(EFI_HANDLE image, EFI_BOOT_SERVICES*);

// Read the entire contents of a file from the EFI System Partition into a
// freshly allocated EfiLoaderData buffer. Sets *outSize to the file size.
// Returns a pointer to the buffer on success, nullptr on failure.
// maximumSize bounds the on-disk file before allocating; prefixSize reads only
// that many bytes of a preallocated slot (and must not exceed its file size).
// If provided, state distinguishes missing or empty files from an I/O failure.
// The caller is responsible for freeing the buffer via FreePages.
uint8_t* ReadFile(
    EFI_HANDLE          imageHandle,
    EFI_BOOT_SERVICES*  bootServices,
    const char16_t*     path,
    UINTN*              outSize,
    UINTN               maximumSize = 512u * 1024u * 1024u,
    UINTN               prefixSize = 0,
    FileReadState*      state = nullptr);

} // namespace bootloader
} // namespace brook
