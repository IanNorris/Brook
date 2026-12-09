#include <cassert>
#include <cstring>
#include "rtx_pairing_worker_image.h"
#include "vfs.h"

namespace brook {
namespace {
constexpr char Payload[]="pairing-worker-fixture";
uint8_t imageBytes[sizeof(Payload)-1];
Vnode node{};
VnodeStat entry{};
bool backing=true, interpreter=false, ia32=false, validElf=true, pathMatches=true, upperCase=false;
unsigned opens=0, reads=0, releases=0, freed=0;
}
bool UsbSystemPairingBackingAvailable() { return backing; }
int VfsOpenExecutable(const char* path,Vnode** out,char* resolved,uint32_t capacity) {
    assert(std::strcmp(path,RtxPairingWorkerPath)==0);
    const char* result=pathMatches ? (upperCase ? "/BOOT/BRKPAIR.ELF" : path) : "/other";
    assert(std::strlen(result)<capacity);
    std::strcpy(resolved,result);
    *out=&node;
    ++opens;
    return 0;
}
int VfsStat(Vnode* source,VnodeStat* out) { assert(source==&node); *out=entry; return 0; }

void VfsRelease(Vnode* source) { assert(source==&node); ++releases; }
int ReadExecutableImage(Vnode* source,ExecutableImage* image) {
    assert(source==&node);
    ++reads;
    *image={imageBytes,sizeof(imageBytes),1};
    return 0;
}
void FreeExecutableImage(ExecutableImage* image) { if (image->data) ++freed; *image={}; }
bool ElfValidateMainImage(const uint8_t*,uint64_t) { return validElf; }
bool ElfIsIa32Executable(const uint8_t*,uint64_t) { return ia32; }
bool ElfMainInterpreter(const uint8_t*,uint64_t,char* text,uint32_t capacity) {
    assert(capacity>=2);
    text[0]=interpreter ? '/' : 0;
    return true;
}
}

int main() {
    using namespace brook;
    ExecutableImage image{};
    std::memcpy(imageBytes,Payload,sizeof(imageBytes));
    entry.mode=0100755;
    entry.size=sizeof(imageBytes);

    backing=false;
    assert(RtxPairingReadWorker(image)==-19 && !opens && !reads);
    backing=true;
    assert(RtxPairingReadWorker(image)==0 && image.data && reads==1 && releases==1);
    FreeExecutableImage(&image);

    imageBytes[1]^=1;
    assert(RtxPairingReadWorker(image)==-13 && !image.data);
    imageBytes[1]^=1;
    interpreter=true;
    assert(RtxPairingReadWorker(image)==-13 && !image.data);
    interpreter=false;
    ia32=true;
    assert(RtxPairingReadWorker(image)==-13 && !image.data);
    ia32=false;
    validElf=false;
    assert(RtxPairingReadWorker(image)==-13 && !image.data);
    validElf=true;
    assert(freed==5);
    const unsigned checkedReads=reads;

    pathMatches=false;
    assert(RtxPairingReadWorker(image)==-13);
    pathMatches=true;
    entry.gid=1000;
    assert(RtxPairingReadWorker(image)==-13);
    entry.gid=0;
    entry.mode=0100777;
    assert(RtxPairingReadWorker(image)==-13);
    entry.mode=0100755;
    entry.size=RtxPairingWorkerLimit+1;
    assert(RtxPairingReadWorker(image)==-13);
    assert(reads==checkedReads && opens==releases);

    // FAT INITRD stat: no mode bits. Accepted as read-only; the digest still decides.
    entry.size=sizeof(imageBytes);
    entry.mode=0;
    assert(RtxPairingReadWorker(image)==0 && image.data);
    FreeExecutableImage(&image);
    validElf=false;
    assert(RtxPairingReadWorker(image)==-13);
    validElf=true;
    upperCase=true; // the FAT stores BOOT/BRKPAIR.ELF
    assert(RtxPairingReadWorker(image)==0 && image.data);
    FreeExecutableImage(&image);
    upperCase=false;
    assert(opens==releases);
}
