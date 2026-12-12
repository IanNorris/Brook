// BRKVOL1 encrypted data volumes, kernel side. See cryptvol.h and
// docs/brkvol1-format.md. Compiled only with BROOK_VOLUME_ENCRYPTION.
#include "cryptvol.h"

#if defined(BROOK_VOLUME_ENCRYPTION)
#include "boot_features.h"
#include "boot_volume_key.h"
#include "device.h"
#include "ext2_vfs.h"
#include "gpt.h"
#include "kprintf.h"
#include "memory/virtual_memory.h"
#include "mount_namespace.h"
#include "sync/kmutex.h"
#include "vfs.h"
#if defined(BROOK_CRYPTVOL_QEMU_TEST)
#include "strong_random.h"
#include "tpm.h"
#include "tpm2/tpm2_brkvol.h"
#endif

extern "C" {
#include "../../shared/crypt/brkvol.h"
#include "../../shared/crypt/crypt_prims.h"
}

#ifndef BROOK_CRYPTVOL_ROLE
#define BROOK_CRYPTVOL_ROLE "dev"
#endif

#if defined(BROOK_CRYPTVOL_QEMU_TEST)
inline void* operator new(__SIZE_TYPE__, void* storage) noexcept { return storage; }
#endif

namespace brook {
namespace {

constexpr unsigned MaxVolumes = 4;
constexpr uint32_t Unit = 4096;
#if defined(BROOK_CRYPTVOL_QEMU_TEST)
using tpm2::Status;
constexpr uint32_t ArgonMaxKib = 1u << 20; // kernel cap: 1 GiB per attempt
constexpr char CapEvent[] = "brook: volume unlocked";
#endif

struct Volume;

// Block adapter: XTS-AES-256 over the data area of a BRKVOL1 partition.
// Offsets are plaintext byte offsets; unaligned requests go through a bounce
// unit (read, decrypt, merge, encrypt, write). Serialized per volume.
struct CryptDevice {
    Device device{};
    Volume* volume = nullptr;
    char name[24]{};
};

struct Volume {
    Device* partition = nullptr;
    brkvol_header* header = nullptr; // selected copy (~66 KiB)
    int which = 0;                   // which copy the header came from
    bool unlocked = false, mounted = false, readOnly = false;
    uint8_t vmk[32]{};
    brook_xts xts{};
    uint64_t units = 0;
    uint8_t* bounce = nullptr; // one unit
    KMutex lock{};
    CryptDevice crypt{};
    uint8_t pdrv = 0;
};

Volume g_volumes[MaxVolumes];
unsigned g_volumeCount;
bool g_volumeFlag, g_flagsRead;

#if defined(BROOK_CRYPTVOL_QEMU_TEST)
bool g_sealFlag;
// Pre-cap PCR snapshot (SHA-256 bank, PCR 4, 7, 12 ascending) taken right after
// the authority measurement: the values a later boot of the same loader,
// Secure Boot state and authority reproduces. Enrolment seals to these.
bool g_snapshotValid, g_capped, g_tpmReady;
uint8_t g_snapshot[3][tpm2::DigestBytes];
uint8_t g_binding[16];
#endif

void ReadFlags() {
    if (g_flagsRead) return;
    g_flagsRead = true;
    const auto on = [](const char* name) {
        const auto request = BootFeatureOverride(name);
#if defined(BROOK_CRYPTVOL_QEMU_TEST)
        const bool value = !request.data || features::Matches(request, "on"); // disposable QEMU kernels only
#else
        const bool value = request.data && features::Matches(request, "on");
#endif
        if (request.data) BootFeatureApplied(name);
        return value;
    };
    g_volumeFlag = on("volume-encryption");
#if defined(BROOK_CRYPTVOL_QEMU_TEST)
    g_sealFlag = on("tpm-seal") && !KernelBootVolumeKey().Managed();
    KPrintf("cryptvol: volume-encryption=%s tpm-seal=%s role=%s\n", g_volumeFlag ? "on" : "off",
            g_sealFlag ? "on" : "off", BROOK_CRYPTVOL_ROLE);
#else
    KPrintf("cryptvol: volume-encryption=%s key-source=loader\n", g_volumeFlag ? "on" : "off");
#endif
}

void* PageAlloc(uint64_t bytes) {
    const uint64_t pages = (bytes + 4095) / 4096;
    return reinterpret_cast<void*>(VmmAllocPages(pages).raw());
}
void PageFree(void* p, uint64_t bytes) {
    if (!p) return;
    brook_crypt_wipe(p, bytes);
    VmmFreePages(VirtualAddress(reinterpret_cast<uint64_t>(p)), (bytes + 4095) / 4096);
}
#if defined(BROOK_CRYPTVOL_QEMU_TEST)
extern "C" void* ArgonAlloc(void*, size_t bytes) { return PageAlloc(bytes); }
extern "C" void ArgonFree(void*, void* p, size_t bytes) { PageFree(p, bytes); }

struct RngState { bool failed = false; };
extern "C" void KernelRng(void* ctx, uint8_t* out, size_t len) {
    if (!StrongRandomBytes(out, uint32_t(len))) {
        static_cast<RngState*>(ctx)->failed = true;
        brook_crypt_wipe(out, len);
    }
}
bool TpmRandom(void*, uint8_t* out, uint32_t count) { return StrongRandomBytes(out, count); }

class KernelTransport final : public tpm2::Transport {
public:
    bool Transact(const uint8_t* command, uint32_t commandBytes, uint8_t* response, uint32_t capacity,
                  uint32_t& responseBytes) override {
        const auto result = TpmSealTransact(command, commandBytes, response, capacity, responseBytes);
        if (result == TpmResult::Success) return true;
        KPrintf("cryptvol: tpm transport %s\n", TpmResultName(result));
        return false;
    }
};
// The kernel runs no global constructors: build the client in place on first use.
alignas(KernelTransport) unsigned char g_transportStorage[sizeof(KernelTransport)];
alignas(tpm2::Client) unsigned char g_clientStorage[sizeof(tpm2::Client)];
tpm2::Client* g_clientPtr;
tpm2::Client& Tpm() {
    if (!g_clientPtr) {
        auto* transport = new (g_transportStorage) KernelTransport();
        g_clientPtr = new (g_clientStorage) tpm2::Client(*transport, TpmRandom, nullptr);
    }
    return *g_clientPtr;
}
#define g_client Tpm()

void LogResult(const char* what, const tpm2::Result& r) {
    KPrintf("cryptvol: %s status=%s rc=0x%x cc=0x%x\n", what, tpm2::StatusName(r.status), r.rc, r.command);
}

#endif

// ---- Block adapter ----

int RawRead(Volume& v, uint64_t unit, uint8_t* out) {
    const int n = v.partition->ops->read(v.partition, v.header->data_offset + unit * Unit, out, Unit);
    if (n != int(Unit)) return n < 0 ? n : -5;
    brook_xts_decrypt(&v.xts, unit, out, Unit);
    return 0;
}
int RawWrite(Volume& v, uint64_t unit, uint8_t* plain) {
    brook_xts_encrypt(&v.xts, unit, plain, Unit);
    const int n = DeviceWrite(v.partition, v.header->data_offset + unit * Unit, plain, Unit);
    return n == int(Unit) ? 0 : (n < 0 ? n : -5);
}

int CryptRead(Device* dev, uint64_t offset, void* buf, uint64_t len) {
    auto& v = *static_cast<CryptDevice*>(dev->priv)->volume;
    if (!v.unlocked) return -5;
    const uint64_t size = v.units * Unit;
    if (offset > size || len > size - offset) return -22;
    auto* out = static_cast<uint8_t*>(buf);
    KMutexLock(&v.lock);
    uint64_t done = 0;
    int error = 0;
    while (done < len && !error) {
        const uint64_t at = offset + done, unit = at / Unit, within = at % Unit;
        const uint64_t chunk = (Unit - within) < (len - done) ? (Unit - within) : (len - done);
        if (!within && chunk == Unit) {
            error = RawRead(v, unit, out + done);
        } else if (!(error = RawRead(v, unit, v.bounce))) {
            __builtin_memcpy(out + done, v.bounce + within, chunk);
        }
        done += chunk;
    }
    brook_crypt_wipe(v.bounce, Unit);
    KMutexUnlock(&v.lock);
    return error ? error : int(len);
}

int CryptWrite(Device* dev, uint64_t offset, const void* buf, uint64_t len) {
    auto& v = *static_cast<CryptDevice*>(dev->priv)->volume;
    if (!v.unlocked || v.readOnly) return -30;
    const uint64_t size = v.units * Unit;
    if (offset > size || len > size - offset) return -22;
    const auto* in = static_cast<const uint8_t*>(buf);
    KMutexLock(&v.lock);
    uint64_t done = 0;
    int error = 0;
    while (done < len && !error) {
        const uint64_t at = offset + done, unit = at / Unit, within = at % Unit;
        const uint64_t chunk = (Unit - within) < (len - done) ? (Unit - within) : (len - done);
        if (chunk != Unit) error = RawRead(v, unit, v.bounce); // read-modify-write
        if (!error) {
            __builtin_memcpy(v.bounce + within, in + done, chunk);
            error = RawWrite(v, unit, v.bounce);
        }
        done += chunk;
    }
    brook_crypt_wipe(v.bounce, Unit);
    KMutexUnlock(&v.lock);
    return error ? error : int(len);
}

int CryptIoctl(Device* dev, uint32_t cmd, void*) {
    auto& v = *static_cast<CryptDevice*>(dev->priv)->volume;
    if (cmd == DEVICE_IOCTL_FLUSH) return v.readOnly ? 0 : DeviceFlush(v.partition);
    if (cmd == DEVICE_IOCTL_READ_ONLY && v.readOnly) return 1;
    if (cmd == DEVICE_IOCTL_READ_ONLY && v.partition->ops->ioctl)
        return v.partition->ops->ioctl(v.partition, cmd, nullptr);
    return -95;
}
uint64_t CryptBlockCount(Device* dev) { return static_cast<CryptDevice*>(dev->priv)->volume->units * (Unit / 512); }
uint32_t CryptBlockSize(Device*) { return 512; }

BlockDeviceOps g_cryptOps = {
    .read = CryptRead,
    .write = CryptWrite,
    .ioctl = CryptIoctl,
    .close = nullptr,
    .block_count = CryptBlockCount,
    .block_size = CryptBlockSize,
};

// ---- Header I/O ----

bool ReadHeader(Device* partition, brkvol_header* h, int& which) {
    auto* copies = static_cast<uint8_t*>(PageAlloc(2 * BRKVOL_COPY_BYTES));
    if (!copies) return false;
    const int n = partition->ops->read(partition, 0, copies, 2 * BRKVOL_COPY_BYTES);
    const bool ok = n == int(2 * BRKVOL_COPY_BYTES) &&
                    brkvol_select(copies, copies + BRKVOL_COPY_BYTES, h, &which) == BRKVOL_OK;
    PageFree(copies, 2 * BRKVOL_COPY_BYTES);
    return ok;
}

#if defined(BROOK_CRYPTVOL_QEMU_TEST)
// Spec 4.2 commit order: seqno+1, write one copy, flush, write the other, flush.
int CommitHeader(Volume& v) {
    if (!brkvol_writable(v.header)) return BRKVOL_E_READONLY;
    v.header->seqno += 1;
    brkvol_seal_copy(v.header, v.vmk);
    const uint64_t first = (v.header->seqno % 2) ? BRKVOL_COPY_BYTES : 0;
    const uint64_t order[2] = {first, first ? uint64_t{0} : uint64_t{BRKVOL_COPY_BYTES}};
    for (const uint64_t at : order) {
        if (DeviceWrite(v.partition, at, v.header->raw, BRKVOL_COPY_BYTES) != int(BRKVOL_COPY_BYTES) ||
            DeviceFlush(v.partition) != 0)
            return BRKVOL_E_RESOURCE;
    }
    return BRKVOL_OK;
}

#endif

// ---- Unlock and mount ----

bool Activate(Volume& v, unsigned index, uint8_t* nextDrive = nullptr) {
    if (v.header->flags & BRKVOL_FLAG_REENCRYPT) {
        KPrintf("cryptvol: volume %u has an interrupted rekey; finish it with brkvolctl (not mounted)\n", index);
        return false;
    }
    uint8_t key[64];
    const int keyed = brkvol_xts_key(v.vmk, v.header, v.header->epoch, key);
    const bool keyedOk = keyed == BRKVOL_OK && brook_xts_init(&v.xts, key) == 1; // 1 = initialised
    brook_crypt_wipe(key, sizeof(key));
    if (!keyedOk) {
        KPrintf("cryptvol: volume %u XTS key setup failed\n", index);
        return false;
    }
    v.units = brkvol_units(v.header);
    v.bounce = static_cast<uint8_t*>(PageAlloc(Unit));
    if (!v.bounce) {
        KPrintf("cryptvol: volume %u bounce allocation failed\n", index);
        return false;
    }
    KMutexInit(&v.lock);
    auto& c = v.crypt;
    c.volume = &v;
    const char prefix[] = "crypt";
    unsigned n = 0;
    for (; prefix[n]; ++n) c.name[n] = prefix[n];
    c.name[n++] = char('0' + index);
    c.name[n] = 0;
    c.device = {reinterpret_cast<const DeviceOps*>(&g_cryptOps), c.name, DeviceType::Block, &c};
    if (!DeviceRegister(&c.device)) {
        KPrintf("cryptvol: volume %u device registration failed\n", index);
        return false;
    }
    for (uint8_t slot = nextDrive ? *nextDrive : 1; slot < 16; ++slot) {
        if (!Ext2DriveAvailable(slot) || !Ext2BindDevice(slot, &c.device)) continue;
        if (nextDrive) *nextDrive = slot + 1;
        if (!VfsMountConfigured("/mnt/crypt", "ext2", slot, v.readOnly ? MountReadOnly : 0)) {
            KPrintf("cryptvol: volume %u unlocked but ext2 mount failed (drive %u)\n", index, slot);
            return false;
        }
        v.pdrv = slot;
        v.mounted = true;
        KPrintf("cryptvol: volume %u mounted at /mnt/crypt (%s, %lu units)\n", index, c.name,
                static_cast<unsigned long>(v.units));
#if defined(BROOK_CRYPTVOL_QEMU_TEST)
        if (auto* proof = v.readOnly ? nullptr : VfsOpen("/mnt/crypt/proof.txt", VFS_O_STREAM)) {
            char text[80]{};
            uint64_t offset = 0;
            const auto bytes = VfsRead(proof, text, sizeof(text) - 1, &offset);
            VfsRelease(proof);
            if (bytes > 0) {
                for (auto& ch : text) if (ch == '\n') ch = ' ';
                KPrintf("cryptvol: proof.txt: %s\n", text);
            }
        }
#endif
        return true;
    }
    KPrintf("cryptvol: no free ext2 drive slot\n");
    return false;
}

#if defined(BROOK_CRYPTVOL_QEMU_TEST)
void FillMemory(brkvol_factors& f) {
    f.argon_alloc = ArgonAlloc;
    f.argon_free = ArgonFree;
    f.argon_max_kib = ArgonMaxKib;
}

// One unlock attempt with the given factors; mounts on success.
int TryUnlock(unsigned index, brkvol_factors& f, const char* via) {
    auto& v = g_volumes[index];
    if (v.unlocked) return BRKVOL_OK;
    FillMemory(f);
    int slot = -1;
    const int r = brkvol_unlock(v.header, &f, v.vmk, &slot);
    if (r != BRKVOL_OK) {
        brook_crypt_wipe(v.vmk, sizeof(v.vmk));
        KPrintf("cryptvol: volume %u unlock via %s failed: %s\n", index, via, brkvol_error_name(r));
        return r;
    }
    v.unlocked = true;
    KPrintf("cryptvol: volume %u unlocked via %s slot=%d factors=0x%x\n", index, via, slot,
            brkvol_slot_factors(v.header, unsigned(slot)));
    Activate(v, index);
    return BRKVOL_OK;
}

bool HasTpmSlotForUs(const Volume& v) {
    for (unsigned i = 0; i < BRKVOL_SLOT_COUNT; ++i) {
        if (!brkvol_slot_active(v.header, i) || !(brkvol_slot_factors(v.header, i) & BRKVOL_F_TPM)) continue;
        if (brook_crypt_equal(brkvol_slot(v.header, i) + 132, g_binding, 16)) return true;
    }
    return false;
}

int TpmUnlock(unsigned index, const uint8_t* pin, size_t pinBytes) {
    auto& v = g_volumes[index];
    if (!g_tpmReady) return BRKVOL_E_TPM;
    if (!HasTpmSlotForUs(v)) {
        KPrintf("cryptvol: volume %u has no TPM slot bound to this TPM (no unseal attempted)\n", index);
        return BRKVOL_E_NOMATCH;
    }
    tpm2::Srk srk;
    const auto opened = g_client.OpenSrk(srk);
    if (!opened.Ok()) {
        LogResult("srk", opened);
        return BRKVOL_E_TPM;
    }
    tpm2::UnsealContext ctx(&g_client, &srk);
    brkvol_factors f{};
    f.tpm_binding = srk.binding;
    f.tpm_unseal = tpm2::BrkvolTpmUnseal;
    f.tpm_ctx = &ctx;
    f.passphrase = pin;
    f.passphrase_len = pinBytes;
    f.exact_factors = pin ? (BRKVOL_F_TPM | BRKVOL_F_PASSPHRASE) : BRKVOL_F_TPM;
    const uint32_t before = g_client.CommandsSent();
    const int r = TryUnlock(index, f, pin ? "tpm+pin" : "tpm");
    if (r != BRKVOL_OK && ctx.attempts) {
        LogResult("unseal", ctx.last);
        if (ctx.last.status == Status::PolicyMismatch)
            KPrintf("cryptvol: PCR policy differs from the sealed policy; TPM2_Unseal not sent\n");
    }
    KPrintf("cryptvol: tpm attempts=%u commands=%u\n", ctx.attempts, g_client.CommandsSent() - before);
    const auto flushed = g_client.FlushContext(srk.handle);
    if (!flushed.Ok()) LogResult("flush srk", flushed);
    return r;
}

// ---- PCR 12 authority (design 5.4) ----

int Hex(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    return -1;
}

// "BRKPCR12 authority v1" | role | update signer public key (32 bytes, zero
// when the image has none). The floor (anti-rollback generation) joins this
// event when the update floor ships; see REVIEW-BRIEF.md.
uint16_t AuthorityEvent(uint8_t (&event)[96]) {
    constexpr char tag[] = "BRKPCR12 authority v1";
    uint16_t n = 0;
    for (unsigned i = 0; tag[i]; ++i) event[n++] = uint8_t(tag[i]);
    event[n++] = 0;
    constexpr char role[] = BROOK_CRYPTVOL_ROLE;
    for (unsigned i = 0; role[i] && i < 16; ++i) event[n++] = uint8_t(role[i]);
    event[n++] = 0;
    uint8_t key[32]{};
    if (auto* file = VfsOpen("/etc/rtx-update-signer", VFS_O_STREAM)) {
        char text[66]{};
        uint64_t offset = 0;
        const auto bytes = VfsRead(file, text, sizeof(text), &offset);
        VfsRelease(file);
        if (bytes >= 64) {
            for (unsigned i = 0; i < 32; ++i) {
                const int hi = Hex(text[2 * i]), lo = Hex(text[2 * i + 1]);
                if (hi < 0 || lo < 0) { brook_crypt_wipe(key, sizeof(key)); break; }
                key[i] = uint8_t(16 * hi + lo);
            }
        }
    }
    for (uint8_t b : key) event[n++] = b;
    return n;
}

void Cap() {
    if (!g_tpmReady || g_capped) return;
    const auto r = g_client.PcrEvent(reinterpret_cast<const uint8_t*>(CapEvent), sizeof(CapEvent) - 1);
    g_capped = r.Ok();
    if (g_capped) KPrintf("cryptvol: PCR 12 capped\n");
    else LogResult("PCR 12 cap", r);
}

// Disposable QEMU kernels only: secrets from initrd files stand in for the
// console prompt so the proof can run unattended.
size_t ReadSecretFile(const char* path, uint8_t* out, size_t capacity) {
    auto* file = VfsOpen(path, VFS_O_STREAM);
    if (!file) return 0;
    uint64_t offset = 0;
    const auto bytes = VfsRead(file, out, capacity, &offset);
    VfsRelease(file);
    if (bytes <= 0) return 0;
    size_t n = size_t(bytes);
    while (n && (out[n - 1] == '\n' || out[n - 1] == '\r')) --n;
    return n;
}

int Enroll(unsigned index, bool withPin, const uint8_t* pin, size_t pinBytes) {
    auto& v = g_volumes[index];
    if (!v.unlocked) return BRKVOL_E_ARG;
    if (!g_tpmReady || !g_snapshotValid) return BRKVOL_E_TPM;
    tpm2::Srk srk;
    auto r = g_client.OpenSrk(srk);
    if (!r.Ok()) {
        LogResult("srk", r);
        return BRKVOL_E_TPM;
    }
    const uint16_t factors = withPin ? (BRKVOL_F_TPM | BRKVOL_F_PASSPHRASE) : BRKVOL_F_TPM;
    uint8_t policy[tpm2::DigestBytes];
    tpm2::PolicyPcrDigest(tpm2::DefaultPcrMask, g_snapshot, policy);
    for (unsigned i = 0; i < BRKVOL_SLOT_COUNT; ++i) {
        const uint8_t* s = brkvol_slot(v.header, i);
        if (brkvol_slot_active(v.header, i) && brkvol_slot_factors(v.header, i) == factors &&
            brook_crypt_equal(s + 132, srk.binding, 16) && brook_crypt_equal(s + 156, policy, sizeof(policy))) {
            KPrintf("cryptvol: volume %u already has this %s slot (%u)\n", index, withPin ? "tpm+pin" : "tpm-only", i);
            g_client.FlushContext(srk.handle);
            return BRKVOL_OK;
        }
    }
    const int free = brkvol_free_slot(v.header);
    auto* e = static_cast<tpm2::Enrolment*>(PageAlloc(sizeof(tpm2::Enrolment)));
    int result = free < 0 ? free : (e ? BRKVOL_OK : BRKVOL_E_RESOURCE);
    if (result == BRKVOL_OK) {
        r = tpm2::EnrollSecret(g_client, srk, tpm2::DefaultPcrMask, g_snapshot, TpmRandom, nullptr, *e);
        if (!r.Ok()) {
            LogResult("seal", r);
            result = BRKVOL_E_TPM;
        }
    }
    g_client.FlushContext(srk.handle);
    if (result == BRKVOL_OK) {
        brkvol_slot_spec spec{};
        spec.factors = factors;
        spec.label = withPin ? "tpm+pin" : "tpm-only";
        tpm2::FillSlotSpec(srk, *e, spec);
        if (withPin) {
            spec.passphrase = pin;
            spec.passphrase_len = pinBytes;
            spec.argon_m_kib = 256 * 1024;
            spec.argon_t = 3;
            spec.argon_p = 1;
        }
        RngState rng;
        brkvol_factors mem{};
        FillMemory(mem);
        result = brkvol_build_slot(v.header, unsigned(free), v.vmk, &spec, KernelRng, &rng, &mem);
        if (result == BRKVOL_OK && rng.failed) result = BRKVOL_E_RESOURCE;
        if (result == BRKVOL_OK) result = CommitHeader(v);
        if (result == BRKVOL_OK)
            KPrintf("cryptvol: volume %u enrolled %s slot %d (PCR mask 0x%x, seqno %lu)\n", index,
                    withPin ? "tpm+pin" : "tpm-only", free, tpm2::DefaultPcrMask,
                    static_cast<unsigned long>(v.header->seqno));
    }
    PageFree(e, sizeof(tpm2::Enrolment));
    return result;
}

#endif

bool StrEq(const char* a, const char* b) {
    while (*a && *a == *b) { ++a; ++b; }
    return *a == *b;
}

void Status() {
#if defined(BROOK_CRYPTVOL_QEMU_TEST)
    KPrintf("cryptvol: %u volume(s); tpm=%s capped=%s snapshot=%s\n", g_volumeCount, g_tpmReady ? "ready" : "off",
            g_capped ? "yes" : "no", g_snapshotValid ? "yes" : "no");
#else
    KPrintf("cryptvol: %u volume(s); key-source=loader\n", g_volumeCount);
#endif
    for (unsigned n = 0; n < g_volumeCount; ++n) {
        const auto& v = g_volumes[n];
        KPrintf("cryptvol: volume %u on %s seqno=%lu epoch=%u %s%s\n", n, v.partition->name,
                static_cast<unsigned long>(v.header->seqno), v.header->epoch, v.unlocked ? "unlocked" : "locked",
                v.mounted ? " mounted" : "");
        for (unsigned i = 0; i < BRKVOL_SLOT_COUNT; ++i) {
            if (!brkvol_slot_active(v.header, i)) continue;
            const uint16_t factors = brkvol_slot_factors(v.header, i);
            KPrintf("cryptvol:   slot %u factors=0x%x\n", i, factors);
        }
    }
}

} // namespace

bool CryptVolClaimPartition(Device* partition) {
    ReadFlags();
    if (!partition || (!g_volumeFlag && !KernelBootVolumeKey().Managed())) return false;
    char magic[8]{};
    if (partition->ops->read(partition, 0, magic, sizeof(magic)) != int(sizeof(magic))) return false;
    if (!brook_crypt_equal(magic, BRKVOL_MAGIC, 8)) return false;
    if (!g_volumeFlag || g_volumeCount >= MaxVolumes) return true;
    auto& v = g_volumes[g_volumeCount];
    v.header = static_cast<brkvol_header*>(PageAlloc(sizeof(brkvol_header)));
    if (!v.header || !ReadHeader(partition, v.header, v.which)) {
        KPrintf("cryptvol: %s has BRKVOL1 magic but no valid header copy\n", partition->name);
        PageFree(v.header, sizeof(brkvol_header));
        v.header = nullptr;
        return true; // never probe it as a plain filesystem
    }
    v.partition = partition;
    KPrintf("cryptvol: claimed %s as volume %u (seqno %lu, epoch %u, %lu data bytes)\n", partition->name,
            g_volumeCount, static_cast<unsigned long>(v.header->seqno), v.header->epoch,
            static_cast<unsigned long>(v.header->data_bytes));
    ++g_volumeCount;
    return true;
}

static void MountBootVolumeKey(unsigned index, const BootVolumeKeyIdentity& identity, uint8_t* nextDrive) {
    auto& inbox = KernelBootVolumeKey();
    auto& v = g_volumes[index];
    const auto bytes = identity.sectors * 512;
    if ((v.header->flags & BRKVOL_FLAG_REENCRYPT) || v.header->data_offset > bytes ||
        v.header->data_bytes > bytes - v.header->data_offset || !inbox.Take(identity, v.vmk) ||
        !brkvol_mac_ok(v.header, v.vmk)) {
        inbox.Discard();
        brook_crypt_wipe(v.vmk, sizeof v.vmk);
        KPrintf("cryptvol: boot volume header rejected\n");
        return;
    }

    // This admission has no system-disk write window. Both the device and the
    // mount stay read-only until the guarded storage integration owns writes.
    v.readOnly = true;
    v.unlocked = true;
    const bool mounted = Activate(v, index, nextDrive);
    brook_crypt_wipe(v.vmk, sizeof v.vmk);
    if (!mounted) {
        v.unlocked = false;
        if (DeviceIsRegistered(&v.crypt.device)) DeviceUnregister(&v.crypt.device);
        PageFree(v.bounce, Unit);
        v.bounce = nullptr;
        brook_crypt_wipe(&v.xts, sizeof v.xts);
    }
}

void CryptVolMountUsbBacking(Device* view, const BootVolumeKeyIdentity& scope, uint8_t* nextDrive) {
    ReadFlags();
    auto& inbox = KernelBootVolumeKey();
    if (!g_volumeFlag || !view || !nextDrive || !inbox.MatchesPartition(scope) ||
        view->ops->ioctl(view, DEVICE_IOCTL_READ_ONLY, nullptr) != 1) return;
    const unsigned index = g_volumeCount;
    if (!CryptVolClaimPartition(view) || g_volumeCount == index) {
        KPrintf("cryptvol: admitted USB extent does not contain a readable BRKVOL header\n");
        return;
    }
    auto identity = scope;
    __builtin_memcpy(identity.volumeUuid, g_volumes[index].header->uuid, sizeof identity.volumeUuid);
    MountBootVolumeKey(index, identity, nextDrive);
}

void CryptVolFinishBoot() {
    auto& inbox = KernelBootVolumeKey();
    if (!inbox.Pending()) return;
    ReadFlags();
    if (!g_volumeFlag) {
        inbox.Discard();
        return;
    }

    unsigned match = MaxVolumes;
    BootVolumeKeyIdentity identity{};
    for (unsigned i = 0; i < g_volumeCount; ++i) {
        const auto& v = g_volumes[i];
        BootVolumeKeyIdentity candidate{};
        if (!v.header || !PartitionVerifiedVolumeIdentity(v.partition, candidate)) continue;
        __builtin_memcpy(candidate.volumeUuid, v.header->uuid, sizeof candidate.volumeUuid);
        if (!inbox.Matches(candidate)) continue;
        if (match != MaxVolumes) {
            inbox.Discard();
            KPrintf("cryptvol: boot volume identity is ambiguous\n");
            return;
        }
        match = i;
        identity = candidate;
    }
    if (match == MaxVolumes) {
        inbox.Discard();
        KPrintf("cryptvol: no verified partition for the boot key\n");
        return;
    }

    MountBootVolumeKey(match, identity, nullptr);
}

#if defined(BROOK_CRYPTVOL_QEMU_TEST)
void CryptVolBootDisposableTest() {
    if (KernelBootVolumeKey().Managed()) return;
    ReadFlags();
    if (g_sealFlag && TpmDiscoveredTransport() != TpmTransport::None) {
        TpmSealArm();
        uint8_t event[96];
        const auto measured = g_client.PcrEvent(event, AuthorityEvent(event));
        brook_crypt_wipe(event, sizeof(event));
        if (!measured.Ok()) {
            LogResult("PCR 12 authority", measured);
        } else {
            const auto read = g_client.PcrRead(tpm2::DefaultPcrMask, g_snapshot);
            g_snapshotValid = read.Ok();
            if (!read.Ok()) LogResult("PCR read", read);
            tpm2::Srk srk;
            const auto opened = g_client.OpenSrk(srk);
            if (opened.Ok()) {
                for (unsigned i = 0; i < 16; ++i) g_binding[i] = srk.binding[i];
                g_client.FlushContext(srk.handle);
                g_tpmReady = true;
                KPrintf("cryptvol: tpm binding %02x%02x%02x%02x pcr12 %02x%02x%02x%02x\n", g_binding[0],
                        g_binding[1], g_binding[2], g_binding[3], g_snapshot[2][0], g_snapshot[2][1],
                        g_snapshot[2][2], g_snapshot[2][3]);
            } else {
                LogResult("srk", opened);
            }
        }
    }
    if (g_volumeFlag) {
        for (unsigned n = 0; n < g_volumeCount; ++n) {
            if (!g_volumes[n].header) continue;
            // A test PIN file means "prove TPM+PIN": try it before TPM-only.
            uint8_t secret[128];
            if (g_tpmReady) {
                if (const size_t pin = ReadSecretFile("/etc/cryptvol-test-pin", secret, sizeof(secret)))
                    TpmUnlock(n, secret, pin);
            }
            if (g_tpmReady && !g_volumes[n].unlocked) TpmUnlock(n, nullptr, 0); // TPM-only: the dev default
            if (!g_volumes[n].unlocked) {
                if (const size_t pass = ReadSecretFile("/etc/cryptvol-test-passphrase", secret, sizeof(secret))) {
                    brkvol_factors f{};
                    f.passphrase = secret;
                    f.passphrase_len = pass;
                    TryUnlock(n, f, "passphrase");
                }
            }
            brook_crypt_wipe(secret, sizeof(secret));
            if (!g_volumes[n].unlocked)
                KPrintf("cryptvol: volume %u stays locked (unlock with the passphrase or recovery key)\n", n);
        }
    }
    // Nothing later in this boot can satisfy a PCR 12 policy again.
    Cap();
}

#endif

int CryptVolCommand(int argc, const char* const* argv) {
    if (argc < 2 || StrEq(argv[1], "status")) {
        Status();
        return 0;
    }
#if defined(BROOK_CRYPTVOL_QEMU_TEST)
    if (KernelBootVolumeKey().Managed()) return -1;
    const unsigned index = 0;
    if (index >= g_volumeCount || !g_volumes[index].header) {
        KPrintf("cryptvol: no volume\n");
        return -1;
    }
    if (StrEq(argv[1], "enroll")) {
        // Ian, 11 Dec: TPM-only is the default enrolment on dev/test machines.
        const bool withPin = argc >= 3 && StrEq(argv[2], "tpm-pin");
        if (argc >= 3 && !withPin && !StrEq(argv[2], "tpm-only")) return -1;
        uint8_t pin[128];
        size_t pinBytes = 0;
        if (withPin) {
            pinBytes = argc >= 4 ? ReadSecretFile(argv[3], pin, sizeof(pin)) : 0;
            if (!pinBytes) {
                KPrintf("cryptvol: PIN prompt not implemented yet (QEMU test kernels: enroll tpm-pin FILE)\n");
                return -1;
            }
        }
        const int r = Enroll(index, withPin, pin, pinBytes);
        brook_crypt_wipe(pin, sizeof(pin));
        if (r) KPrintf("cryptvol: enroll failed: %s\n", brkvol_error_name(r));
        return r ? -1 : 0;
    }
    if (StrEq(argv[1], "unlock") && argc >= 3) {
        // Passphrase / recovery after boot. The interactive prompt is a later
        // step; QEMU test kernels read the secret from a file.
        if (argc >= 4) {
            uint8_t text[128], recovery[32];
            const size_t n = ReadSecretFile(argv[3], text, sizeof(text));
            brkvol_factors f{};
            int r = BRKVOL_E_ARG;
            if (n && StrEq(argv[2], "passphrase")) {
                f.passphrase = text;
                f.passphrase_len = n;
                r = TryUnlock(index, f, "passphrase");
            } else if (n && StrEq(argv[2], "recovery")) {
                r = brkvol_recovery_decode(reinterpret_cast<const char*>(text), n, recovery);
                if (r == BRKVOL_OK) {
                    f.recovery = recovery;
                    r = TryUnlock(index, f, "recovery");
                }
            }
            brook_crypt_wipe(text, sizeof(text));
            brook_crypt_wipe(recovery, sizeof(recovery));
            return r ? -1 : 0;
        }
        KPrintf("cryptvol: passphrase prompt not implemented yet\n");
        return -1;
    }
    if (StrEq(argv[1], "cap")) {
        Cap();
        return 0;
    }
#else
    KPrintf("cryptvol: unlock and enrolment are handled by the boot loader\n");
#endif
    return -1;
}

void CryptVolWipeKeys() {
    KernelBootVolumeKey().Discard();
    for (unsigned n = 0; n < g_volumeCount; ++n) {
        auto& v = g_volumes[n];
        brook_crypt_wipe(v.vmk, sizeof(v.vmk));
        // The XTS schedule stays: mounted ext2 may still flush. Power-off follows.
    }
}

} // namespace brook
#endif
