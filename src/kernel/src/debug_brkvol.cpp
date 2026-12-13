// BRKVOL owner commands (12 Dec): read-only receipt, receipt-bound admission
// and format of one encrypted-volume target on the USB system disk.
//
//   bridge hardware brkvol receipt
//   bridge hardware brkvol admit  <entry> <unique-guid> <first-lba> <sectors>
//   bridge hardware brkvol format <entry> <unique-guid> <first-lba> <sectors> <volume-uuid|random> [overwrite]
//
// GUIDs use the canonical text form (as lsblk/PowerShell print them). The
// target must be the exact GPT entry: same entry number, unique GUID, first
// LBA, sector count and the Microsoft Basic Data type, outside the boot and
// system extents. No GPT, ESP, P2 or TPM write is reachable from here; all
// target writes carry the target view's lease (UsbSystemAdmitBrkvolTarget).
// Compiled only with BROOK_VOLUME_ENCRYPTION; the bridge path also requires
// an authenticated operator and the volume-encryption boot flag.
#include "debug_brkvol.h"

#if defined(BROOK_VOLUME_ENCRYPTION) && !defined(BROOK_HOST_TEST)
#include "bridge_reply.h"
#include "cryptvol.h"
#include "kprintf.h"
#include "net.h"
#include "serial.h"
#include "string.h"
#include "usb_encrypted_backing.h"
#include "usb_system.h"
#include "vfs.h"
#if defined(BROOK_BRKVOL_QEMU_SCRIPT)
#include "tpm.h"
#include "boot_stick.h"
#endif
extern "C" {
#include "../../shared/crypt/brkvol.h"
#include "../../shared/crypt/crypt_prims.h"
}

namespace brook {
namespace {

bool Prefixed(const char* text, const char* prefix, const char*& rest)
{
    const char* p = text;
    while (*prefix) if (*p++ != *prefix++) return false;
    rest = p;
    return true;
}

int HexDigit(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

// Canonical GUID text -> GPT on-disk bytes (first three fields little-endian).
bool ParseGuid(const char*& p, uint8_t (&out)[16])
{
    static constexpr int8_t order[16] = {3, 2, 1, 0, 5, 4, 7, 6, 8, 9, 10, 11, 12, 13, 14, 15};
    uint8_t raw[16];
    unsigned n = 0;
    for (unsigned i = 0; i < 36; ++i) {
        const char c = p[i];
        if (i == 8 || i == 13 || i == 18 || i == 23) {
            if (c != '-') return false;
            continue;
        }
        const int hi = HexDigit(c), lo = HexDigit(p[i + 1]);
        if (hi < 0 || lo < 0) return false;
        raw[n++] = uint8_t(hi * 16 + lo);
        ++i;
    }
    for (unsigned i = 0; i < 16; ++i) out[i] = raw[order[i]];
    p += 36;
    return true;
}

template<class R> void Guid(R& r, const uint8_t* b)
{
    static constexpr int8_t order[16] = {3, 2, 1, 0, 5, 4, 7, 6, 8, 9, 10, 11, 12, 13, 14, 15};
    const char* hex = "0123456789abcdef";
    r.append('"');
    for (unsigned i = 0; i < 16; ++i) {
        if (i == 4 || i == 6 || i == 8 || i == 10) r.append('-');
        const uint8_t v = b[order[i]];
        r.append(hex[v >> 4]);
        r.append(hex[v & 15]);
    }
    r.append('"');
}

template<class R> void Signed(R& r, const char* name, int value)
{
    r.text("\""); r.text(name); r.text("\":");
    if (value < 0) r.append('-');
    r.number(uint64_t(value < 0 ? -int64_t(value) : value));
}

bool ParseDecimal(const char*& p, uint64_t& value)
{
    if (*p < '0' || *p > '9') return false;
    value = 0;
    while (*p >= '0' && *p <= '9') {
        const uint64_t digit = uint64_t(*p++ - '0');
        if (value > (~uint64_t{0} - digit) / 10) return false;
        value = value * 10 + digit;
    }
    return true;
}

bool Space(const char*& p)
{
    if (*p != ' ') return false;
    while (*p == ' ') ++p;
    return true;
}

// "<entry> <guid> <first> <sectors>" -> receipt-bound target (Basic Data only).
bool ParseTarget(const char*& p, UsbEncryptedTarget& t)
{
    uint64_t entry = 0;
    t = {};
    if (!ParseDecimal(p, entry) || entry < 3 || entry > 128 || !Space(p) || !ParseGuid(p, t.partitionGuid) ||
        !Space(p) || !ParseDecimal(p, t.firstLba) || !Space(p) || !ParseDecimal(p, t.sectors))
        return false;
    t.partitionNumber = uint32_t(entry);
    t.requireBasicData = true;
    return true;
}

template<void (*Send)(const char*)> void Receipt()
{
    UsbBrkvolReceipt receipt{};
    UsbSystemBrkvolReceipt(receipt);
    BridgeReplyBuffer<Send> r;
    r.text("{\"brkvol_receipt_api\":1,\"stage\":"); r.quoted(receipt.stage);
    r.text(",\"error\":"); r.text(receipt.error < 0 ? "-" : ""); r.number(uint64_t(receipt.error < 0 ? -receipt.error : receipt.error));
    r.text(",\"vendor\":"); r.quoted(receipt.identity.vendor);
    r.text(",\"product\":"); r.quoted(receipt.identity.product);
    r.text(",\"serial\":"); r.quoted(receipt.identity.serial);
    r.text(",\"identity_error\":"); r.text(receipt.identityError < 0 ? "-" : "");
    r.number(uint64_t(receipt.identityError < 0 ? -receipt.identityError : receipt.identityError));
    r.text(","); r.field("logical_block_size", receipt.blockSize);
    r.text(","); r.field("sectors", receipt.sectors);
    r.text(",\"disk_guid\":"); Guid(r, receipt.diskGuid);
    r.text(",\"gpt_both_copies_valid\":"); r.text(receipt.bothCopiesValid ? "true" : "false");
    r.text(",\"target_admitted\":"); r.text(receipt.targetAdmitted ? "true" : "false");
    r.text(","); r.field("target_first_lba", receipt.targetFirst);
    r.text(","); r.field("target_sectors", receipt.targetSectors);
    r.text(",\"entries\":[");
    for (uint32_t i = 0; i < receipt.entryCount; ++i) {
        const auto& e = receipt.entries[i];
        if (i) r.text(",");
        r.text("{"); r.field("entry", e.number);
        r.text(",\"type\":"); Guid(r, e.type);
        r.text(",\"unique_guid\":"); Guid(r, e.guid);
        r.text(","); r.field("first_lba", e.first);
        r.text(","); r.field("last_lba", e.last);
        r.text(","); r.field("sectors", e.last - e.first + 1);
        r.text(","); r.field("byte_offset", e.first * 512);
        r.text(",\"name\":"); r.quoted(e.name);
        r.text(",\"basic_data\":"); r.text(e.basicData ? "true" : "false");
        r.text(",\"brook_system\":"); r.text(e.system ? "true" : "false");
        r.text(",\"brook_boot\":"); r.text(e.boot ? "true" : "false");
        r.text(",\"first_4k\":"); r.quoted(e.signature);
        r.text("}");
    }
    r.text("]}\n");
    r.send();
}

template<void (*Send)(const char*)> void Admission(const char* rest, bool format)
{
    BridgeReplyBuffer<Send> r;
    UsbEncryptedTarget target{};
    const char* p = rest;
    uint8_t uuid[16]{};
    bool chosen = false, overwrite = false;
    bool ok = ParseTarget(p, target);
    if (ok && format) {
        ok = Space(p);
        if (ok && !strncmp(p, "random", 6)) { p += 6; }
        else if (ok) { ok = ParseGuid(p, uuid); chosen = ok; }
        if (ok && *p == ' ') {
            const char* q = p;
            Space(q);
            ok = !strcmp(q, "overwrite");
            overwrite = ok;
            p = q + (ok ? 9 : 0);
        }
    }
    if (!ok || *p) {
        Send("{\"brkvol_error\":\"usage: <entry> <unique-guid> <first-lba> <sectors>"
             " [format: <volume-uuid|random> [overwrite]]\"}\n");
        return;
    }
    if (!CryptVolEnabled()) {
        Send("{\"brkvol_error\":\"volume-encryption flag is off on this boot\"}\n");
        return;
    }
    // Never open a recognised filesystem (e.g. the owner's NTFS P3) for
    // writing: the first 4 KiB must be zero, unrecognised or BRKVOL1.
    static UsbBrkvolReceipt receipt;
    receipt = {};
    UsbSystemBrkvolReceipt(receipt);
    const char* signature = nullptr;
    for (uint32_t i = 0; i < receipt.entryCount; ++i)
        if (receipt.entries[i].number == target.partitionNumber) signature = receipt.entries[i].signature;
    if (!signature || (strcmp(signature, "zero") && strcmp(signature, "other") && strcmp(signature, "brkvol1"))) {
        r.text("{\"brkvol_admit_api\":1,\"stage\":\"existing-filesystem\",\"first_4k\":");
        r.quoted(signature ? signature : "unreadable");
        r.text(",\"admitted\":false}\n");
        r.send();
        return;
    }
    const auto admitted = UsbSystemAdmitBrkvolTarget(target);
    r.text("{\"brkvol_admit_api\":1,\"stage\":"); r.quoted(admitted.stage);
    r.text(",\"check\":"); r.quoted(UsbEncryptedTargetCheckName(admitted.check));
    r.text(",\"admitted\":"); r.text(admitted.view ? "true" : "false");
    if (!admitted.view || !format) {
        r.text("}\n");
        r.send();
        return;
    }
    auto result = CryptVolFormat(admitted.view, chosen ? uuid : nullptr, overwrite);
    r.text(",\"format_stage\":"); r.quoted(result.stage);
    r.text(",\"format_error\":"); r.text(result.error < 0 ? "-" : "");
    r.number(uint64_t(result.error < 0 ? -result.error : result.error));
    if (!result.error) {
        r.text(",\"volume_uuid\":"); Guid(r, result.uuid);
        r.text(","); r.field("data_offset", result.dataOffset);
        r.text(","); r.field("data_bytes", result.dataBytes);
        r.text(","); r.field("ext2_blocks", result.ext2Blocks);
        r.text(","); r.field("ext2_groups", result.ext2Groups);
        r.text(",\"mounted\":"); r.text(result.mounted ? "true" : "false");
        // Shown once, only on this authenticated reply; never logged.
        r.text(",\"recovery_key\":"); r.quoted(result.recovery);
        // The same key on three lines of about equal group counts (display).
        r.text(",\"recovery_key_lines\":[");
        for (unsigned line = 0; line < 3; ++line) {
            char text[BRKVOL_RECOVERY_LINE];
            brkvol_recovery_line(result.recovery, sizeof result.recovery, line, text);
            if (line) r.text(",");
            r.quoted(text);
            brook_crypt_wipe(text, sizeof text);
        }
        r.text("]");
    }
    r.text("}\n");
    r.send();
    brook_crypt_wipe(result.recovery, sizeof result.recovery);
    brook_crypt_wipe(r.data, sizeof r.data);
}

template<void (*Send)(const char*)> bool Dispatch(const char* command)
{
    const char* rest = nullptr;
    if (!strcmp(command, "receipt")) { Receipt<Send>(); return true; }
    if (Prefixed(command, "admit ", rest)) { Admission<Send>(rest, false); return true; }
    if (Prefixed(command, "format ", rest)) { Admission<Send>(rest, true); return true; }
    return false;
}

#if defined(BROOK_BRKVOL_QEMU_SCRIPT)
// Long replies arrive in several chunks; prefix only the start of a line.
bool g_scriptLineStart = true;
void SerialSend(const char* text)
{
    if (!*text) return;
    if (g_scriptLineStart) SerialPuts("BRKVOL_SCRIPT ");
    SerialPuts(text);
    g_scriptLineStart = text[strlen(text) - 1] == '\n';
}
#endif

} // namespace

bool DebugBrkvolCommand(const char* command)
{
    const char* rest = nullptr;
    if (!Prefixed(command, "bridge hardware brkvol ", rest)) return false;
    if (!DebugChannelReplyAuthenticated()) {
        DebugChannelSend("{\"brkvol_error\":\"Authenticated operator required\"}\n");
        return true;
    }
    if (!Dispatch<DebugChannelSend>(rest))
        DebugChannelSend("{\"brkvol_error\":\"unknown brkvol command\"}\n");
    return true;
}

#if defined(BROOK_BRKVOL_QEMU_SCRIPT)
// Disposable QEMU proof kernels only: run the same commands from a script on
// the system store, plus a few VFS steps the proof needs, reporting on serial.
void BrkvolRunQemuScript()
{
    auto* file = VfsOpen("/etc/brkvol-script", VFS_O_STREAM);
    if (!file) file = VfsOpen("/nix/var/brkvol-script", VFS_O_STREAM);
    if (!file) return;
    static char text[2048];
    uint64_t offset = 0;
    const int bytes = VfsRead(file, text, sizeof text - 1, &offset);
    VfsRelease(file);
    if (bytes <= 0) return;
    text[bytes] = 0;
    static uint8_t block[65536];
    char* line = text;
    while (*line) {
        char* end = line;
        while (*end && *end != '\n') ++end;
        const bool last = !*end;
        *end = 0;
        const char* rest = nullptr;
        if (!*line || *line == '#') {
        } else if (Prefixed(line, "brkvol ", rest) && Dispatch<SerialSend>(rest)) {
        } else if (Prefixed(line, "write ", rest)) {
            // write <path> <MiB> <seed>: deterministic pattern, report sha-ish sum
            char path[128]{};
            unsigned n = 0;
            while (*rest && *rest != ' ' && n < sizeof path - 1) path[n++] = *rest++;
            uint64_t mib = 0, seed = 0;
            const char* q = rest;
            bool ok = Space(q) && ParseDecimal(q, mib) && Space(q) && ParseDecimal(q, seed);
            uint64_t sum = 0, at = 0;
            int error = 0;
            if (ok) {
                auto* out = VfsOpenMode(path, VFS_O_WRITE | VFS_O_CREATE | VFS_O_TRUNC, 0644);
                if (!out) error = -2;
                for (uint64_t chunk = 0; out && !error && chunk < mib * 16; ++chunk) {
                    for (unsigned i = 0; i < sizeof block; i += 8) {
                        uint64_t x = (seed + 1) * 0x9e3779b97f4a7c15ull + chunk * 8192 + i / 8;
                        x ^= x >> 31; x *= 0xbf58476d1ce4e5b9ull; x ^= x >> 29;
                        for (unsigned b = 0; b < 8; ++b) block[i + b] = uint8_t(x >> (8 * b));
                        sum += x;
                    }
                    if (VfsWrite(out, block, sizeof block, &at) != int(sizeof block)) error = -5;
                }
                if (out) {
                    if (!error) error = VfsSync(out);
                    VfsRelease(out);
                }
            }
            BridgeReplyBuffer<SerialSend> r;
            r.text("{\"write\":"); r.quoted(path); r.text(","); r.field("mib", mib);
            r.text(",\"sum\":\""); r.number(sum, true); r.text("\","); Signed(r, "error", ok ? error : -22);
            r.text("}\n"); r.send();
        } else if (Prefixed(line, "read ", rest)) {
            auto* in = VfsOpen(rest, VFS_O_STREAM);
            uint64_t sum = 0, at = 0, total = 0;
            int got = 0;
            while (in && (got = VfsRead(in, block, sizeof block, &at)) > 0) {
                for (int i = 0; i + 8 <= got; i += 8) {
                    uint64_t x = 0;
                    for (unsigned b = 0; b < 8; ++b) x |= uint64_t(block[i + b]) << (8 * b);
                    sum += x;
                }
                total += uint64_t(got);
            }
            if (in) VfsRelease(in);
            BridgeReplyBuffer<SerialSend> r;
            r.text("{\"read\":"); r.quoted(rest); r.text(","); r.field("bytes", total);
            r.text(",\"sum\":\""); r.number(sum, true); r.text("\","); Signed(r, "error", in ? (got < 0 ? got : 0) : -2);
            r.text("}\n"); r.send();
        } else if (Prefixed(line, "delete ", rest)) {
            const int error = VfsUnlink(rest);
            const int synced = VfsSync(nullptr);
            BridgeReplyBuffer<SerialSend> r;
            r.text("{\"delete\":"); r.quoted(rest); r.text(","); Signed(r, "error", error);
            r.text(","); Signed(r, "sync", synced); r.text("}\n"); r.send();
        } else if (!strcmp(line, "tpm")) {
            const auto info = TpmReadInfo();
            BridgeReplyBuffer<SerialSend> r;
            r.text("{\"tpm\":"); r.quoted(TpmResultName(info.result));
            auto property = [&](const char* name, TpmProperty value) {
                r.text(",\""); r.text(name); r.text("\":");
                if (value.valid) r.number(value.value); else r.text("null");
            };
            property("permanent", info.permanent);
            property("lockout_counter", info.lockoutCounter);
            property("max_auth_fail", info.maxAuthFail);
            r.text("}\n"); r.send();
        } else if (!strcmp(line, "unmount")) {
            BridgeReplyBuffer<SerialSend> r;
            const int synced = VfsSync(nullptr);
            const bool unmounted = VfsUnmount("/mnt/crypt");
            r.text("{"); Signed(r, "sync", synced);
            r.text(",\"unmounted\":"); r.text(unmounted ? "true" : "false"); r.text("}\n"); r.send();
        } else if (Prefixed(line, "preseal ", rest)) {
            // preseal <candidate sha256 hex> [promote]: the promotion path
            // after its signature check (reseal option C proof).
            uint8_t candidate[32];
            bool ok = true;
            for (unsigned i = 0; i < 32 && ok; ++i) {
                const int hi = HexDigit(rest[2 * i]), lo = hi < 0 ? -1 : HexDigit(rest[2 * i + 1]);
                ok = hi >= 0 && lo >= 0;
                if (ok) candidate[i] = uint8_t(hi * 16 + lo);
            }
            const bool promote = ok && !strcmp(rest + 64, " promote");
            ok = ok && (promote || !rest[64]);
            int preseal = -22;
            const int promoted = ok ? BootStickQemuPresealPromote(candidate, promote, preseal) : -22;
            BridgeReplyBuffer<SerialSend> r;
            r.text("{"); Signed(r, "preseal", preseal); r.text(","); Signed(r, "promote", promote ? promoted : 1);
            r.text(",\"status\":"); r.quoted(CryptVolPresealStatus()); r.text("}\n"); r.send();
        } else if (!strcmp(line, "cryptvol")) {
            // The /proc/brook_cryptvol TPM lines (context, pre-seal, prune, slots).
            static char stats[2048];
            CryptVolStatsText(stats, sizeof stats);
            for (char* at = stats; *at;) {
                char* stop = at;
                while (*stop && *stop != '\n') ++stop;
                const bool more = *stop != 0;
                *stop = 0;
                if (at[0] == 't' && at[1] == 'p' && at[2] == 'm' && at[3] == ' ') {
                    BridgeReplyBuffer<SerialSend> r;
                    r.text("{\"cryptvol\":"); r.quoted(at); r.text("}\n"); r.send();
                }
                if (!more) break;
                at = stop + 1;
            }
        } else if (!strcmp(line, "sync")) {
            BridgeReplyBuffer<SerialSend> r;
            r.text("{"); Signed(r, "sync", VfsSync(nullptr)); r.text("}\n"); r.send();
        } else {
            SerialSend("{\"error\":\"unknown script line\"}\n");
        }
        if (last) break;
        line = end + 1;
    }
    SerialSend("{\"script\":\"done\"}\n");
}
#endif

} // namespace brook
#endif
