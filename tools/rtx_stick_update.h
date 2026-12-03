/* Boot-stick self-update core (RAM-only smoke stick). Header-only C shared by
 * the guest helper (tools/hardware_rtx_update.c) and host tests.
 *
 * Signed binary manifest ("BRKRTXM1"):
 *   header 128 B: magic[8] version u32(=1) count u32(=RTX_FILE_COUNT)
 *                 payload_id[48] fat_label[16] commit[48]   (NUL padded)
 *   entries count x 80 B: name[40] bytes u64 sha256[32], in RTX_NAMES order
 * Signature: Ed25519 over RTX_SIGN_DOMAIN || manifest (key held host-side).
 *
 * Install order under ROOT (the armed boot-stick mount):
 *   1. every changed file -> "<name>.new", fsync, re-read and hash
 *   2. running set is root: rebuild PREV/ as a verified copy of it, with
 *      PREV/SET.BIN removed first and written last (running set PREV: keep it)
 *   3. TRIAL.BIN created (one unconfirmed boot of the new set)
 *   4. rename *.new over the root payload, SET.BIN after the kernel/initrd
 * The default EFI loader is preserved. A separately signed loader command
 * stages a content-addressed, firmware-selectable candidate alongside it.
 * A failure in 1-2 leaves the root set untouched (the *.new files are
 * removed). A failure in 4 leaves TRIAL.BIN with a root set that no longer
 * verifies against SET.BIN, so the loader boots PREV/ (the running set).
 */
#pragma once
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include "../src/shared/update/payload.h"
#include "../src/shared/update/executable.h"
#include "../src/shared/update/boot_compression_magic.h"
#include "../src/shared/update/stick_slots.h"

#define RTX_MANIFEST_HEADER 128u
#define RTX_MANIFEST_ENTRY 80u
#define RTX_FILE_COUNT 7u
#define RTX_MANIFEST_BYTES (RTX_MANIFEST_HEADER + RTX_FILE_COUNT * RTX_MANIFEST_ENTRY)
#define RTX_SIGN_DOMAIN "BROOK-RTX-STICK-MANIFEST-V1"
#define RTX_SIGN_DOMAIN_BYTES 28u /* including the terminating NUL */
#define RTX_LOADER_SIGN_DOMAIN "BROOK-RTX-LOADER-MANIFEST-V1"
#define RTX_LOADER_MAX (4u * 1024u * 1024u)
#define RTX_LOADER_PATH_BYTES 80u
#define RTX_TOTAL_MAX (192u * 1024u * 1024u)

enum { RTX_LOADER = 0, RTX_KERNEL, RTX_INITRD, RTX_CFG, RTX_README, RTX_MANIFEST_JSON, RTX_SET };
static const char* const RTX_NAMES[RTX_FILE_COUNT] = {
    "EFI/BOOT/BOOTX64.EFI", "KERNEL/BROOK.ELF", "INITRD.IMG", "BROOK.CFG", "README.TXT", "manifest.json", "SET.BIN"};
/* PREV/ copy of each root file (the loader reads PREV/BROOK.ELF, PREV/INITRD.IMG, PREV/SET.BIN). */
static const char* const RTX_PREV_NAMES[RTX_FILE_COUNT] = {
    "PREV/BOOTX64.EFI", "PREV/BROOK.ELF", "PREV/INITRD.IMG", "PREV/BROOK.CFG", "PREV/README.TXT",
    "PREV/manifest.json", "PREV/SET.BIN"};
/* Root swap order: SET.BIN after the pair it describes. */
static const unsigned RTX_SWAP_ORDER[RTX_FILE_COUNT - 1] = {
    RTX_KERNEL, RTX_INITRD, RTX_SET, RTX_README, RTX_MANIFEST_JSON, RTX_CFG};

typedef struct {
    char payload_id[49], label[17], commit[49];
    uint64_t bytes[RTX_FILE_COUNT];
    uint8_t sha[RTX_FILE_COUNT][32];
} RtxManifest;

typedef enum {
    RTX_OK = 0, RTX_E_MANIFEST = 40, RTX_E_SIGNATURE, RTX_E_LABEL, RTX_E_HASH, RTX_E_CONTENT,
    RTX_E_STAGE, RTX_E_PREV, RTX_E_TRIAL, RTX_E_SWAP, RTX_E_VERIFY, RTX_E_RUNNING, RTX_E_JOURNAL, RTX_E_SPACE
} RtxError;

typedef struct {
    unsigned written;            /* files staged and swapped */
    unsigned unchanged;          /* files already identical */
    int loader_updated;
    int prev_rebuilt;            /* 0: PREV kept (running set was PREV) */
    int modified;
    uint64_t catalog_id;
    char failed_step[48];
    char prev_payload_id[49];
} RtxReceipt;

static inline int RtxText(const uint8_t* p, unsigned n, char* out, int allowEmpty) {
    unsigned len = 0;
    while (len < n && p[len]) {
        const uint8_t c = p[len];
        if (c < 0x21 || c > 0x7e) return 0;
        ++len;
    }
    if (len == n || (!len && !allowEmpty)) return 0;
    for (unsigned i = len; i < n; ++i) if (p[i]) return 0;
    memcpy(out, p, len); out[len] = 0;
    return 1;
}

static inline int RtxManifestParse(const uint8_t* m, size_t n, RtxManifest* out) {
    memset(out, 0, sizeof(*out));
    if (n != RTX_MANIFEST_BYTES || memcmp(m, "BRKRTXM1", 8) || BrookUpdateGet32(m + 8) != 1 ||
        BrookUpdateGet32(m + 12) != RTX_FILE_COUNT) return RTX_E_MANIFEST;
    if (!RtxText(m + 16, 48, out->payload_id, 0) || !RtxText(m + 64, 16, out->label, 0) ||
        !RtxText(m + 80, 48, out->commit, 1)) return RTX_E_MANIFEST;
    uint64_t total = 0;
    for (unsigned i = 0; i < RTX_FILE_COUNT; ++i) {
        const uint8_t* e = m + RTX_MANIFEST_HEADER + i * RTX_MANIFEST_ENTRY;
        char name[41];
        if (!RtxText(e, 40, name, 0) || strcmp(name, RTX_NAMES[i])) return RTX_E_MANIFEST;
        out->bytes[i] = BrookUpdateGet64(e + 40);
        memcpy(out->sha[i], e + 48, 32);
        if (!out->bytes[i] || out->bytes[i] > RTX_TOTAL_MAX) return RTX_E_MANIFEST;
        total += out->bytes[i];
    }
    if (total > RTX_TOTAL_MAX) return RTX_E_MANIFEST;
    if (strcmp(out->label, "BROOK_RTX")) return RTX_E_LABEL;
    return RTX_OK;
}

/* Content checks on the RAM copies, after their digests matched. */
static inline int RtxContentValid(const RtxManifest* m, uint8_t* const files[RTX_FILE_COUNT]) {
    for (unsigned i = 0; i < RTX_FILE_COUNT; ++i) {
        uint8_t h[32];
        BrookUpdateHash(files[i], (BrookUpdateSize)m->bytes[i], h);
        if (!BrookUpdateEqual(h, m->sha[i], 32)) return RTX_E_HASH;
    }
    if (m->bytes[RTX_LOADER] < 512 || files[RTX_LOADER][0] != 'M' || files[RTX_LOADER][1] != 'Z') return RTX_E_CONTENT;
    if (m->bytes[RTX_KERNEL] > BROOK_STICK_SET_KERNEL_MAX ||
        !BrookUpdateExecutable(files[RTX_KERNEL], (BrookUpdateSize)m->bytes[RTX_KERNEL])) return RTX_E_CONTENT;
    if (m->bytes[RTX_INITRD] < 512 || BrookBootCompressed(files[RTX_INITRD], m->bytes[RTX_INITRD]) ||
        files[RTX_INITRD][510] != 0x55 || files[RTX_INITRD][511] != 0xaa) return RTX_E_CONTENT;
    if (m->bytes[RTX_SET] != BROOK_STICK_SET_BYTES ||
        !BrookStickSetMatches(files[RTX_SET], files[RTX_KERNEL], m->bytes[RTX_KERNEL],
                              files[RTX_INITRD], m->bytes[RTX_INITRD]) ||
        strcmp(BrookStickSetPayloadId(files[RTX_SET]), m->payload_id)) return RTX_E_CONTENT;
    /* The new loader must keep booting file sets. */
    const uint8_t* cfg = files[RTX_CFG];
    const char* want = "STICK_SETS=1";
    int found = 0;
    for (uint64_t i = 0; i + 12 <= m->bytes[RTX_CFG]; ++i)
        if (!memcmp(cfg + i, want, 12) && (i == 0 || cfg[i - 1] == '\n')) found = 1;
    return found ? RTX_OK : RTX_E_CONTENT;
}

/* ---- file helpers on ROOT-relative paths ---- */
static inline void RtxPath(char* out, size_t cap, const char* root, const char* name, const char* suffix) {
    snprintf(out, cap, "%s/%s%s", root, name, suffix ? suffix : "");
}

static inline int RtxWriteFile(const char* path, const uint8_t* data, uint64_t length) {
    const int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC | O_NOFOLLOW, 0644);
    if (fd < 0) return -1;
    int result = 0;
    while (length) {
        const size_t chunk = length > 65536 ? 65536 : (size_t)length;
        const ssize_t n = write(fd, data, chunk);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) { result = -1; break; }
        data += n; length -= (uint64_t)n;
    }
    if (!result && fsync(fd)) result = -1;
    if (close(fd)) result = -1;
    return result;
}

/* Fresh open, exact length, digest. 1 match, 0 differs or missing, -1 I/O. */
static inline int RtxFileMatches(const char* path, uint64_t length, const uint8_t sha[32]) {
    const int fd = open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0) return errno == ENOENT ? 0 : -1;
    BrookSha256 hash; BrookShaInit(&hash);
    static uint8_t chunk[65536];
    uint64_t total = 0; int result = 1;
    for (;;) {
        const ssize_t n = read(fd, chunk, sizeof(chunk));
        if (n < 0 && errno == EINTR) continue;
        if (n < 0) { result = -1; break; }
        if (!n) break;
        total += (uint64_t)n;
        if (total > length) { result = 0; break; }
        BrookShaAdd(&hash, chunk, (BrookUpdateSize)n);
    }
    close(fd);
    if (result != 1) return result;
    if (total != length) return 0;
    uint8_t h[32]; BrookShaFinish(&hash, h);
    return BrookUpdateEqual(h, sha, 32);
}

/* Brook's FAT never replaces an existing target (no atomic replace on FAT):
 * remove it first. The gap is covered by the set fallback described above. */
static inline int RtxReplace(const char* from, const char* to) {
    if (unlink(to) && errno != ENOENT) return -1;
    return rename(from, to);
}

/* Whole file into RAM (bounded); caller frees. */
static inline uint8_t* RtxReadFile(const char* path, uint64_t limit, uint64_t* length) {
    const int fd = open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0) return NULL;
    struct stat st;
    if (fstat(fd, &st) || !S_ISREG(st.st_mode) || (uint64_t)st.st_size > limit) { close(fd); return NULL; }
    uint8_t* data = (uint8_t*)malloc(st.st_size ? (size_t)st.st_size : 1);
    uint64_t done = 0;
    while (data && done < (uint64_t)st.st_size) {
        const ssize_t n = read(fd, data + done, (size_t)((uint64_t)st.st_size - done));
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) { free(data); data = NULL; break; }
        done += (uint64_t)n;
    }
    close(fd);
    if (data) *length = done;
    return data;
}

#ifdef RTX_STICK_TEST
static inline int RtxFailAt(const char* step) {
    const char* v = getenv("RTX_TEST_FAIL_AT");
    return v && !strcmp(v, step);
}
#else
static inline int RtxFailAt(const char* step) { (void)step; return 0; }
#endif

static inline void RtxCleanupStaged(const char* root) {
    char path[256];
    for (unsigned i = 0; i < RTX_FILE_COUNT; ++i) {
        RtxPath(path, sizeof(path), root, RTX_NAMES[i], ".new"); unlink(path);
        RtxPath(path, sizeof(path), root, RTX_PREV_NAMES[i], ".new"); unlink(path);
    }
}

#define RTX_FAIL(code, step) do { snprintf(receipt->failed_step, sizeof(receipt->failed_step), "%s", step); \
    result = (code); goto fail; } while (0)

// Read only the discriminator. A short or unreadable running file cannot
// establish that the replacement loader will retain a bootable fallback.
static inline int RtxRawPayload(const char* path) {
    uint8_t prefix[BROOK_BOOT_COMPRESSED_MAGIC_BYTES];
    const int fd = open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0) return -1;
    size_t length = 0;
    while (length < sizeof(prefix)) {
        const ssize_t got = read(fd, prefix + length, sizeof(prefix) - length);
        if (got < 0 && errno == EINTR) continue;
        if (got <= 0) break;
        length += (size_t)got;
    }
    if (close(fd) || length != sizeof(prefix)) return -1;
    return !BrookBootCompressed(prefix, length);
}

#include "rtx_stick_slots.h"

/* The caller's kernel gate has verified the running pair on this volume. */
static inline int RtxApply(const char* root, const RtxManifest* m, uint8_t* const files[RTX_FILE_COUNT],
                           int runningSet, RtxReceipt* receipt) {
    memset(receipt, 0, sizeof(*receipt));
    char path[256], dest[256];
    int changed[RTX_FILE_COUNT] = {0};
    int result = RTX_OK;
    if (!BrookStickSlotValid((unsigned)runningSet)) return RTX_E_RUNNING;
    RtxSlots slots;
    unsigned archive = 0;
    if (RtxReadSlots(root, &slots) ||
        (slots.active >= 0 && !RtxSupportsSlots(files[RTX_LOADER], m->bytes[RTX_LOADER]))) {
        snprintf(receipt->failed_step, sizeof(receipt->failed_step), "slot journal or loader capability");
        return RTX_E_JOURNAL;
    }
    const int managed = slots.active >= 0;
    if (!managed && runningSet == BROOK_STICK_PREV2) return RTX_E_RUNNING;
    /* This receiver installs raw sets and cannot attest the incoming loader's
     * pinned key. Refuse before staging if its preserved fallback needs one. */
    for (unsigned i = RTX_KERNEL; i <= RTX_INITRD; ++i) {
        RtxPath(path, sizeof(path), root, RtxSlotFiles((unsigned)runningSet)[i], NULL);
        const int raw = RtxRawPayload(path);
        if (raw != 1) {
            snprintf(receipt->failed_step, sizeof(receipt->failed_step), "%s",
                     raw == 0 ? "compressed running set (offline update only)" : "read running payload prefix");
            return RTX_E_PREV;
        }
    }
    if (managed &&
        (RtxPlanTrial(root, &slots, (unsigned)runningSet, &archive, m->sha[RTX_SET]))) {
        snprintf(receipt->failed_step, sizeof(receipt->failed_step), "retain running, newest and pin");
        return RTX_E_PREV;
    }
    if (!managed) {
        const int confirmedRoot = runningSet == BROOK_STICK_ROOT && RtxConfirmed(&slots, BROOK_STICK_ROOT);
        const unsigned fallback = confirmedRoot ? BROOK_STICK_ROOT : BROOK_STICK_PREV;
        if (!RtxConfirmed(&slots, fallback) || !RtxVerifySlot(root, fallback, slots.sets[fallback - 1]) ||
            (runningSet == BROOK_STICK_ROOT && !confirmedRoot &&
             !BrookStickSlotBound(slots.journal + 120, slots.sets[0]))) {
            snprintf(receipt->failed_step, sizeof(receipt->failed_step), "verify confirmed fallback");
            return RTX_E_PREV;
        }
        archive = confirmedRoot ? BROOK_STICK_PREV : 0;
    }
    if (managed && !RtxRoomForTrial(root, m, archive)) {
        snprintf(receipt->failed_step, sizeof(receipt->failed_step), "insufficient FAT staging space");
        return RTX_E_SPACE;
    }
    /* 1. stage the set payload, leaving the default EFI entry intact */
    for (unsigned i = RTX_KERNEL; i < RTX_FILE_COUNT; ++i) {
        RtxPath(path, sizeof(path), root, RTX_NAMES[i], NULL);
        const int same = RtxFileMatches(path, m->bytes[i], m->sha[i]);
        if (same < 0) RTX_FAIL(RTX_E_STAGE, "read current file");
        changed[i] = !same;
        if (same) { ++receipt->unchanged; continue; }
        RtxPath(path, sizeof(path), root, RTX_NAMES[i], ".new");
        receipt->modified = 1;
        if (RtxWriteFile(path, files[i], m->bytes[i]) || RtxFailAt("stage"))
            RTX_FAIL(RTX_E_STAGE, "write staged file");
        if (RtxFileMatches(path, m->bytes[i], m->sha[i]) != 1) RTX_FAIL(RTX_E_STAGE, "staged readback");
    }
    RtxPath(path, sizeof(path), root, "TRIAL.BIN", ".new");
    receipt->modified = 1;
    if (RtxWriteFile(path, (const uint8_t*)m->payload_id, strlen(m->payload_id)) || RtxFailAt("trial"))
        RTX_FAIL(RTX_E_TRIAL, "stage trial marker");
    /* 2. Finish and publish retained sets before touching the root. */
    if (managed) {
        if (archive && (RtxArchiveRoot(root, archive) || !RtxVerifySlot(root, archive, slots.sets[0])))
            RTX_FAIL(RTX_E_PREV, "archive verified root pair");
        const unsigned newest = slots.journal[16];
        const uint8_t* previous = slots.sets[newest == archive ? 0 : newest - 1];
        snprintf(receipt->prev_payload_id, sizeof(receipt->prev_payload_id), "%s", BrookStickSetPayloadId(previous));
        receipt->prev_rebuilt = archive != 0;
        if (RtxCommitSlots(root, &slots)) RTX_FAIL(RTX_E_JOURNAL, "publish slot journal");
    } else {
        const uint8_t* previous = slots.sets[archive ? 0 : BROOK_STICK_PREV - 1];
        if (archive && (RtxArchiveRoot(root, archive) || !RtxVerifySlot(root, archive, previous)))
            RTX_FAIL(RTX_E_PREV, "archive verified root pair");
        snprintf(receipt->prev_payload_id, sizeof(receipt->prev_payload_id), "%s", BrookStickSetPayloadId(previous));
        receipt->prev_rebuilt = archive != 0;
    }
    /* 3. Mark the root unconfirmed throughout publication. Only activate
     * TRIAL.BIN after the last installed file has passed readback. */
    RtxPath(path, sizeof(path), root, "TRIAL.KPT", NULL);
    if (unlink(path) && errno != ENOENT) RTX_FAIL(RTX_E_TRIAL, "retire keep marker");
    RtxPath(path, sizeof(path), root, "TRIAL.RUN", NULL);
    if (RtxWriteFile(path, (const uint8_t*)m->payload_id, strlen(m->payload_id)))
        RTX_FAIL(RTX_E_TRIAL, "write trial guard");
    sync();
    RtxPath(path, sizeof(path), root, "TRIAL.BIN", NULL);
    if (unlink(path) && errno != ENOENT) RTX_FAIL(RTX_E_TRIAL, "retire previous trial marker");
    /* 4. Swap the set files while TRIAL.RUN guards the fallback. */
    for (unsigned k = 0; k < sizeof(RTX_SWAP_ORDER) / sizeof(RTX_SWAP_ORDER[0]); ++k) {
        const unsigned i = RTX_SWAP_ORDER[k];
        if (!changed[i]) continue;
        if (i == RTX_SET && RtxFailAt("swap")) RTX_FAIL(RTX_E_SWAP, "rename staged file");
        RtxPath(path, sizeof(path), root, RTX_NAMES[i], ".new");
        RtxPath(dest, sizeof(dest), root, RTX_NAMES[i], NULL);
        if (RtxReplace(path, dest)) RTX_FAIL(RTX_E_SWAP, "rename staged file");
        ++receipt->written;
    }
    sync();
    /* 5. verify every installed root payload file from a fresh open */
    for (unsigned i = RTX_KERNEL; i < RTX_FILE_COUNT; ++i) {
        RtxPath(path, sizeof(path), root, RTX_NAMES[i], NULL);
        if (RtxFileMatches(path, m->bytes[i], m->sha[i]) != 1) RTX_FAIL(RTX_E_VERIFY, "installed readback");
    }
    /* 6. Make a single trial boot available. During the two-marker window,
     * the root already matches the fully verified candidate. */
    RtxPath(path, sizeof(path), root, "TRIAL.BIN", ".new");
    RtxPath(dest, sizeof(dest), root, "TRIAL.BIN", NULL);
    if (RtxReplace(path, dest)) RTX_FAIL(RTX_E_TRIAL, "publish trial marker");
    sync();
    RtxPath(path, sizeof(path), root, "TRIAL.RUN", NULL);
    if (unlink(path)) RTX_FAIL(RTX_E_TRIAL, "release trial guard");
    sync();
    return RTX_OK;
fail:
    RtxCleanupStaged(root);
    RtxPath(path, sizeof(path), root, "TRIAL.BIN", ".new"); unlink(path);
    sync();
    return result;
}

/* Re-check a finished install from a fresh (read-only) mount. */
static inline int RtxVerifyInstalled(const char* root, const RtxManifest* m) {
    char path[256];
    for (unsigned i = RTX_KERNEL; i < RTX_FILE_COUNT; ++i) {
        RtxPath(path, sizeof(path), root, RTX_NAMES[i], NULL);
        if (RtxFileMatches(path, m->bytes[i], m->sha[i]) != 1) return RTX_E_VERIFY;
    }
    if (RtxExists(root, "TRIAL.RUN") != 0) return RTX_E_TRIAL;
    RtxSlots slots;
    if (RtxReadSlots(root, &slots) ||
        (slots.active >= 0 && !BrookUpdateEqual(slots.journal + 120, m->sha[RTX_SET], 32)))
        return RTX_E_JOURNAL;
    uint64_t markerBytes = 0;
    RtxPath(path, sizeof(path), root, "TRIAL.BIN", NULL);
    uint8_t* marker = RtxReadFile(path, BROOK_STICK_PAYLOAD_ID_BYTES, &markerBytes);
    const int ready = BrookStickTrialMatches(marker, markerBytes, slots.sets[0]);
    free(marker);
    return ready ? RTX_OK : RTX_E_TRIAL;
}

/* Immutable candidate name. Once accepted, a firmware entry stays pinned to
 * that exact image. The removable-media default is never a target here. */
static inline void RtxLoaderCandidateHash(const uint8_t hash[32], char name[RTX_LOADER_PATH_BYTES]) {
    static const char hex[] = "0123456789ABCDEF";
    const char prefix[] = "EFI/BOOT/B";
    memcpy(name, prefix, sizeof(prefix) - 1);
    char* out = name + sizeof(prefix) - 1;
    for (unsigned i = 0; i < 32; ++i) {
        *out++ = hex[hash[i] >> 4];
        *out++ = hex[hash[i] & 15];
    }
    memcpy(out, ".EFI", 5);
}

static inline void RtxLoaderCandidate(const RtxManifest* m, char name[RTX_LOADER_PATH_BYTES]) {
    RtxLoaderCandidateHash(m->sha[RTX_LOADER], name);
}

static inline int RtxLoaderContentValid(const RtxManifest* m, const uint8_t* bytes) {
    const uint64_t length = m->bytes[RTX_LOADER];
    if (length < 512 || length > RTX_LOADER_MAX || bytes[0] != 'M' || bytes[1] != 'Z')
        return RTX_E_CONTENT;
    uint8_t hash[32];
    BrookUpdateHash(bytes, (BrookUpdateSize)length, hash);
    return BrookUpdateEqual(hash, m->sha[RTX_LOADER], 32) ? RTX_OK : RTX_E_HASH;
}

static inline int RtxStageLoader(const char* root, const RtxManifest* m, const uint8_t* bytes) {
    const int valid = RtxLoaderContentValid(m, bytes);
    if (valid) return valid;
    char name[RTX_LOADER_PATH_BYTES], path[256], staged[256];
    RtxLoaderCandidate(m, name);
    RtxPath(path, sizeof(path), root, name, NULL);
    const uint64_t length = m->bytes[RTX_LOADER];
    const uint8_t* sha = m->sha[RTX_LOADER];
    const int same = RtxFileMatches(path, length, sha);
    if (same == 1) return RTX_OK;
    struct stat st;
    if (same < 0 || !lstat(path, &st) || errno != ENOENT) return RTX_E_STAGE;
    RtxPath(staged, sizeof(staged), root, name, ".TMP");
    int result = RTX_E_STAGE;
    if (!RtxWriteFile(staged, bytes, length) && !RtxFailAt("loader-stage") &&
        RtxFileMatches(staged, length, sha) == 1 && !RtxFailAt("loader-publish") &&
        !rename(staged, path)) result = RTX_OK;
    if (result) unlink(staged);
    sync();
    return result;
}

static inline int RtxVerifyLoader(const char* root, const RtxManifest* m) {
    char name[RTX_LOADER_PATH_BYTES], path[256];
    RtxLoaderCandidate(m, name);
    RtxPath(path, sizeof(path), root, name, NULL);
    return RtxFileMatches(path, m->bytes[RTX_LOADER], m->sha[RTX_LOADER]) == 1 ? RTX_OK : RTX_E_VERIFY;
}
