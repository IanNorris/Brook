#include "fs.h"
#include "memory.h"
#include "console.h"

#include "Protocol/LoadedImage.h"
#include "Protocol/SimpleFileSystem.h"
#include "Guid/FileInfo.h"

namespace brook
{
namespace bootloader
{

EFI_FILE_PROTOCOL* OpenLoadedEspRoot(EFI_HANDLE imageHandle, EFI_BOOT_SERVICES* bootServices)
{
    if (!imageHandle || !bootServices || !bootServices->HandleProtocol || !bootServices->OpenProtocol)
        return nullptr;
    EFI_GUID loadedGuid = EFI_LOADED_IMAGE_PROTOCOL_GUID;
    EFI_GUID fsGuid = EFI_SIMPLE_FILE_SYSTEM_PROTOCOL_GUID;
    EFI_LOADED_IMAGE_PROTOCOL* loaded = nullptr;
    if (EFI_ERROR(bootServices->HandleProtocol(imageHandle, &loadedGuid, reinterpret_cast<void**>(&loaded))) ||
        !loaded || !loaded->DeviceHandle)
        return nullptr;
    EFI_SIMPLE_FILE_SYSTEM_PROTOCOL* fs = nullptr;
    if (EFI_ERROR(bootServices->OpenProtocol(loaded->DeviceHandle, &fsGuid, reinterpret_cast<void**>(&fs),
                                            imageHandle, nullptr, EFI_OPEN_PROTOCOL_GET_PROTOCOL)) || !fs)
        return nullptr;
    EFI_FILE_PROTOCOL* root = nullptr;
    return EFI_ERROR(fs->OpenVolume(fs, &root)) ? nullptr : root;
}

uint8_t* ReadFile(
    EFI_HANDLE         imageHandle,
    EFI_BOOT_SERVICES* bootServices,
    const char16_t*    path,
    UINTN*             outSize,
    UINTN              maximumSize,
    UINTN              prefixSize,
    FileReadState*     state)
{
    if (state) *state = FileReadState::Failed;
    EFI_GUID fileInfoGuid = EFI_FILE_INFO_ID;
    EFI_FILE_PROTOCOL* root = OpenLoadedEspRoot(imageHandle, bootServices);
    if (!root) return nullptr;

    EFI_FILE_PROTOCOL* file = nullptr;
    auto status = root->Open(root, &file, (CHAR16*)path, EFI_FILE_MODE_READ, 0);
    if (EFI_ERROR(status))
    {
        if (state && status == EFI_NOT_FOUND) *state = FileReadState::Missing;
        root->Close(root);
        return nullptr;
    }

    // Get file size via EFI_FILE_INFO
    UINT8 infoBuffer[256];
    UINTN infoSize = sizeof(infoBuffer);
    status = file->GetInfo(file, &fileInfoGuid, &infoSize, infoBuffer);
    if (EFI_ERROR(status) || infoSize < SIZE_OF_EFI_FILE_INFO)
    {
        file->Close(file);
        root->Close(root);
        return nullptr;
    }

    EFI_FILE_INFO* info = (EFI_FILE_INFO*)infoBuffer;
    UINTN fileSize = (UINTN)info->FileSize;
    if ((info->Attribute & EFI_FILE_DIRECTORY) || info->FileSize > maximumSize || prefixSize > fileSize) {
        file->Close(file);root->Close(root);return nullptr;
    }
    if (!fileSize) {
        if (state) *state = FileReadState::Empty;
        file->Close(file);root->Close(root);return nullptr;
    }
    if (prefixSize) fileSize = prefixSize;

    EFI_PHYSICAL_ADDRESS bufferAddr = 0;
    status = bootServices->AllocatePages(AllocateAnyPages, EfiLoaderData,
        (fileSize + EFI_PAGE_SIZE - 1) / EFI_PAGE_SIZE, &bufferAddr);
    if (EFI_ERROR(status)) { file->Close(file);root->Close(root);return nullptr; }
    uint8_t* buffer = (uint8_t*)bufferAddr;

    UINTN readSize = fileSize;
    status = file->Read(file, &readSize, buffer);
    file->Close(file);
    root->Close(root);

    if (EFI_ERROR(status) || readSize != fileSize)
    {
        FreePages(bootServices, bufferAddr, fileSize);
        return nullptr;
    }

    if (state) *state = FileReadState::Read;
    *outSize = fileSize;
    return buffer;
}

} // namespace bootloader
} // namespace brook
