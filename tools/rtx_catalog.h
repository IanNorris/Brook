#pragma once
/* Included by hardware_rtx_update.c after the volume gate helpers. */
#include "boot_catalog_posix.h"

static int catalog_root(void) {
    return open(BROOK_BOOT_STICK_MOUNT, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
}

static uint64_t catalog_running(const BrookBootStore* store, const BrookBootStickStatus* status) {
    BrookBootStickCatalog handoff;
    BrookBootCatalogEntry row;
    if (!ioctl(gate, BROOK_IOCTL_BOOT_STICK_CATALOG, &handoff)) {
        return BrookBootCatalogFind(&store->view, handoff.id, &row) &&
            BrookUpdateEqual(row.kernelSha, status->kernel_sha256, 32) &&
            BrookUpdateEqual(row.initrdSha, status->initrd_sha256, 32) ? handoff.id : 0;
    }
    // Before the migration reboot, the gate accepts the original pair.
    // A unique matching row is sufficient to report that running identity.
    if (!BrookStickSlotValid(status->running_location)) return 0;
    uint64_t id = 0;
    for (uint64_t i = 0; BrookBootCatalogAt(&store->view, i, &row); ++i) {
        if (!BrookUpdateEqual(row.kernelSha, status->kernel_sha256, 32) ||
            !BrookUpdateEqual(row.initrdSha, status->initrd_sha256, 32)) continue;
        if (id) return 0;
        id = row.id;
    }
    return id;
}

static int catalog_loader_capable(const uint8_t* efi, uint64_t bytes) {
    const char marker[] = "BROOK-BOOT-CATALOG-1";
    for (uint64_t i = 0; i + 2 * sizeof(marker) <= bytes; i += 2) {
        unsigned j = 0;
        for (; j < sizeof(marker); ++j)
            if (efi[i + 2 * j] != (uint8_t)marker[j] || efi[i + 2 * j + 1]) break;
        if (j == sizeof(marker)) return 1;
    }
    return 0;
}

static const uint8_t* catalog_json_field(const uint8_t* data, size_t bytes, const char* field,
                                         size_t* remaining) {
    const size_t fieldBytes = strlen(field);
    const uint8_t* cursor = data;
    while ((size_t)(data + bytes - cursor) >= fieldBytes) {
        const uint8_t* found = memmem(cursor, (size_t)(data + bytes - cursor), field, fieldBytes);
        if (!found) return NULL;
        cursor = found + fieldBytes;
        while (cursor < data + bytes && (*cursor == ' ' || *cursor == '\t')) ++cursor;
        if (cursor == data + bytes || *cursor++ != ':') continue;
        while (cursor < data + bytes && (*cursor == ' ' || *cursor == '\t')) ++cursor;
        *remaining = (size_t)(data + bytes - cursor);
        return cursor;
    }
    return NULL;
}

static void catalog_manifest_metadata(BrookBootCatalogEntry* entry, const uint8_t* json, size_t bytes) {
    size_t available = 0;
    const uint8_t* text = catalog_json_field(json, bytes, "\"build_time\"", &available);
    uint64_t time = 0;
    if (text) {
        size_t n = 0;
        for (; n < available && text[n] >= '0' && text[n] <= '9'; ++n) {
            const unsigned digit = text[n] - '0';
            if (time > (UINT64_MAX - digit) / 10) break;
            time = time * 10 + digit;
        }
        if (n && n < available && (text[n] == ',' || text[n] == '}' || text[n] == '\n' || text[n] == ' '))
            entry->buildTime = time;
    }
    text = catalog_json_field(json, bytes, "\"tag\"", &available);
    if (!text || !available || *text++ != '"') return;
    size_t n = 0;
    for (; n + 1 < available && n < sizeof(entry->tag); ++n) {
        const uint8_t c = text[n];
        if (c == '"') {
            memcpy(entry->tag, text, n);
            return;
        }
        if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-' || c == '_')) return;
    }
}

/* Return 1 when the old two/three-slot updater should handle the install. */
static int catalog_install(const RtxManifest* manifest, uint8_t* const files[RTX_FILE_COUNT],
                            const BrookBootStickStatus* status, RtxReceipt* receipt) {
    const int fd = catalog_root();
    if (fd < 0) return RTX_E_JOURNAL;
    BrookBootStore store;
    int result = BrookBootStoreOpen(fd, BROOK_BOOT_CATALOG_RTX, &store);
    if (result) {
        close(fd);
        return result == 1 ? 1 : RTX_E_JOURNAL;
    }
    result = RTX_E_RUNNING;
    const int bootConfig = RtxFileMatches(BROOK_BOOT_STICK_MOUNT "/BROOK.CFG",
                                         manifest->bytes[RTX_CFG], manifest->sha[RTX_CFG]);
    if (bootConfig != 1) snprintf(receipt->failed_step, sizeof(receipt->failed_step), "common BROOK.CFG differs");
    if (bootConfig == 1 && catalog_running(&store, status) &&
        catalog_loader_capable(files[RTX_LOADER], manifest->bytes[RTX_LOADER])) {
        BrookBootCatalogEntry entry = {0};
        memcpy(entry.name, manifest->payload_id, strlen(manifest->payload_id));
        memcpy(entry.commit, manifest->commit, strlen(manifest->commit));
        catalog_manifest_metadata(&entry, files[RTX_MANIFEST_JSON], manifest->bytes[RTX_MANIFEST_JSON]);
        entry.kernelBytes = manifest->bytes[RTX_KERNEL];
        entry.initrdBytes = manifest->bytes[RTX_INITRD];
        memcpy(entry.kernelSha, manifest->sha[RTX_KERNEL], 32);
        memcpy(entry.initrdSha, manifest->sha[RTX_INITRD], 32);
        receipt->modified = 1;
        if (BrookBootStoreInstall(fd, &store, &entry, files[RTX_KERNEL], files[RTX_INITRD])) result = RTX_E_STAGE;
        else {
            receipt->catalog_id = entry.id;
            receipt->written = 2;
            result = RTX_OK;
        }
    }
    BrookBootStoreClose(&store);
    close(fd);
    return result;
}

static int catalog_verify_install(const RtxManifest* manifest, uint64_t id) {
    const int fd = catalog_root();
    if (fd < 0) return -1;
    BrookBootStore store;
    int result = -1;
    if (!BrookBootStoreOpen(fd, BROOK_BOOT_CATALOG_RTX, &store)) {
        BrookBootCatalogEntry entry;
        if (store.view.active == id && store.view.trial &&
            BrookBootCatalogFind(&store.view, id, &entry) &&
            BrookUpdateEqual(entry.kernelSha, manifest->sha[RTX_KERNEL], 32) &&
            BrookUpdateEqual(entry.initrdSha, manifest->sha[RTX_INITRD], 32)) {
            char name[BROOK_BOOT_CATALOG_PATH_BYTES], path[160];
            BrookBootCatalogPath(name, id, "KERNEL.ELF");
            RtxPath(path, sizeof(path), BROOK_BOOT_STICK_MOUNT, name, NULL);
            const int kernel = RtxFileMatches(path, entry.kernelBytes, entry.kernelSha);
            BrookBootCatalogPath(name, id, "INITRD.IMG");
            RtxPath(path, sizeof(path), BROOK_BOOT_STICK_MOUNT, name, NULL);
            if (kernel == 1 && RtxFileMatches(path, entry.initrdBytes, entry.initrdSha) == 1) result = 0;
        }
        BrookBootStoreClose(&store);
    }
    close(fd);
    return result;
}

static uint64_t catalog_target(const BrookBootStore* store, const char* name) {
    if (!name || !*name) return 0;
    char* end;
    const uint64_t numeric = strlen(name) == 16 ? strtoull(name, &end, 16) : 0;
    if (numeric && !*end && BrookBootCatalogFind(&store->view, numeric, NULL)) return numeric;
    BrookBootCatalogEntry row;
    uint64_t id = 0;
    for (uint64_t i = 0; BrookBootCatalogAt(&store->view, i, &row); ++i) {
        if (strcmp(name, row.name)) continue;
        if (id) return 0;
        id = row.id;
    }
    return id;
}

static int catalog_stage_legacy(int fd, unsigned slot, const RtxSlots* saved,
                                BrookBootCatalogEntry* entry, uint64_t id) {
    const uint8_t* record = saved->sets[slot - 1];
    if (!RtxVerifySlot(BROOK_BOOT_STICK_MOUNT, slot, record)) return -1;
    entry->id = id;
    const unsigned rank = BrookStickSlotRank(saved->journal, slot);
    entry->verifiedOrder = rank ? BROOK_STICK_SLOTS_COUNT + 1 - rank : 0;
    if (saved->journal[19] == slot) entry->flags |= BROOK_BOOT_CATALOG_PINNED;
    entry->kernelBytes = BrookStickSetKernelBytes(record);
    entry->initrdBytes = BrookStickSetInitrdBytes(record);
    memcpy(entry->kernelSha, BrookStickSetKernelSha(record), 32);
    memcpy(entry->initrdSha, BrookStickSetInitrdSha(record), 32);
    memcpy(entry->name, BrookStickSetPayloadId(record), strlen(BrookStickSetPayloadId(record)));
    const char* const* names = RtxSlotFiles(slot);
    int k = openat(fd, names[RTX_KERNEL], O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    int i = openat(fd, names[RTX_INITRD], O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    const int error = k < 0 || i < 0 || BrookBootStoreStageFiles(fd, entry, k, i);
    if (k >= 0) close(k);
    if (i >= 0) close(i);
    return error ? -1 : 0;
}

static int catalog_migrate(int fd, const BrookBootStickStatus* status) {
    const unsigned running = status->running_location;
    RtxSlots saved;
    if (!BrookStickSlotValid(running) || RtxReadSlots(BROOK_BOOT_STICK_MOUNT, &saved) ||
        !RtxConfirmed(&saved, running)) return -1;
    uint64_t loaderBytes = 0;
    uint8_t* loader = RtxReadFile(BROOK_BOOT_STICK_MOUNT "/EFI/BOOT/BOOTX64.EFI", 16u << 20, &loaderBytes);
    const int capable = loader && catalog_loader_capable(loader, loaderBytes);
    free(loader);
    if (!capable) return -1;
    BrookBootStore absent = {0};
    BrookBootCatalogEntry entries[BROOK_STICK_SLOTS_COUNT] = {{0}};
    uint64_t active = 0, count = 0;
    for (unsigned slot = 1; slot <= BROOK_STICK_SLOTS_COUNT; ++slot) {
        if (!RtxConfirmed(&saved, slot)) {
            if (saved.journal[19] == slot) return -1;
            // Import a complete legacy root trial without certifying it.
            if (slot != BROOK_STICK_ROOT ||
                !BrookStickSlotBound(saved.journal + 120, saved.sets[0])) continue;
        }
        uint64_t id;
        if (BrookBootStoreNextId(fd, &absent, &id) ||
            catalog_stage_legacy(fd, slot, &saved, &entries[count], id)) return -1;
        if (slot == running) active = id;
        ++count;
    }
    return active && !BrookBootStoreCreate(fd, BROOK_BOOT_CATALOG_RTX, entries, count, active) ? 0 : -1;
}

static int catalog_decimal(const char* text, uint64_t* value) {
    if (!text || !*text) return 0;
    *value = 0;
    for (; *text; ++text) {
        if (*text < '0' || *text > '9' || *value > (UINT64_MAX - (unsigned)(*text - '0')) / 10) return 0;
        *value = *value * 10 + (unsigned)(*text - '0');
    }
    return 1;
}

static int catalog_main(int argc, char** argv) {
    if (argc < 1) return 2;
    const char* action = argv[0];
    const int list = !strcmp(action, "list"), migrate = !strcmp(action, "migrate");
    const int verify = !strcmp(action, "verify");
    const int targeted = !strcmp(action, "activate") || !strcmp(action, "pin") ||
                         !strcmp(action, "unpin") || !strcmp(action, "remove");
    uint64_t offset = 0, generation = 0;
    if (list) {
        if (argc != 3 || !catalog_decimal(argv[1], &offset) || !catalog_decimal(argv[2], &generation)) return 2;
    } else if ((migrate || verify) ? argc != 1 : !targeted || argc != 2) return 2;
    if (arm(list ? BROOK_BOOT_STICK_RO : BROOK_BOOT_STICK_RW)) return 4;
    const int fd = catalog_root();
    BrookBootStickStatus status;
    int result = 6, migrated = 0;
    if (fd >= 0 && !gate_status(&status)) {
        BrookBootStore store;
        const int opened = BrookBootStoreOpen(fd, BROOK_BOOT_CATALOG_RTX, &store);
        if (migrate && opened == 1 && !catalog_migrate(fd, &status)) { result = 0; migrated = 1; }
        if (!opened) {
            const uint64_t running = catalog_running(&store, &status);
            if (list) result = BrookBootStoreList(fd, &store, running, offset, generation) ? 6 : 0;
            else if (migrate) { result = 0; migrated = 1; }
            else {
                const uint64_t target = verify ? running : catalog_target(&store, argv[1]);
                if (target) result = BrookBootStoreAction(fd, &store, running, action, target) ? 6 : 0;
            }
            BrookBootStoreClose(&store);
        }
    }
    if (fd >= 0) close(fd);
    if (disarm()) result = 7;
    if (!result && migrated)
        puts("BOOT_CATALOG_ACTION {\"action\":\"migrate\",\"id\":null,\"restart_required\":false}");
    return result;
}
