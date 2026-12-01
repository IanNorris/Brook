#pragma once
/* The caller holds its platform's exclusive ESP update lease. All paths in
 * this file are relative to that admitted directory FD.
 */
#include "../src/shared/update/boot_catalog_approval.h"
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <time.h>
#include <unistd.h>

#define BROOK_BOOT_CATALOG_PAGE 8u
#define BROOK_BOOT_CATALOG_WARNING_BYTES (128ull * 1024 * 1024)
#ifndef BROOK_BOOT_STORE_CHECK_DIRECTORY
#define BROOK_BOOT_STORE_CHECK_DIRECTORY(fd) (0)
#endif

typedef struct {
    BrookBootCatalogView view;
    uint8_t* allocation;
    int index; /* -1 for legacy / no catalog */
} BrookBootStore;

static inline const char* BrookBootStoreFile(int index) {
    return index ? BROOK_BOOT_CATALOG_SECOND_FILE : BROOK_BOOT_CATALOG_FIRST_FILE;
}
static inline int BrookBootStoreReadExact(int fd, void* data, size_t length) {
    uint8_t* next = (uint8_t*)data;
    while (length) {
        const size_t want = length > 65536 ? 65536 : length;
        const ssize_t readBytes = read(fd, next, want);
        if (readBytes < 0 && errno == EINTR) continue;
        if (readBytes < 0) return -1;
        if (!readBytes) { errno = EIO; return -1; }
        next += (size_t)readBytes;
        length -= (size_t)readBytes;
    }
    return 0;
}
static inline int BrookBootStoreWriteExact(int fd, const void* data, size_t length) {
    const uint8_t* next = (const uint8_t*)data;
    while (length) {
        const size_t want = length > 65536 ? 65536 : length;
        const ssize_t done = write(fd, next, want);
        if (done < 0 && errno == EINTR) continue;
        if (done < 0) return -1;
        if (!done) { errno = EIO; return -1; }
        next += (size_t)done;
        length -= (size_t)done;
    }
    return 0;
}
static inline int BrookBootStoreCloseResult(int fd, int result) {
    if (!result) return close(fd);
    const int saved = errno;
    close(fd);
    errno = saved;
    return result;
}

/* 0 parsed, 1 absent, -1 unreadable or corrupt. Check the header before
 * allocation, and validate the complete record before exposing any row.
 */
static inline int BrookBootStoreReadRecord(int root, const char* path, uint32_t platform,
                                           BrookBootCatalogView* view, uint8_t** allocation) {
    memset(view, 0, sizeof(*view));
    *allocation = NULL;
    const int fd = openat(root, path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0) return errno == ENOENT ? 1 : -1;
    int result = -1;
    struct stat st;
    uint8_t header[BROOK_BOOT_CATALOG_HEADER_BYTES];
    if (!fstat(fd, &st) && S_ISREG(st.st_mode) &&
        st.st_size >= (off_t)BrookBootCatalogByteSize(1) &&
        (uint64_t)st.st_size <= (uint64_t)SIZE_MAX &&
        !BrookBootStoreReadExact(fd, header, sizeof(header))) {
        const size_t size = (size_t)st.st_size;
        if (!memcmp(header, "BRKCAT01", 8) && BrookUpdateGet32(header + 40) == platform &&
            BrookBootCatalogByteSize(BrookUpdateGet64(header + 16)) == size) {
            uint8_t* memory = (uint8_t*)malloc(size);
            if (memory) {
                memcpy(memory, header, sizeof(header));
                if (!BrookBootStoreReadExact(fd, memory + sizeof(header), size - sizeof(header)) &&
                    BrookBootCatalogParse(memory, size, platform, view)) {
                    *allocation = memory;
                    result = 0;
                } else free(memory);
            }
        }
    }
    if (BrookBootStoreCloseResult(fd, result)) {
        free(*allocation);
        *allocation = NULL;
        memset(view, 0, sizeof(*view));
        errno = EIO;
        return -1;
    }
    return 0;
}

static inline int BrookBootStoreOpen(int root, uint32_t platform, BrookBootStore* store) {
    memset(store, 0, sizeof(*store));
    store->index = -1;
    store->view.platform = platform;
    struct stat enabled;
    if (fstatat(root, BROOK_BOOT_CATALOG_ENABLED_FILE, &enabled, AT_SYMLINK_NOFOLLOW))
        return errno == ENOENT ? 1 : -1;
    if (!S_ISREG(enabled.st_mode) || enabled.st_size) { errno = EIO; return -1; }
    BrookBootCatalogView views[2];
    uint8_t* allocations[2];
    BrookBootStoreReadRecord(root, BrookBootStoreFile(0), platform, &views[0], &allocations[0]);
    BrookBootStoreReadRecord(root, BrookBootStoreFile(1), platform, &views[1], &allocations[1]);
    const int index = BrookBootCatalogChoose(&views[0], &views[1]);
    if (index < 0) {
        free(allocations[0]);
        free(allocations[1]);
        errno = EIO;
        return -1;
    }
    free(allocations[1 - index]);
    store->view = views[index];
    store->allocation = allocations[index];
    store->index = index;
    return 0;
}
static inline void BrookBootStoreClose(BrookBootStore* store) {
    free(store->allocation);
    memset(store, 0, sizeof(*store));
    store->index = -1;
}

static inline int BrookBootStoreWriteNew(int root, const char* path, const void* bytes, size_t length) {
    const int fd = openat(root, path, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, 0644);
    if (fd < 0) return -1;
    const int bad = BrookBootStoreWriteExact(fd, bytes, length) || fsync(fd);
    return BrookBootStoreCloseResult(fd, bad ? -1 : 0);
}

/* Replace only the inactive record. It can be absent or torn without
 * damaging the current generation. Reopen and verify all published bytes.
 * Separate initial mirroring/removal callers may write the same verified
 * bytes to both records, one at a time.
 */
static inline int BrookBootStorePublishRecord(int root, uint32_t platform, int index,
                                             const uint8_t* bytes, size_t length) {
    const char* temp = index ? "BOOT1.NEW" : "BOOT0.NEW";
    const char* path = BrookBootStoreFile(index);
    if (unlinkat(root, temp, 0) && errno != ENOENT) return -1;
    if (BrookBootStoreWriteNew(root, temp, bytes, length) || fsync(root) ||
        (unlinkat(root, path, 0) && errno != ENOENT) || renameat(root, temp, root, path)) {
        const int saved = errno;
        unlinkat(root, temp, 0);
        errno = saved;
        return -1;
    }
    if (fsync(root)) return -1;
    BrookBootCatalogView check;
    uint8_t* allocation = NULL;
    const int verified = !BrookBootStoreReadRecord(root, path, platform, &check, &allocation) &&
                         check.size == length && !memcmp(check.bytes, bytes, length);
    free(allocation);
    if (!verified) { errno = EIO; return -1; }
    return 0;
}

static inline int BrookBootStorePublish(int root, const BrookBootStore* store,
                                        const BrookBootCatalogEntry* entries, uint64_t count,
                                        uint64_t active, uint64_t trial, uint64_t generation,
                                        int both) {
    const size_t length = BrookBootCatalogByteSize(count);
    if (!length || generation <= store->view.generation) { errno = EINVAL; return -1; }
    uint8_t* data = (uint8_t*)malloc(length);
    if (!data) return -1;
    BrookBootCatalogEncodeHeader(data, generation, count, active, trial, store->view.platform);
    for (uint64_t i = 0; i < count; ++i)
        BrookBootCatalogEncodeEntry(data + BROOK_BOOT_CATALOG_HEADER_BYTES +
                                    (size_t)i * BROOK_BOOT_CATALOG_ENTRY_BYTES, &entries[i]);
    BrookBootCatalogSeal(data, length);
    BrookBootCatalogView check;
    int result = -1;
    if (BrookBootCatalogParse(data, length, store->view.platform, &check)) {
        const int next = store->index == 0 ? 1 : 0;
        result = BrookBootStorePublishRecord(root, store->view.platform, next, data, length);
        if (!result && both)
            result = BrookBootStorePublishRecord(root, store->view.platform, 1 - next, data, length);
    } else errno = EINVAL;
    free(data);
    return result;
}

static inline int BrookBootStoreVerifyPair(int root, const BrookBootCatalogEntry* entry);

/* Migration callers stage and attest their legacy payload sources first.
 * Refuse replacing an existing catalog. A partial second mirror is safe.
 */
static inline int BrookBootStoreCreate(int root, uint32_t platform,
                                       const BrookBootCatalogEntry* entries, uint64_t count,
                                       uint64_t active) {
    BrookBootStore store;
    const int opened = BrookBootStoreOpen(root, platform, &store);
    if (opened <= 0) {
        if (!opened) { BrookBootStoreClose(&store); errno = EEXIST; }
        return -1;
    }
    if (!count || !BrookBootCatalogByteSize(count)) { errno = EINVAL; return -1; }
    uint64_t generation = 1;
    for (uint64_t i = 0; i < count; ++i) {
        if (BrookBootStoreVerifyPair(root, &entries[i])) return -1;
        if (entries[i].verifiedOrder > generation) generation = entries[i].verifiedOrder;
    }
    if (BrookBootStorePublish(root, &store, entries, count, active, 0, generation, 1)) return -1;
    // Enable only after both tables and payload files have been flushed.
    return BrookBootStoreWriteNew(root, BROOK_BOOT_CATALOG_ENABLED_FILE, "", 0) || fsync(root) ? -1 : 0;
}

static inline int BrookBootStoreOpenDirectory(int root, const char* name) {
    const int fd = openat(root, name, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0) return -1;
    if (BROOK_BOOT_STORE_CHECK_DIRECTORY(fd)) {
        errno = EPERM;
        return BrookBootStoreCloseResult(fd, -1);
    }
    return fd;
}

static inline int BrookBootStoreSlotDir(int root, uint64_t id, int create) {
    if (!id) { errno = EINVAL; return -1; }
    if (create && mkdirat(root, "SETS", 0755) && errno != EEXIST) return -1;
    int sets = BrookBootStoreOpenDirectory(root, "SETS");
    if (sets < 0) return -1;
    char name[17];
    BrookBootCatalogHex16(name, id);
    name[16] = 0;
    int slot = -1;
    if (!create || !mkdirat(sets, name, 0755)) {
        slot = BrookBootStoreOpenDirectory(sets, name);
        if (slot >= 0 && create && (fsync(sets) || fsync(root))) {
            BrookBootStoreCloseResult(slot, -1);
            slot = -1;
        }
    }
    const int saved = errno;
    close(sets);
    errno = saved;
    return slot;
}
static inline int BrookBootStoreNextId(int root, const BrookBootStore* store, uint64_t* id) {
    uint64_t candidate = store->view.generation;
    if (store->view.count) {
        const uint64_t last = BrookUpdateGet64(BrookBootCatalogRow(&store->view, store->view.count - 1));
        if (last > candidate) candidate = last;
    }
    int sets = BrookBootStoreOpenDirectory(root, "SETS");
    if (sets < 0 && errno != ENOENT) return -1;
    while (candidate != UINT64_MAX) {
        ++candidate;
        char name[17];
        BrookBootCatalogHex16(name, candidate);
        name[16] = 0;
        struct stat st;
        if (sets >= 0 && !fstatat(sets, name, &st, AT_SYMLINK_NOFOLLOW)) continue;
        if (sets >= 0 && errno != ENOENT) return BrookBootStoreCloseResult(sets, -1);
        if (sets >= 0) close(sets);
        *id = candidate;
        return 0;
    }
    if (sets >= 0) close(sets);
    errno = EOVERFLOW;
    return -1;
}

static inline int BrookBootStoreCheckFile(int slot, const char* name, uint64_t length,
                                          const uint8_t expected[32]) {
    const int fd = openat(slot, name, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0) return -1;
    struct stat st;
    if (fstat(fd, &st) || !S_ISREG(st.st_mode) || (uint64_t)st.st_size != length) {
        errno = EIO;
        return BrookBootStoreCloseResult(fd, -1);
    }
    uint8_t buffer[16384];
    BrookSha256 sha;
    BrookShaInit(&sha);
    while (length) {
        const size_t chunk = length > sizeof(buffer) ? sizeof(buffer) : (size_t)length;
        if (BrookBootStoreReadExact(fd, buffer, chunk)) return BrookBootStoreCloseResult(fd, -1);
        BrookShaAdd(&sha, buffer, chunk);
        length -= chunk;
    }
    uint8_t digest[32];
    BrookShaFinish(&sha, digest);
    if (!BrookUpdateEqual(digest, expected, 32)) {
        errno = EIO;
        return BrookBootStoreCloseResult(fd, -1);
    }
    return close(fd);
}
static inline int BrookBootStoreVerifyPair(int root, const BrookBootCatalogEntry* entry) {
    const int slot = BrookBootStoreSlotDir(root, entry->id, 0);
    if (slot < 0) return -1;
    const int bad = BrookBootStoreCheckFile(slot, "KERNEL.ELF", entry->kernelBytes, entry->kernelSha) ||
                    BrookBootStoreCheckFile(slot, "INITRD.IMG", entry->initrdBytes, entry->initrdSha);
    return BrookBootStoreCloseResult(slot, bad ? -1 : 0);
}
static inline int BrookBootStoreCopyPrefix(int slot, const char* name, int source, uint64_t length) {
    struct stat st;
    if (fstat(source, &st) || !S_ISREG(st.st_mode) || (uint64_t)st.st_size < length ||
        lseek(source, 0, SEEK_SET) != 0) { errno = EIO; return -1; }
    const int out = openat(slot, name, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, 0644);
    if (out < 0) return -1;
    uint8_t buffer[16384];
    while (length) {
        const size_t chunk = length > sizeof(buffer) ? sizeof(buffer) : (size_t)length;
        if (BrookBootStoreReadExact(source, buffer, chunk) || BrookBootStoreWriteExact(out, buffer, chunk))
            return BrookBootStoreCloseResult(out, -1);
        length -= chunk;
    }
    return BrookBootStoreCloseResult(out, fsync(out));
}
/* The source FDs may contain fixed-size padding after the verified bytes. */
static inline int BrookBootStoreStageFiles(int root, const BrookBootCatalogEntry* entry,
                                           int kernel, int initrd) {
    const int slot = BrookBootStoreSlotDir(root, entry->id, 1);
    if (slot < 0) return -1;
    const int bad = BrookBootStoreCopyPrefix(slot, "KERNEL.ELF", kernel, entry->kernelBytes) ||
                    BrookBootStoreCopyPrefix(slot, "INITRD.IMG", initrd, entry->initrdBytes) ||
                    fsync(slot) || fsync(root) || BrookBootStoreVerifyPair(root, entry);
    const int saved = errno;
    if (bad) {
        unlinkat(slot, "KERNEL.ELF", 0);
        unlinkat(slot, "INITRD.IMG", 0);
        char path[BROOK_BOOT_CATALOG_PATH_BYTES];
        BrookBootCatalogPath(path, entry->id, "KERNEL.ELF");
        path[21] = 0;
        unlinkat(root, path, AT_REMOVEDIR);
    }
    errno = saved;
    return BrookBootStoreCloseResult(slot, bad ? -1 : 0);
}

static inline int BrookBootStoreFreeBytes(int root, uint64_t* bytes, uint64_t* cluster) {
    struct statvfs st;
    if (fstatvfs(root, &st)) return -1;
    if (!st.f_frsize || st.f_bavail > UINT64_MAX / st.f_frsize) { errno = EOVERFLOW; return -1; }
    *cluster = st.f_frsize;
    *bytes = st.f_bavail * *cluster;
    return 0;
}
static inline int BrookBootStoreRoom(int root, const BrookBootCatalogEntry* entry, size_t catalog) {
    uint64_t freeBytes, cluster;
    if (BrookBootStoreFreeBytes(root, &freeBytes, &cluster)) return -1;
    if (cluster > UINT64_MAX / 16) { errno = EOVERFLOW; return -1; }
    uint64_t need = 8 * cluster;
    const uint64_t sizes[] = {entry->kernelBytes, entry->initrdBytes, catalog};
    for (unsigned i = 0; i < sizeof(sizes) / sizeof(sizes[0]); ++i) {
        if (sizes[i] > UINT64_MAX - cluster || sizes[i] + cluster > UINT64_MAX - need) {
            errno = EOVERFLOW; return -1;
        }
        need += ((sizes[i] + cluster - 1) / cluster) * cluster;
    }
    if (freeBytes < need) { errno = ENOSPC; return -1; }
    return 0;
}

static inline int BrookBootStoreExists(int root, const char* path) {
    struct stat st;
    if (!fstatat(root, path, &st, AT_SYMLINK_NOFOLLOW)) return 1;
    return errno == ENOENT ? 0 : -1;
}
static inline int BrookBootStoreArm(int root, uint64_t id, uint64_t* generation) {
    const int slot = BrookBootStoreSlotDir(root, id, 0);
    if (slot < 0) return -1;
    while (*generation != UINT64_MAX) {
        ++*generation;
        char pending[BROOK_BOOT_CATALOG_PATH_BYTES], consumed[BROOK_BOOT_CATALOG_PATH_BYTES];
        BrookBootCatalogTicket(pending, id, *generation, 0);
        BrookBootCatalogTicket(consumed, id, *generation, 1);
        const int a = BrookBootStoreExists(slot, pending + 22);
        const int b = BrookBootStoreExists(slot, consumed + 22);
        if (a < 0 || b < 0) return BrookBootStoreCloseResult(slot, -1);
        if (a || b) continue;
        uint8_t bytes[BROOK_BOOT_CATALOG_TICKET_BYTES];
        BrookUpdatePut64(bytes, *generation);
        BrookUpdatePut64(bytes + 8, id);
        const int bad = BrookBootStoreWriteNew(slot, pending + 22, bytes, sizeof(bytes)) ||
                        fsync(slot) || fsync(root);
        return BrookBootStoreCloseResult(slot, bad ? -1 : 0);
    }
    errno = EOVERFLOW;
    return BrookBootStoreCloseResult(slot, -1);
}
static inline int BrookBootStoreAttempted(int root, uint64_t id, uint64_t token) {
    const int slot = BrookBootStoreSlotDir(root, id, 0);
    if (slot < 0) return 0;
    char pending[BROOK_BOOT_CATALOG_PATH_BYTES], consumed[BROOK_BOOT_CATALOG_PATH_BYTES];
    BrookBootCatalogTicket(pending, id, token, 0);
    BrookBootCatalogTicket(consumed, id, token, 1);
    int result = 0;
    if (!BrookBootStoreExists(slot, pending + 22)) {
        const int fd = openat(slot, consumed + 22, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
        if (fd >= 0) {
            uint8_t bytes[BROOK_BOOT_CATALOG_TICKET_BYTES];
            struct stat st;
            result = !fstat(fd, &st) && S_ISREG(st.st_mode) && st.st_size == (off_t)sizeof(bytes) &&
                     !BrookBootStoreReadExact(fd, bytes, sizeof(bytes)) &&
                     BrookUpdateGet64(bytes) == token && BrookUpdateGet64(bytes + 8) == id;
            close(fd);
        }
    }
    close(slot);
    return result;
}

static inline BrookBootCatalogEntry* BrookBootStoreEntries(const BrookBootStore* store, int append) {
    const uint64_t count = store->view.count + (append ? 1u : 0u);
    if (!count || count > SIZE_MAX / sizeof(BrookBootCatalogEntry)) { errno = EOVERFLOW; return NULL; }
    BrookBootCatalogEntry* entries = (BrookBootCatalogEntry*)calloc((size_t)count, sizeof(*entries));
    if (!entries) return NULL;
    for (uint64_t i = 0; i < store->view.count; ++i) BrookBootCatalogAt(&store->view, i, &entries[i]);
    return entries;
}

static inline int BrookBootStoreDelete(int root, uint64_t id);

static inline int BrookBootStoreInstall(int root, const BrookBootStore* store,
                                        BrookBootCatalogEntry* entry, const uint8_t* kernel,
                                        const uint8_t* initrd) {
    if (store->index < 0 || !BrookBootCatalogByteSize(store->view.count + 1) ||
        store->view.generation == UINT64_MAX) { errno = EINVAL; return -1; }
    if (BrookBootStoreNextId(root, store, &entry->id)) return -1;
    entry->verifiedOrder = 0;
    entry->verifiedDate = 0;
    uint8_t row[BROOK_BOOT_CATALOG_ENTRY_BYTES];
    BrookBootCatalogEncodeEntry(row, entry);
    if (!BrookBootCatalogEntryValid(row, store->view.generation, store->view.platform)) {
        errno = EINVAL; return -1;
    }
    if (BrookBootStoreRoom(root, entry, BrookBootCatalogByteSize(store->view.count + 1))) return -1;
    BrookBootCatalogEntry* entries = BrookBootStoreEntries(store, 1);
    if (!entries) return -1;
    entries[store->view.count] = *entry;
    const int slot = BrookBootStoreSlotDir(root, entry->id, 1);
    int result = -1;
    if (slot >= 0) {
        const int bad = BrookBootStoreWriteNew(slot, "KERNEL.ELF", kernel, (size_t)entry->kernelBytes) ||
                        BrookBootStoreWriteNew(slot, "INITRD.IMG", initrd, (size_t)entry->initrdBytes) ||
                        fsync(slot) || fsync(root) || BrookBootStoreVerifyPair(root, entry);
        uint64_t generation = store->view.generation;
        if (BrookBootStoreCloseResult(slot, bad ? -1 : 0) ||
            BrookBootStoreArm(root, entry->id, &generation)) {
            // No commit was attempted. Reclaim our unpublished scratch pair.
            const int saved = errno;
            (void)BrookBootStoreDelete(root, entry->id);
            errno = saved;
        } else {
            // After attempting publication, reopening is the only safe way
            // to tell whether an error left a committed reference.
            result = BrookBootStorePublish(root, store, entries, store->view.count + 1,
                                          entry->id, generation, generation, 0);
        }
    }
    free(entries);
    return result;
}

static inline int BrookBootStoreTicketName(const char* name) {
    if (strlen(name) != 23 || strncmp(name, "TRY", 3) ||
        (strcmp(name + 19, ".BIN") && strcmp(name + 19, ".RUN"))) return 0;
    for (unsigned i = 3; i < 19; ++i)
        if (!((name[i] >= '0' && name[i] <= '9') || (name[i] >= 'a' && name[i] <= 'f') ||
              (name[i] >= 'A' && name[i] <= 'F'))) return 0;
    return 1;
}
/* Only call after both tables durably dropped this ID. Unknown files are
 * left for offline inspection. Never traverse into the removed directory.
 */
static inline int BrookBootStoreDelete(int root, uint64_t id) {
    const int slot = BrookBootStoreSlotDir(root, id, 0);
    if (slot < 0) return -1;
    DIR* dir = fdopendir(slot);
    if (!dir) return BrookBootStoreCloseResult(slot, -1);
    int bad = 0;
    if (unlinkat(slot, "KERNEL.ELF", 0) && errno != ENOENT) bad = 1;
    if (unlinkat(slot, "INITRD.IMG", 0) && errno != ENOENT) bad = 1;
    for (;;) {
        errno = 0;
        const struct dirent* entry = readdir(dir);
        if (!entry) { if (errno) bad = 1; break; }
        if (BrookBootStoreTicketName(entry->d_name) && unlinkat(slot, entry->d_name, 0) && errno != ENOENT)
            bad = 1;
    }
    if (fsync(slot)) bad = 1;
    if (closedir(dir)) bad = 1;
    const int sets = BrookBootStoreOpenDirectory(root, "SETS");
    if (sets < 0) return -1;
    char name[17];
    BrookBootCatalogHex16(name, id);
    name[16] = 0;
    if (unlinkat(sets, name, AT_REMOVEDIR) || fsync(sets) || fsync(root)) bad = 1;
    return BrookBootStoreCloseResult(sets, bad ? -1 : 0);
}

static inline void BrookBootStorePrintDigest(const uint8_t hash[32]) {
    for (unsigned i = 0; i < 32; ++i) printf("%02x", hash[i]);
}
static inline void BrookBootStorePrintNumber(uint64_t number) {
    if (number) printf("%" PRIu64, number);
    else fputs("null", stdout);
}

static inline int BrookBootStoreList(int root, const BrookBootStore* store, uint64_t running,
                                     uint64_t offset, uint64_t expectedGeneration) {
    const BrookBootCatalogView* view = &store->view;
    if (!view->bytes || offset > view->count ||
        (expectedGeneration && expectedGeneration != view->generation)) {
        errno = EAGAIN;
        return -1;
    }
    uint64_t freeBytes, cluster;
    if (BrookBootStoreFreeBytes(root, &freeBytes, &cluster)) return -1;
    uint8_t* approvals = NULL;
    size_t approvalBytes = 0;
    if (view->platform == BROOK_BOOT_CATALOG_RTX) {
        const int fd = openat(root, BROOK_BOOT_APPROVAL_FILE, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
        if (fd >= 0) {
            struct stat st;
            if (!fstat(fd, &st) && S_ISREG(st.st_mode) && st.st_size > 0 &&
                (uint64_t)st.st_size <= BROOK_BOOT_APPROVAL_LIMIT) {
                approvals = (uint8_t*)malloc((size_t)st.st_size);
                if (approvals && !BrookBootStoreReadExact(fd, approvals, (size_t)st.st_size))
                    approvalBytes = (size_t)st.st_size;
            }
            close(fd);
        }
    }
    const uint64_t remaining = view->count - offset;
    const uint64_t end = offset + (remaining < BROOK_BOOT_CATALOG_PAGE ? remaining : BROOK_BOOT_CATALOG_PAGE);
    printf("BOOT_CATALOG {\"platform\":\"%s\",\"generation\":%" PRIu64 ",\"active\":\"%016" PRIx64
           "\",\"running\":", view->platform == BROOK_BOOT_CATALOG_RTX ? "rtx" : "dell",
           view->generation, view->active);
    if (running) printf("\"%016" PRIx64 "\"", running);
    else fputs("null", stdout);
    printf(",\"free_bytes\":%" PRIu64 ",\"space_warning\":%s,\"next\":", freeBytes,
           freeBytes < BROOK_BOOT_CATALOG_WARNING_BYTES ? "true" : "false");
    BrookBootStorePrintNumber(end < view->count ? end : 0);
    fputs(",\"slots\":[", stdout);
    for (uint64_t i = offset; i < end; ++i) {
        BrookBootCatalogEntry entry;
        if (!BrookBootCatalogAt(view, i, &entry)) { free(approvals); errno = EIO; return -1; }
        printf("%s{\"id\":\"%016" PRIx64 "\",\"name\":\"%s\",\"tag\":\"%s\",\"commit\":\"%s\",\"build_time\":",
               i == offset ? "" : ",", entry.id, entry.name, entry.tag, entry.commit);
        BrookBootStorePrintNumber(entry.buildTime);
        fputs(",\"verified_date\":", stdout);
        BrookBootStorePrintNumber(entry.verifiedDate);
        fputs(",\"manual_approved_date\":", stdout);
        BrookBootStorePrintNumber(BrookBootApprovedDate(approvals, approvalBytes, &entry, view->platform));
        printf(",\"verified_order\":%" PRIu64 ",\"pinned\":%s,\"kernel_sha256\":\"",
               entry.verifiedOrder, entry.flags & BROOK_BOOT_CATALOG_PINNED ? "true" : "false");
        BrookBootStorePrintDigest(entry.kernelSha);
        fputs("\",\"initrd_sha256\":\"", stdout);
        BrookBootStorePrintDigest(entry.initrdSha);
        fputs("\"}", stdout);
    }
    free(approvals);
    return puts("]}") < 0 ? -1 : 0;
}

/* The caller supplied the independently attested running pair's ID.
 * The active pointer and rows are published as one generation.
 */
static inline int BrookBootStoreAction(int root, const BrookBootStore* store, uint64_t running,
                                       const char* action, uint64_t id) {
    const int activate = !strcmp(action, "activate");
    const int verify = !strcmp(action, "verify") || !strcmp(action, "confirm");
    const int pin = !strcmp(action, "pin"), unpin = !strcmp(action, "unpin");
    const int remove = !strcmp(action, "remove");
    if (verify && !id) id = running;
    if (store->index < 0 || !BrookBootCatalogFind(&store->view, running, NULL) ||
        (!activate && !verify && !pin && !unpin && !remove) || (verify && id != running)) {
        errno = EINVAL;
        return -1;
    }
    BrookBootCatalogEntry target;
    if (!BrookBootCatalogFind(&store->view, id, &target)) { errno = ENOENT; return -1; }
    if ((activate || verify) && BrookBootStoreVerifyPair(root, &target)) return -1;

    const BrookBootCatalogView* view = &store->view;
    uint64_t count = view->count, active = view->active, trial = view->trial;
    uint64_t generation = view->generation + 1;
    int changed = 0, result = -1;
    BrookBootCatalogEntry* entries = BrookBootStoreEntries(store, 0);
    if (!entries) return -1;
    uint64_t index = 0;
    while (entries[index].id != id) ++index;
    if (activate && (id != active || (!target.verifiedOrder && id != running))) {
        active = id;
        trial = 0;
        if (!target.verifiedOrder) {
            generation = view->generation;
            if (BrookBootStoreArm(root, id, &generation)) goto done;
            trial = generation;
        }
        changed = 1;
    } else if (verify && !target.verifiedOrder) {
        if (id != active || !trial || !BrookBootStoreAttempted(root, id, trial)) { errno = EPERM; goto done; }
        const time_t now = time(NULL);
        if (now <= 0) { errno = EIO; goto done; }
        entries[index].verifiedDate = (uint64_t)now;
        entries[index].verifiedOrder = generation;
        trial = 0;
        changed = 1;
    } else if (pin || unpin) {
        const uint64_t flags = pin ? target.flags | BROOK_BOOT_CATALOG_PINNED :
                                     target.flags & ~(uint64_t)BROOK_BOOT_CATALOG_PINNED;
        entries[index].flags = flags;
        changed = flags != target.flags;
    } else if (remove) {
        if (id == active || id == running || target.flags & BROOK_BOOT_CATALOG_PINNED) {
            errno = EPERM;
            goto done;
        }
        int otherVerified = 0;
        for (uint64_t i = 0; i < count; ++i)
            if (target.verifiedOrder && entries[i].id != id && entries[i].verifiedOrder &&
                !BrookBootStoreVerifyPair(root, &entries[i])) {
                otherVerified = 1;
                break;
            }
        if (target.verifiedOrder && !otherVerified) { errno = EPERM; goto done; }
        --count;
        for (uint64_t i = index; i < count; ++i) entries[i] = entries[i + 1];
        changed = 1;
    }
    if (changed && (!generation ||
        BrookBootStorePublish(root, store, entries, count, active, trial, generation, remove))) goto done;
    if (remove && BrookBootStoreDelete(root, id))
        fprintf(stderr, "slot %" PRIu64 " removed from catalog; payload cleanup incomplete\n", id);
    printf("BOOT_CATALOG_ACTION {\"action\":\"%s\",\"id\":\"%016" PRIx64 "\",\"restart_required\":%s",
           action, id, activate && id != running ? "true" : "false");
    if (activate) {
        printf(",\"name\":\"%s\",\"kernel_sha256\":\"", target.name);
        BrookBootStorePrintDigest(target.kernelSha);
        fputs("\",\"initrd_sha256\":\"", stdout);
        BrookBootStorePrintDigest(target.initrdSha);
        fputc('"', stdout);
    }
    result = puts("}") < 0 ? -1 : 0;
done:
    free(entries);
    return result;
}
