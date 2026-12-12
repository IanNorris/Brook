/* Boot-stick self-update receiver for the RAM-only smoke stick (HWRTXUP.ELF).
 *
 *   HWRTXUP.ELF --status            read-only: loader set/trial and gate state
 *   HWRTXUP.ELF --list PATH         list a directory on the loader FAT volume
 *   HWRTXUP.ELF --read PATH         stream a regular file from that volume
 *   HWRTXUP.ELF --confirm           the running root set booted: drop TRIAL.RUN
 *   HWRTXUP.ELF BOOT_ID TRANSACTION receive one signed file set on TCP 1235
 *   HWRTXUP.ELF BOOT_ID TRANSACTION --loader  stage a signed alternate EFI image
 *
 * The upload is a v3 operator-authenticated stream (protocol UPDATE,
 * operation STICK) bound to this boot and transaction. The manifest must carry
 * an Ed25519 signature from the update key whose public half is
 * /etc/rtx-update-signer. Every file is hashed in RAM before the kernel gate
 * (BROOK_IOCTL_BOOT_STICK_ARM) is asked for write access; the gate decides
 * which volume that is. No shell, no paths from the wire, no retries.
 */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>
#include "../src/shared/brook_boot_stick.h"
#include "rtx_stick_update.h"
#include "rtx_stick_browse.h"
#include "../src/third_party/monocypher/monocypher-ed25519.h"
#include "bridge_v3_posix.h"

#define STICK_OPERATION 3u
static BridgeV3Posix transport;
static uint64_t deadline;
static int gate = -1;

static int gate_status(BrookBootStickStatus* status) {
    memset(status, 0, sizeof(*status));
    return ioctl(gate, BROOK_IOCTL_BOOT_STICK_STATUS, status);
}
static int arm(int mode) { return ioctl(gate, BROOK_IOCTL_BOOT_STICK_ARM, (unsigned long)mode); }
static int disarm(void) { return ioctl(gate, BROOK_IOCTL_BOOT_STICK_DISARM, 0); }

static volatile sig_atomic_t browse_interrupted;
static void browse_signal(int signum) { (void)signum; browse_interrupted = 1; }

static int browse_main(const char* path, int directory)
{
    struct sigaction action = {.sa_handler = browse_signal};
    sigemptyset(&action.sa_mask);
    if (sigaction(SIGHUP, &action, NULL) || sigaction(SIGTERM, &action, NULL) ||
        sigaction(SIGINT, &action, NULL) || sigaction(SIGPIPE, &action, NULL)) {
        perror("HWRTXUP browse signals");
        return 3;
    }
    if (arm(BROOK_BOOT_STICK_RO)) { perror("HWRTXUP read-only arm"); return 4; }
    const int root = open(BROOK_BOOT_STICK_MOUNT, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    int result = -1;
    if (root >= 0) {
        const int input = RtxBrowseOpen(root, path, directory);
        if (input >= 0) {
            result = directory ? RtxBrowseDirectory(input, STDOUT_FILENO, &browse_interrupted)
                               : RtxBrowseFile(input, STDOUT_FILENO, &browse_interrupted);
        }
        const int error = errno;
        close(root);
        errno = error;
    }
    if (result) perror("HWRTXUP browse");
    if (disarm()) { perror("HWRTXUP disarm"); return 7; }
    return result ? 5 : 0;
}

static const char* set_name(uint32_t set) { return set == 4 ? "catalog" : RtxSlotName(set); }
static const char* trial_name(uint32_t trial) {
    return trial == 1 ? "started" : trial == 2 ? "unconfirmed" : trial == 3 ? "mark_failed" : "none";
}

static int replied; /* a final failed/updated line was sent */
static int send_line(const char* text) {
    if (strstr(text, "\"state\":\"failed\"") || strstr(text, "\"state\":\"updated\"")) replied = 1;
    return BridgeV3PosixWrite(&transport, text, strlen(text), deadline);
}

static int read_signer(uint8_t key[32]) {
    const int fd = open("/etc/rtx-update-signer", O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0) return -1;
    char text[66] = {0};
    const ssize_t n = read(fd, text, sizeof(text) - 1);
    close(fd);
    if (n != 64 && !(n == 65 && text[64] == '\n')) return -1;
    text[64] = 0;
    return BridgeV3PosixHex(text, key, 32) ? 0 : -1;
}

static int status_main(void) {
#ifdef BROOK_BRIDGE_V3_PAIRED_HELPER
    BrookPairedStickStatus paired = {0};
    if (!syscall(BROOK_SYS_PAIRED_HELPER, BROOK_PAIRED_HELPER_STATUS, 0L, 0L, 0L, &paired, sizeof(paired))) {
        const char *markers = "-";
        if (paired.markers == (BROOK_PAIRED_STICK_TRIAL_PENDING | BROOK_PAIRED_STICK_TRIAL_RUNNING)) markers = "BR";
        else if (paired.markers == BROOK_PAIRED_STICK_TRIAL_PENDING) markers = "B";
        else if (paired.markers == BROOK_PAIRED_STICK_TRIAL_RUNNING) markers = "R";
        printf("HWRTXUP_ROOT_PAYLOAD %s\n", paired.root[0] ? paired.root : "-");
        printf("HWRTXUP_STATUS enabled=1 set=%s trial=%s markers=%s prev_payload=%s gate=ok\n",
               set_name(paired.set), trial_name(paired.trial), markers, paired.previous[0] ? paired.previous : "-");
        return 0;
    }
    if (errno != EOPNOTSUPP && errno != ENOSYS) {
        printf("HWRTXUP_STATUS gate=refused errno=%d\n", errno);
        return 4;
    }
#endif
    BrookBootStickStatus status;
    if (gate_status(&status)) { printf("HWRTXUP_STATUS enabled=0 errno=%d\n", errno); return 3; }
    char prev[256] = "", trial[8] = "";
    if (!arm(BROOK_BOOT_STICK_RO)) {
        uint64_t n = 0;
        uint8_t* set = RtxReadFile(BROOK_BOOT_STICK_MOUNT "/PREV/SET.BIN", BROOK_STICK_SET_BYTES, &n);
        if (set && n == BROOK_STICK_SET_BYTES && BrookStickSetValid(set)) snprintf(prev, sizeof(prev), "%s", BrookStickSetPayloadId(set));
        free(set);
        set = RtxReadFile(BROOK_BOOT_STICK_MOUNT "/SET.BIN", BROOK_STICK_SET_BYTES, &n);
        printf("HWRTXUP_ROOT_PAYLOAD %s\n", set && n == BROOK_STICK_SET_BYTES && BrookStickSetValid(set) ? BrookStickSetPayloadId(set) : "-");
        free(set);
        snprintf(trial, sizeof(trial), "%s%s", access(BROOK_BOOT_STICK_MOUNT "/TRIAL.BIN", F_OK) ? "" : "B",
                 access(BROOK_BOOT_STICK_MOUNT "/TRIAL.RUN", F_OK) ? "" : "R");
        disarm();
        printf("HWRTXUP_STATUS enabled=1 set=%s trial=%s markers=%s prev_payload=%s gate=ok\n",
               set_name(status.set), trial_name(status.trial), trial[0] ? trial : "-", prev[0] ? prev : "-");
        return 0;
    }
    gate_status(&status);
    printf("HWRTXUP_STATUS enabled=1 set=%s trial=%s gate=refused code=%d\n", set_name(status.set),
           trial_name(status.trial), status.last_refusal);
    return 4;
}

static int clear_trial_markers(void) {
    int result = 0;
    if (unlink(BROOK_BOOT_STICK_MOUNT "/TRIAL.RUN") && errno != ENOENT) result = -1;
    if (unlink(BROOK_BOOT_STICK_MOUNT "/TRIAL.BIN") && errno != ENOENT) result = -1;
    sync();
    return result;
}

static int list_main(void) {
    const char* root = BROOK_BOOT_STICK_MOUNT;
    BrookBootStickStatus status;
    RtxSlots slots;
    uint64_t freeBytes = 0, cluster = 0;
    if (arm(BROOK_BOOT_STICK_RO)) return 4;
    const int failed = gate_status(&status) || RtxReadSlots(root, &slots) ||
                       RtxSlotFree(root, &freeBytes, &cluster);
    if (disarm() || failed) return 6;
    printf("HWRTXUP_SLOTS {\"generation\":%" PRIu64 ",\"running\":\"%s\","
           "\"free_bytes\":%" PRIu64 ",\"slots\":[",
           BrookUpdateGet64(slots.journal + 8), set_name(status.running_location), freeBytes);
    for (unsigned slot = 1; slot <= BROOK_STICK_SLOTS_COUNT; ++slot) {
        const uint8_t* record = slots.sets[slot - 1];
        const int confirmed = RtxConfirmed(&slots, slot);
        printf("%s{\"slot\":\"%s\",\"payload_id\":", slot == 1 ? "" : ",", set_name(slot));
        if (BrookStickSetValid(record)) printf("\"%s\"", BrookStickSetPayloadId(record));
        else fputs("null", stdout);
        printf(",\"confirmed\":%s,\"pinned\":%s,\"rank\":%u}",
            confirmed ? "true" : "false", slots.journal[19] == slot ? "true" : "false",
            confirmed ? BrookStickSlotRank(slots.journal, slot) : 0);
    }
    puts("]}");
    return 0;
}

static void print_digest(const uint8_t* bytes, char out[65]) {
    const char hex[] = "0123456789abcdef";
    for (unsigned i = 0; i < 32; ++i) {
        out[2 * i] = hex[bytes[i] >> 4];
        out[2 * i + 1] = hex[bytes[i] & 15];
    }
    out[64] = 0;
}

static int slot_main(const char* operation, const char* name) {
    const char* root = BROOK_BOOT_STICK_MOUNT;
    const int promote = !strcmp(operation, "--promote");
    const int unpin = !strcmp(operation, "--unpin");
    unsigned slot = 0;
    if (!unpin) {
        for (unsigned i = 1; i <= BROOK_STICK_SLOTS_COUNT; ++i)
            if (!strcmp(set_name(i), name)) slot = i;
        if (!slot) return 2;
    }
    if (arm(BROOK_BOOT_STICK_RW)) {
        printf("HWRTXUP_SLOT_REFUSED gate errno=%d\n", errno);
        return 4;
    }
    int result = 6;
    BrookBootStickStatus status;
    RtxSlots slots;
    uint64_t loaderBytes = 0;
    uint8_t* loader = RtxReadFile(BROOK_BOOT_STICK_MOUNT "/EFI/BOOT/BOOTX64.EFI",
                                  16u * 1024u * 1024u, &loaderBytes);
    if (!loader || !RtxSupportsSlots(loader, loaderBytes)) {
        puts("HWRTXUP_SLOT_REFUSED install a three-slot loader first");
        goto done;
    }
    if (gate_status(&status) || RtxReadSlots(root, &slots)) goto done;
    const uint8_t* record = slot ? slots.sets[slot - 1] : NULL;
    if (!unpin && (!RtxConfirmed(&slots, slot) || !RtxVerifySlot(root, slot, record))) {
        puts("HWRTXUP_SLOT_REFUSED target is not a verified confirmed pair");
        goto done;
    }
    if (promote) {
        const int change = slots.active < 0 || slots.journal[16] != slot ||
                           BrookStickDigestPresent(slots.journal + 120);
        RtxRemember(slots.journal, slot, record);
        memset(slots.journal + 120, 0, 32);
        if ((change && RtxCommitSlots(root, &slots)) || clear_trial_markers()) goto done;
    } else {
        if (!unpin && slots.journal[19] && slots.journal[19] != slot) {
            puts("HWRTXUP_SLOT_REFUSED unpin the existing retained pair first");
            goto done;
        }
        if (slots.journal[19] != slot) {
            slots.journal[19] = (uint8_t)slot;
            if (RtxCommitSlots(root, &slots)) goto done;
        }
    }
    result = 0;
done:
    free(loader);
    if (disarm()) result = 7;
    if (result) return result;
    if (promote) {
        const uint8_t* selected = slots.sets[slot - 1];
        char kernel[65], initrd[65];
        print_digest(BrookStickSetKernelSha(selected), kernel);
        print_digest(BrookStickSetInitrdSha(selected), initrd);
        printf("HWRTXUP_PROMOTED slot=%s restart_required=%d payload=%s kernel_sha256=%s initrd_sha256=%s\n",
               set_name(slot), status.running_location != slot, BrookStickSetPayloadId(selected), kernel, initrd);
    } else if (unpin) puts("HWRTXUP_UNPINNED");
    else printf("HWRTXUP_PINNED slot=%s payload=%s\n", set_name(slot),
                BrookStickSetPayloadId(slots.sets[slot - 1]));
    return 0;
}

#include "rtx_catalog.h"

static int confirm_main(void) {
    BrookBootStickStatus status;
    if (gate_status(&status)) return 3;
    if (status.set == 4) { char* verify[] = {"verify"}; return catalog_main(1, verify); }
    if (status.set != BROOK_STICK_ROOT) {
        printf("HWRTXUP_CONFIRM_REFUSED set=%s (only a root-set boot can be confirmed)\n", set_name(status.set));
        return 5;
    }
    if (arm(BROOK_BOOT_STICK_RW)) { printf("HWRTXUP_CONFIRM_REFUSED gate errno=%d\n", errno); return 4; }
    if (gate_status(&status) || status.running_location != BROOK_STICK_ROOT) {
        disarm();
        printf("HWRTXUP_CONFIRM_REFUSED the root set on the stick is not the running set\n");
        return 5;
    }
    int result = 0;
    RtxSlots slots;
    if (RtxReadSlots(BROOK_BOOT_STICK_MOUNT, &slots)) result = 6;
    else if (slots.active >= 0 && !RtxConfirmed(&slots, BROOK_STICK_ROOT)) {
        if (status.trial != BROOK_STICK_TRIAL_STARTED ||
            !BrookStickSlotBound(slots.journal + 120, slots.sets[0])) result = 6;
        else {
            memset(slots.journal + 120, 0, 32);
            RtxRemember(slots.journal, BROOK_STICK_ROOT, slots.sets[0]);
            if (RtxCommitSlots(BROOK_BOOT_STICK_MOUNT, &slots)) result = 6;
        }
    }
    if (!result && clear_trial_markers()) result = 6;
    if (disarm()) result = 7;
    if (result) printf("HWRTXUP_CONFIRM_FAILED code=%d\n", result);
    else printf("HWRTXUP_CONFIRMED trial=%s\n", trial_name(status.trial));
    return result;
}

static int receive(const char* boot, const char* tx, int loader) {
    uint8_t header[72];
    if (BridgeV3PosixRead(&transport, header, sizeof(header), deadline) || memcmp(header, loader ? "BRRTXLD1" : "BRRTXUP1", 8) ||
        memcmp(header + 8, boot, 32) || memcmp(header + 40, tx, 32)) return 10;
    BrookBootStickStatus status;
    if (gate_status(&status)) return 11;
    if (!BrookStickSlotValid(status.set) && status.set != 4) return 12;
    char line[256];
    snprintf(line, sizeof(line), "{\"state\":\"ready\",\"running_set\":\"%s\",\"trial\":\"%s\",\"max_bytes\":%u}\n",
             set_name(status.set), trial_name(status.trial), RTX_TOTAL_MAX);
    if (send_line(line)) return 13;

    uint8_t manifest[RTX_MANIFEST_BYTES], signature[64], length[4];
    if (BridgeV3PosixRead(&transport, length, 4, deadline) || BrookUpdateGet32(length) != RTX_MANIFEST_BYTES ||
        BridgeV3PosixRead(&transport, manifest, sizeof(manifest), deadline) ||
        BridgeV3PosixRead(&transport, signature, 64, deadline)) return 14;
    uint8_t signer[32];
    if (read_signer(signer)) return 15;
    const char* domain = loader ? RTX_LOADER_SIGN_DOMAIN : RTX_SIGN_DOMAIN;
    const size_t domain_bytes = strlen(domain) + 1;
    uint8_t message[sizeof(RTX_LOADER_SIGN_DOMAIN) + RTX_MANIFEST_BYTES];
    memcpy(message, domain, domain_bytes);
    memcpy(message + domain_bytes, manifest, sizeof(manifest));
    const int bad = crypto_ed25519_check_strict(signature, signer, message, domain_bytes + sizeof(manifest));
    if (bad) { fputs("HWRTXUP_SIGNATURE_REFUSED\n", stderr); return RTX_E_SIGNATURE; }
    RtxManifest m;
    int result = RtxManifestParse(manifest, sizeof(manifest), &m);
    if (result) { fprintf(stderr, "HWRTXUP_MANIFEST_REFUSED code=%d\n", result); return result; }
    if (loader && m.bytes[RTX_LOADER] > RTX_LOADER_MAX) return RTX_E_CONTENT;
    snprintf(line, sizeof(line), "{\"state\":\"manifest_ok\",\"payload_id\":\"%s\"}\n", m.payload_id);
    if (send_line(line)) return 13;

    uint8_t* files[RTX_FILE_COUNT] = {0};
    const unsigned count = loader ? 1u : RTX_FILE_COUNT;
    for (unsigned i = 0; i < count; ++i) {
        files[i] = malloc((size_t)m.bytes[i]);
        if (!files[i]) { result = 17; goto done; }
        if (BridgeV3PosixRead(&transport, files[i], (size_t)m.bytes[i], deadline)) { result = 18; goto done; }
    }
    result = loader ? RtxLoaderContentValid(&m, files[RTX_LOADER]) : RtxContentValid(&m, files);
    if (result) { fprintf(stderr, "HWRTXUP_CONTENT_REFUSED code=%d\n", result); goto done; }
    if (send_line("{\"state\":\"staged\",\"storage_modified\":false}\n")) { result = 13; goto done; }
    uint8_t command[8];
    if (BridgeV3PosixRead(&transport, command, 8, deadline) || memcmp(command, loader ? "STAGEEFI" : "ACTIVATE", 8) ||
        BridgeV3PosixRequireEnd(&transport, deadline)) { result = 22; goto done; }

    // An already authorized, signed activation finishes its guarded write
    // and readback even if the network authorization is withdrawn hereafter.
    if(!BridgeV3PosixDispatch(&transport)) { result=22; goto done; }
    if (arm(BROOK_BOOT_STICK_RW)) {
        gate_status(&status);
        fprintf(stderr, "HWRTXUP_GATE_REFUSED code=%d errno=%d\n", status.last_refusal, errno);
        snprintf(line, sizeof(line), "{\"state\":\"failed\",\"code\":23,\"gate_refusal\":%d,\"storage_modified\":false}\n",
                 status.last_refusal);
        (void)send_line(line);
        result = 23; goto done;
    }
    RtxReceipt receipt;
    memset(&receipt, 0, sizeof(receipt));
    if (gate_status(&status) || (!BrookStickSlotValid(status.running_location) && status.running_location != 4)) {
        disarm(); result = 12; goto done;
    }
    /* Older kernels can re-arm read-only only while the running pair remains
     * on disk. Refuse before writing a set that would discard that pair. */
    if (!loader && status.version < BROOK_BOOT_STICK_READBACK_VERSION &&
        status.running_location == BROOK_STICK_ROOT && status.trial == BROOK_STICK_TRIAL_STARTED) {
        disarm();
        (void)send_line("{\"state\":\"failed\",\"code\":23,\"step\":\"kernel lacks same-volume readback\","
                        "\"storage_modified\":false}\n");
        result = 23;
        goto done;
    }
    if (loader) {
        result = RtxStageLoader(BROOK_BOOT_STICK_MOUNT, &m, files[RTX_LOADER]);
        if (result) snprintf(receipt.failed_step, sizeof(receipt.failed_step), "stage loader candidate");
    } else {
        /* The gate attested the running pair before admitting writes. */
        result = catalog_install(&m, files, &status, &receipt);
        if (result == 1 && BrookStickSlotValid(status.running_location))
            result = RtxApply(BROOK_BOOT_STICK_MOUNT, &m, files, (int)status.running_location, &receipt);
    }
    const int dedicated_readback = !result && status.version >= BROOK_BOOT_STICK_READBACK_VERSION;
    int disarmed = 0;
    int readback = -1;
    if (dedicated_readback) readback = arm(BROOK_BOOT_STICK_READBACK);
    else {
        disarmed = disarm();
        if (!result && !disarmed) readback = arm(BROOK_BOOT_STICK_RO);
    }
    int verified = 0;
    if (!readback) {
        /* Fresh read-only mount: every byte comes back from the stick. */
        if (loader) verified = RtxVerifyLoader(BROOK_BOOT_STICK_MOUNT, &m) == RTX_OK;
        else if (receipt.catalog_id) verified = !catalog_verify_install(&m, receipt.catalog_id);
        else verified = RtxVerifyInstalled(BROOK_BOOT_STICK_MOUNT, &m) == RTX_OK;
    }
    if (dedicated_readback || !readback) {
        if (disarm()) { disarmed = -1; verified = 0; }
    }
    if (result || disarmed || !verified) {
        fprintf(stderr, "HWRTXUP_INSTALL_FAILED code=%d step=%s disarm=%d verified=%d\n", result,
                receipt.failed_step, disarmed, verified);
        snprintf(line, sizeof(line), "{\"state\":\"failed\",\"code\":%d,\"step\":\"%s\",\"verified\":%s,"
                 "\"storage_modified\":%s}\n", result ? result : 24, receipt.failed_step, verified ? "true" : "false",
                 receipt.modified ? "true" : "false");
        (void)send_line(line);
        if (!result) result = 24;
        goto done;
    }
    if (loader) {
        char path[RTX_LOADER_PATH_BYTES];
        RtxLoaderCandidate(&m, path);
        printf("HWRTXUP_LOADER_STAGED path=%s transaction=%s\n", path, tx);
        fflush(stdout);
        snprintf(line, sizeof(line), "{\"state\":\"updated\",\"loader_path\":\"%s\","
                 "\"verified\":true,\"boot_selection_changed\":false}\n", path);
        (void)send_line(line);
        goto done;
    }
    char catalog_field[48] = "", catalog_json[64] = "";
    if (receipt.catalog_id) {
        snprintf(catalog_field, sizeof(catalog_field), " catalog_slot=%016" PRIx64, receipt.catalog_id);
        snprintf(catalog_json, sizeof(catalog_json), ",\"catalog_slot\":\"%016" PRIx64 "\"", receipt.catalog_id);
    }
    printf("HWRTXUP_UPDATED payload=%s prev=%s written=%u unchanged=%u loader_updated=%d prev_rebuilt=%d "
           "transaction=%s reboot_required=1%s\n", m.payload_id, receipt.prev_payload_id[0] ? receipt.prev_payload_id : "-",
           receipt.written, receipt.unchanged, receipt.loader_updated, receipt.prev_rebuilt, tx, catalog_field);
    fflush(stdout);
    snprintf(line, sizeof(line), "{\"state\":\"updated\",\"payload_id\":\"%s\",\"prev_payload_id\":\"%s\",\"written\":%u,"
             "\"unchanged\":%u,\"loader_updated\":%s,\"prev_rebuilt\":%s,\"verified\":true,\"trial\":\"pending\"%s}\n",
             m.payload_id, receipt.prev_payload_id, receipt.written, receipt.unchanged,
             receipt.loader_updated ? "true" : "false", receipt.prev_rebuilt ? "true" : "false", catalog_json);
    (void)send_line(line);
done:
    for (unsigned i = 0; i < RTX_FILE_COUNT; ++i) free(files[i]);
    return result;
}

/* Live-store slot write (BOOT TX --store): one signed store manifest, then the
 * raw image streamed into a store slot through the kernel gate, which decides
 * whether the slot is acceptable (boot-stick disk, not the boot volume, not
 * the running store). Readback SHA-256 by the kernel before success. The
 * running store and /etc/live-store are never modified here. */
#define STORE_MANIFEST_BYTES 112u
#define STORE_SIGN_DOMAIN "BROOK-RTX-STORE-MANIFEST-V1"
#define STORE_SIGN_DOMAIN_BYTES 28u
static uint64_t get64(const uint8_t* p) { uint64_t v = 0; for (int i = 7; i >= 0; --i) v = v << 8 | p[i]; return v; }
static int receive_store(const char* boot, const char* tx) {
    uint8_t header[72];
    if (BridgeV3PosixRead(&transport, header, sizeof(header), deadline) || memcmp(header, "BRRTXST1", 8) ||
        memcmp(header + 8, boot, 32) || memcmp(header + 40, tx, 32)) return 10;
    if (send_line("{\"state\":\"ready\",\"mode\":\"store\"}\n")) return 13;
    uint8_t manifest[STORE_MANIFEST_BYTES], signature[64], signer[32];
    if (BridgeV3PosixRead(&transport, manifest, sizeof(manifest), deadline) ||
        BridgeV3PosixRead(&transport, signature, 64, deadline)) return 14;
    if (read_signer(signer)) return 15;
    uint8_t message[STORE_SIGN_DOMAIN_BYTES + STORE_MANIFEST_BYTES];
    memcpy(message, STORE_SIGN_DOMAIN, STORE_SIGN_DOMAIN_BYTES);
    memcpy(message + STORE_SIGN_DOMAIN_BYTES, manifest, sizeof(manifest));
    if (crypto_ed25519_check(signature, signer, message, sizeof(message))) {
        fputs("HWRTXUP_STORE_SIGNATURE_REFUSED\n", stderr); return RTX_E_SIGNATURE;
    }
    if (memcmp(manifest, "BRKSTOR1", 8)) return 16;
    BrookStoreExtent extent = {get64(manifest + 8), get64(manifest + 16)};
    const uint64_t bytes = get64(manifest + 24);
    const uint8_t* want = manifest + 32;
    char id[49] = {0}; memcpy(id, manifest + 64, 48);
    if (!bytes || bytes % 4096 || bytes > extent.sectors * 512) return 16;
    if (ioctl(gate, BROOK_IOCTL_BOOT_STICK_STORE_OPEN, &extent)) {
        BrookBootStickStatus status; gate_status(&status);
        char line[160];
        snprintf(line, sizeof(line), "{\"state\":\"failed\",\"code\":23,\"gate_refusal\":%d,\"storage_modified\":false}\n",
                 status.last_refusal);
        (void)send_line(line);
        return 23;
    }
    char line[256];
    snprintf(line, sizeof(line), "{\"state\":\"open\",\"store\":\"%s\",\"first_lba\":%" PRIu64 ",\"sectors\":%" PRIu64 "}\n",
             id, extent.first_lba, extent.sectors);
    int result = send_line(line) ? 13 : 0;
    uint8_t* chunk = result ? NULL : malloc(BROOK_STORE_WRITE_MAX);
    if (!result && !chunk) result = 17;
    uint64_t done = 0;
    while (!result && done < bytes) {
        const uint32_t n = bytes - done < BROOK_STORE_WRITE_MAX ? (uint32_t)(bytes - done) : BROOK_STORE_WRITE_MAX;
        if (BridgeV3PosixRead(&transport, chunk, n, deadline)) { result = 18; break; }
        BrookStoreWrite w = {done, (uint64_t)(uintptr_t)chunk, n, 0};
        if (ioctl(gate, BROOK_IOCTL_BOOT_STICK_STORE_WRITE, &w)) { result = 24; break; }
        done += n;
    }
    free(chunk);
    BrookStoreHash h = {bytes, {0}};
    if (!result && ioctl(gate, BROOK_IOCTL_BOOT_STICK_STORE_HASH, &h)) result = 25;
    if (!result && memcmp(h.sha256, want, 32)) result = 26;
    const int closed = ioctl(gate, BROOK_IOCTL_BOOT_STICK_STORE_CLOSE, 0);
    if (!result && closed) result = 27;
    if (result) {
        snprintf(line, sizeof(line), "{\"state\":\"failed\",\"code\":%d,\"written\":%" PRIu64 ",\"slot_modified\":%s}\n",
                 result, done, done ? "true" : "false");
        (void)send_line(line);
        return result;
    }
    snprintf(line, sizeof(line), "{\"state\":\"updated\",\"mode\":\"store\",\"store\":\"%s\",\"bytes\":%" PRIu64 ",\"verified\":true}\n",
             id, bytes);
    (void)send_line(line);
    printf("HWRTXUP_STORE_WRITTEN store=%s first_lba=%" PRIu64 " sectors=%" PRIu64 " bytes=%" PRIu64 " verified=1\n",
           id, extent.first_lba, extent.sectors, bytes);
    return 0;
}

static int stage_feature_bytes(const uint8_t* bytes, size_t count, int glass_keep) {
    BrookFeatureStage request = {(uint64_t)(uintptr_t)bytes, (uint32_t)count, 0};
    const unsigned cmd = glass_keep ? BROOK_IOCTL_BOOT_STICK_GLASS_KEEP_ID : BROOK_IOCTL_BOOT_STICK_FEATURE_STAGE;
    const int result = ioctl(gate, cmd, &request);
    if (result < 0) {
        perror("HWRTXUP_FEATURE_STAGE_REFUSED");
        return 29;
    }
    if (glass_keep && result > 0) printf("HWRTXUP_GLASS_KEEP_QUEUED id=%d\n", result);
    else if (!glass_keep && result == 0) puts("HWRTXUP_FEATURE_STAGED reboot_required=1");
    else {
        fputs("HWRTXUP_FEATURE_STAGE_UNEXPECTED_RESULT\n", stderr);
        return 29;
    }
    return 0;
}

static int stage_feature(const char* path, int glass_keep) {
    FILE* input = fopen(path, "rb");
    if (!input) { perror("feature record"); return 28; }
    uint8_t bytes[BROOK_FEATURE_STAGE_MAX + 1];
    const size_t count = fread(bytes, 1, sizeof(bytes), input);
    const int failed = ferror(input);
    fclose(input);
    if (failed || !count || count > BROOK_FEATURE_STAGE_MAX) {
        fputs("HWRTXUP_FEATURE_INVALID_RECORD\n", stderr);
        return 28;
    }
    return stage_feature_bytes(bytes, count, glass_keep);
}

static int feature_hex_digit(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    return -1;
}

static size_t decode_hex_chunks(int count, char** chunks, uint8_t* bytes, size_t capacity) {
    size_t offset = 0;
    for (int i = 0; i < count; ++i) {
        const size_t length = strlen(chunks[i]);
        if (!length || length % 2 || length / 2 > capacity - offset) return 0;
        for (size_t at = 0; at < length; at += 2) {
            const int hi = feature_hex_digit(chunks[i][at]);
            const int lo = feature_hex_digit(chunks[i][at + 1]);
            if (hi < 0 || lo < 0) return 0;
            bytes[offset++] = (uint8_t)(16 * hi + lo);
        }
    }
    return offset;
}

static int stage_feature_hex(int count, char** chunks) {
    uint8_t bytes[BROOK_FEATURE_STAGE_MAX];
    const size_t offset = decode_hex_chunks(count, chunks, bytes, sizeof(bytes));
    return offset ? stage_feature_bytes(bytes, offset, 0) : 28;
}

static int loader_file_digest(const char* name, uint8_t out[32]) {
    char path[256];
    RtxPath(path, sizeof(path), BROOK_BOOT_STICK_MOUNT, name, NULL);
    uint64_t bytes = 0;
    uint8_t* file = RtxReadFile(path, RTX_LOADER_MAX, &bytes);
    if (!file) return -1;
    const int valid = bytes >= 512 && file[0] == 'M' && file[1] == 'Z';
    if (valid) BrookUpdateHash(file, (BrookUpdateSize)bytes, out);
    free(file);
    return valid ? 0 : -1;
}

/* ESP GUID, then (read-only arm) the default loader's SHA-256 and every
 * EFI/BOOT/\*.EFI with its SHA-256: what promote-loader --current must name. */
static int loader_identity(void) {
    BrookBootStickStatus status;
    if (gate_status(&status)) return 3;
    fputs("HWRTXUP_ESP_GUID ", stdout);
    for (unsigned i = 0; i < sizeof(status.partition_guid); ++i)
        printf("%02x", status.partition_guid[i]);
    putchar('\n');
    if (arm(BROOK_BOOT_STICK_RO)) {
        printf("HWRTXUP_DEFAULT_LOADER_UNAVAILABLE errno=%d\n", errno);
        return 0;
    }
    uint8_t digest[32];
    char hex[65];
    if (!loader_file_digest(RTX_NAMES[RTX_LOADER], digest)) {
        print_digest(digest, hex);
        printf("HWRTXUP_DEFAULT_LOADER_SHA256 %s\n", hex);
    } else puts("HWRTXUP_DEFAULT_LOADER_SHA256 unreadable");
    DIR* dir = opendir(BROOK_BOOT_STICK_MOUNT "/EFI/BOOT");
    struct dirent* entry;
    while (dir && (entry = readdir(dir))) {
        const size_t n = strlen(entry->d_name);
        if (n < 5 || n > 100 || strcasecmp(entry->d_name + n - 4, ".EFI")) continue;
        char name[128];
        snprintf(name, sizeof(name), "EFI/BOOT/%s", entry->d_name);
        if (loader_file_digest(name, digest)) { printf("HWRTXUP_EFI_FILE %s unreadable\n", name); continue; }
        print_digest(digest, hex);
        printf("HWRTXUP_EFI_FILE %s %s\n", name, hex);
    }
    if (dir) closedir(dir);
    if (disarm()) puts("HWRTXUP_DEFAULT_LOADER_DISARM failed");
    return 0;
}

static int promote_loader_hex(int count, char** chunks) {
    BrookRtxLoaderPromotion request;
    if (decode_hex_chunks(count, chunks, (uint8_t*)&request, sizeof(request)) != sizeof(request))
        return 28;
    /* The kernel backs up the current default and writes its SHA-256 back. */
    const int promoted = ioctl(gate, BROOK_IOCTL_BOOT_STICK_LOADER_PROMOTE, &request);
    const int promotion_error = promoted ? errno : 0;
    if (promotion_error) fprintf(stderr, "HWRTXUP_LOADER_PROMOTION_ERROR errno=%d\n", promotion_error);
    static const uint8_t none[32];
    const int previous_known = !BrookUpdateEqual(request.previous_sha256, none, 32);
    char previous[65] = "unknown";
    if (previous_known) print_digest(request.previous_sha256, previous);
    printf("HWRTXUP_LOADER_PROMOTION_PREVIOUS %s\n", previous);

    char backupName[RTX_LOADER_PATH_BYTES], candidateName[RTX_LOADER_PATH_BYTES];
    RtxLoaderCandidateHash(request.previous_sha256, backupName);
    RtxLoaderCandidateHash(request.candidate_sha256, candidateName);
    if (arm(BROOK_BOOT_STICK_RO)) {
        puts("HWRTXUP_LOADER_PROMOTION_READBACK unavailable");
        return 29;
    }
    /* Fresh read-only mount: every byte comes back from the stick. */
    uint8_t actual[32], copy[32];
    const int read = loader_file_digest(RTX_NAMES[RTX_LOADER], actual);
    const char* selected = read ? "unreadable" :
        BrookUpdateEqual(actual, request.candidate_sha256, 32) ? "candidate" :
        previous_known && BrookUpdateEqual(actual, request.previous_sha256, 32) ? "original" : "unexpected";
    const int backup = previous_known && !loader_file_digest(backupName, copy) &&
        BrookUpdateEqual(copy, request.previous_sha256, 32);
    const int staged = !loader_file_digest(candidateName, copy) &&
        BrookUpdateEqual(copy, request.candidate_sha256, 32);
    const int disarmed = disarm();
    printf("HWRTXUP_LOADER_PROMOTION_READBACK default=%s backup=%d staged=%d disarmed=%d\n",
           selected, backup, staged, !disarmed);
    if (backup) printf("HWRTXUP_LOADER_BACKUP %s %s\n", backupName, previous);
    if (promoted || disarmed || strcmp(selected, "candidate") || !backup || !staged)
        return 29;
    puts("HWRTXUP_LOADER_PROMOTED verified=1 restart_required=1");
    return 0;
}

static int hex32(const char* p) {
    if (strlen(p) != 32) return 0;
    for (unsigned i = 0; i < 32; i++) if (!((p[i] >= '0' && p[i] <= '9') || (p[i] >= 'a' && p[i] <= 'f'))) return 0;
    return 1;
}

int main(int argc, char** argv) {
    gate = open("/", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (gate < 0) return 3;
    if (argc == 2 && !strcmp(argv[1], "--status")) return status_main();
    if (geteuid() != 0) return 3;
    if (argc >= 3 && !strcmp(argv[1], "--catalog")) return catalog_main(argc - 2, argv + 2);
    if (argc == 2 && !strcmp(argv[1], "--list")) return list_main();
    if (argc == 2 && !strcmp(argv[1], "--unpin")) return slot_main(argv[1], NULL);
    if (argc == 3 && (!strcmp(argv[1], "--pin") || !strcmp(argv[1], "--promote")))
        return slot_main(argv[1], argv[2]);
    if (argc == 2 && !strcmp(argv[1], "--loader-identity")) return loader_identity();
    if (argc >= 3 && !strcmp(argv[1], "--promote-loader-hex"))
        return promote_loader_hex(argc - 2, argv + 2);
    if (argc == 3 && !strcmp(argv[1], "--feature-stage")) return stage_feature(argv[2], 0);
    if (argc == 3 && !strcmp(argv[1], "--glass-keep")) return stage_feature(argv[2], 1);
    if (argc >= 3 && !strcmp(argv[1], "--feature-stage-hex")) return stage_feature_hex(argc - 2, argv + 2);
    if (argc == 2 && !strcmp(argv[1], "--confirm")) return confirm_main();
    if (argc == 3 && (!strcmp(argv[1], "--list") || !strcmp(argv[1], "--read")))
        return browse_main(argv[2], !strcmp(argv[1], "--list"));
    const int store = argc == 4 && !strcmp(argv[3], "--store");
    const int loader = argc == 4 && !strcmp(argv[3], "--loader");
    if ((argc != 3 && !store && !loader) || !hex32(argv[1]) || !hex32(argv[2])) {
        fputs("usage: HWRTXUP.ELF --status | --catalog COMMAND | --list [PATH] | --read PATH | --confirm | --feature-stage RECORD | --glass-keep SIGNED_RECORD | BOOT_ID32 TRANSACTION_ID32 [--store|--loader]\n", stderr);
        return 2;
    }
#ifdef BROOK_BRIDGE_V3_PAIRED_HELPER
    if(store || loader)return 3;
#endif
    if(!BridgeV3PosixPrepare(&transport,BrookBridgeV3Update,STICK_OPERATION,argv[1],argv[2]))return 10;
    const int lock = open("/tmp/hardware-update.lock", O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
    if (lock < 0) return 4;
    close(lock);
    int listener = -1, client = -1, result = 5;
    if (BridgeV3PosixClaim(&transport, BrookBridgeV3Update)) { result = 10; goto out; }
    listener = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    int reuse = 1;
    struct sockaddr_in address = {.sin_family = AF_INET, .sin_port = htons(1235), .sin_addr = {.s_addr = htonl(INADDR_ANY)}};
    if (listener < 0 || setsockopt(listener, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse)) ||
        bind(listener, (struct sockaddr*)&address, sizeof(address)) || listen(listener, 1)) goto out;
    puts("HWUPDATE_LISTENING port=1235 boot_stick=1");
    fflush(stdout);
#ifdef BROOK_BRIDGE_V3_PAIRING_RECEIVER
    client = BridgeV3PosixAwaitConnection(&transport, listener, BridgeV3PosixDeadline(60000));
    if (client < 0) { result = 6; goto out; }
#else
    if (BridgeV3PosixWaitListener(&transport,listener) <= 0) { result = 6; goto out; }
    client = accept(listener, NULL, NULL);
    if (client < 0) { result = 7; goto out; }
#endif
#ifdef BROOK_BRIDGE_V3_PAIRED_HELPER
    // The launch ticket is for exactly this connection.
    close(listener);
    listener=-1;
#endif
    if (BridgeV3PosixAccept(&transport, client, BrookBridgeV3Update, 1u << STICK_OPERATION, argv[1], argv[2])) {
        fputs("HWRTXUP_AUTH_REFUSED version=3\n", stderr);
        result = 10; goto out;
    }
    deadline = BridgeV3PosixDeadline(store ? 3600000 : 1800000); /* host bounds its wait by size */
    result = store ? receive_store(argv[1], argv[2]) : receive(argv[1], argv[2], loader);
    if (result && !replied) {
        char error[96];
        snprintf(error, sizeof(error), "{\"state\":\"failed\",\"code\":%d,\"storage_modified\":false}\n", result);
        (void)send_line(error);
    }
    (void)BridgeV3PosixReplyEnd(&transport, deadline);
out:
    BridgeV3PosixClear(&transport);
    if (client >= 0) close(client);
    if (listener >= 0) close(listener);
    unlink("/tmp/hardware-update.lock");
    if (result) fprintf(stderr, "HWRTXUP_FAILED code=%d\n", result);
    return result;
}
