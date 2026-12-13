#pragma once
#include <stdint.h>

namespace brook {
struct Device; struct Process; struct Vnode; struct ExecutableImage;
// Returns an owned image only after digest and static ELF checks pass.
int ReadPinnedBootFsck(ExecutableImage*, const char** problem);

// The single Linux-ABI route to a block device in a USB-system boot:
// /dev/brook-usb-system, a view of the admitted BROOK_SYSTEM adapter only.
// It exists for one tracked e2fsck child while its session is active. Every
// open and transfer rechecks that the caller is that child and the session
// is still active, so the view is useless once the session ends. One session
// per boot; it is never reopened.
// CryptRepair (13 Dec): the unlocked encrypted volume's plaintext device,
// /dev/brook-crypt-check, in a second session independent of the first.
enum class BootFsckAccess : uint8_t { UsbRepair, GenericReadOnly, CryptRepair };
inline constexpr char GenericDataFsckDevice[] = "/dev/brook-generic-data";
inline constexpr char CryptFsckDevice[] = "/dev/brook-crypt-check";
bool UsbSystemFsckSessionBegin(Device* adapter, const Process* child,
                               BootFsckAccess access = BootFsckAccess::UsbRepair);
Vnode* UsbSystemFsckOpenLinux(uint64_t flags, int* error,
                             BootFsckAccess access = BootFsckAccess::UsbRepair);
// Revokes the view. True when no descriptor or transfer remains.
bool UsbSystemFsckSessionEnd(BootFsckAccess access = BootFsckAccess::UsbRepair);
// The checker's stdout/stderr (DebugConsole writes) while the session is
// active; ignored for any other writer.
void UsbSystemFsckCapture(const Process* writer, const char* text, uint32_t bytes);
const char* UsbSystemFsckTranscriptText(uint32_t* length, bool* truncated,
                                        BootFsckAccess access = BootFsckAccess::UsbRepair);
}
