#include "rtx_pairing_worker_image.h"

#include "../../shared/update/payload.h"
#include "rtx_pairing_worker_digest.h"
#include "string.h"
#include "usb_system.h"
#include "vfs.h"
#if defined(__BROOK_KERNEL__)
#include "serial.h"
#endif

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

// The INITRD is FAT: /boot/BRKPAIR.ELF resolves to the stored /BOOT/BRKPAIR.ELF.
// FAT names are case-insensitive, so only an ASCII case difference is the
// same entry; anything else (another directory, a link target) is refused.
static bool SameFatPath(const char* resolved,const char* expected)
{
    for(;;++resolved,++expected) {
        char a=*resolved, b=*expected;
        if(a>='a' && a<='z')a=char(a-32);
        if(b>='a' && b<='z')b=char(b-32);
        if(a!=b)return false;
        if(!a)return true;
    }
}

int RtxPairingReadWorker(ExecutableImage& image)
{
    if (image.data || image.size) return -22;
    if (!UsbSystemPairingBackingAvailable()) return -19;
    Vnode* node=nullptr;
    char resolved[sizeof(RtxPairingWorkerPath)]{};
    VnodeStat entry{};
    int error=VfsOpenExecutable(RtxPairingWorkerPath,&node,resolved,sizeof(resolved));
    if (!error) error=VfsStat(node,&entry);
    if (!error && !entry.mode && !entry.isDir) {
        // The INITRD's FAT carries no permission bits (mode 0). It is the
        // SET.BIN-bound boot image, and the pinned digest below
        // authenticates the bytes, so treat it as a read-only regular file.
        entry.mode=0100555;
    }
    const char* refusal=error?"open":nullptr;
    if (!error && (!SameFatPath(resolved,RtxPairingWorkerPath) || entry.uid || entry.gid ||
        (entry.mode & 0170022) != 0100000 || !entry.size || entry.size>RtxPairingWorkerLimit)) {
        error=-13;
        refusal="metadata";
    }
    if (!error) {
        error=ReadExecutableImage(node,&image);
        if (error) refusal="read";
    }
    if (node) VfsRelease(node);
    if (!error && (!ValidWorker(image) || !UsbSystemPairingBackingAvailable())) {
        error=-13;
        refusal="image";
    }
#if defined(__BROOK_KERNEL__)
    // Public facts only: never image bytes.
    if (refusal)
        SerialPrintf("RTX_PAIRING worker_image refused=%s error=%d resolved=%s mode=%x uid=%u gid=%u size=%lu\n",refusal,error,resolved,
                     unsigned(entry.mode),unsigned(entry.uid),unsigned(entry.gid),(unsigned long)entry.size);
#else
    (void)refusal;
#endif
    if (error) FreeExecutableImage(&image);
    return error;
}

} // namespace brook
