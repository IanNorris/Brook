#include "rtx_pairing_worker_image.h"

#include "../../shared/update/payload.h"
#include "rtx_pairing_worker_digest.h"
#include "string.h"
#include "usb_system.h"
#include "vfs.h"

namespace brook {
namespace {

bool ValidWorker(const ExecutableImage& image)
{
    char interpreter[2]{};
    if (!image.data || !image.size || image.size>RtxPairingWorkerLimit ||
        !ElfValidateMainImage(image.data,image.size) || ElfIsIa32Executable(image.data,image.size) ||
        !ElfMainInterpreter(image.data,image.size,interpreter,sizeof(interpreter)) || interpreter[0])
        return false;
    uint8_t hash[32]{};
    BrookUpdateHash(image.data,image.size,hash);
    constexpr char hex[]="0123456789abcdef";
    unsigned difference=0;
    for (unsigned i=0;i<sizeof(hash);++i) {
        difference |= RtxPairingWorkerSha256[i*2] ^ hex[hash[i] >> 4];
        difference |= RtxPairingWorkerSha256[i*2+1] ^ hex[hash[i] & 15];
    }
    return difference==0;
}

} // namespace

int RtxPairingReadWorker(ExecutableImage& image)
{
    if (image.data || image.size) return -22;
    if (!UsbSystemPairingBackingAvailable()) return -19;
    Vnode* node=nullptr;
    char resolved[sizeof(RtxPairingWorkerPath)]{};
    VnodeStat entry{};
    int error=VfsOpenExecutable(RtxPairingWorkerPath,&node,resolved,sizeof(resolved));
    if (!error) error=VfsStat(node,&entry);
    if (!error && (strcmp(resolved,RtxPairingWorkerPath) || entry.uid || entry.gid ||
        (entry.mode & 0170022) != 0100000 || !entry.size || entry.size>RtxPairingWorkerLimit))
        error=-13;
    if (!error) error=ReadExecutableImage(node,&image);
    if (node) VfsRelease(node);
    if (!error && (!ValidWorker(image) || !UsbSystemPairingBackingAvailable()))
        error=-13;
    if (error) FreeExecutableImage(&image);
    return error;
}

} // namespace brook
