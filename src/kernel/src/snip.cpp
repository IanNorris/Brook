// Screenshot worker: PNG encoding and atomic saves off the compositor thread
// (see snip.h).
#include "snip.h"
#include "snip_state.h"
#include "png_encode.h"
#include "apic.h"
#include "desktop_identity.h"
#include "kprintf.h"
#include "memory/virtual_memory.h"
#include "process.h"
#include "scheduler.h"
#include "spinlock.h"
#include "string.h"
#include "tsc_clock.h"
#include "vfs.h"
#include "vfs_path.h"
#include "window.h"
#include "compositor.h"

namespace brook {
namespace {
constexpr uint32_t QueueDepth = 4, ResultDepth = 4;
SpinLock g_lock;
SnipSaveJob g_queue[QueueDepth];
uint32_t g_queueHead = 0, g_queueCount = 0;
SnipSaveResult g_results[ResultDepth];
uint32_t g_resultHead = 0, g_resultCount = 0;
SnipSaveResult g_last{};
Process* g_worker = nullptr;
bool g_workerStarting = false;

PngEncoder* g_encoder = nullptr;
uint64_t g_encoderPages = 0;

void FreePixels(const SnipSaveJob& job) {
    if (job.pixels && job.pages) VmmFreePages(VirtualAddress(reinterpret_cast<uint64_t>(job.pixels)), job.pages);
}

// Creates dir (and its parent, the Pictures folder) owned by the desktop user.
int EnsureDirectory(const VfsPath& root) {
    const char* const dirs[] = {"/data/home/Pictures", SnipDirectory};
    VnodeStat home{};
    if (VfsStatAt(root, root, "/data/home", &home) || !home.isDir) return -2;
    for (const char* dir : dirs) {
        VnodeStat st{};
        const int e = VfsStatAt(root, root, dir, &st, false);
        if (!e) {
            if (!st.isDir || st.isSymlink) return -20;
            continue;
        }
        if (e != -2) return e;
        const int made = VfsMkdirAt(root, root, dir, 0755, 0);
        if (made && made != -17) return made;
        if (!made) (void)VfsChownAt(root, root, dir, DesktopUid, DesktopGid, false);
    }
    return 0;
}

struct FileSink {
    Vnode* file;
    uint64_t offset;
    int error;
    // Coalesce the encoder's small writes into large ones.
    uint8_t* buffer;
    uint32_t used, capacity;
    bool Flush() {
        if (!used || error) return !error;
        uint64_t at = offset;
        const int written = VfsWrite(file, buffer, used, &at);
        if (written != int(used)) { error = written < 0 ? written : -5; return false; }
        offset += used;
        used = 0;
        return true;
    }
    static bool Write(void* context, const uint8_t* data, uint32_t bytes) {
        auto* self = static_cast<FileSink*>(context);
        while (bytes) {
            if (self->used == self->capacity && !self->Flush()) return false;
            uint32_t n = self->capacity - self->used;
            if (n > bytes) n = bytes;
            memcpy(self->buffer + self->used, data, n);
            self->used += n; data += n; bytes -= n;
        }
        return true;
    }
};

void Append(char* out, uint32_t capacity, const char* text) {
    uint32_t n = uint32_t(strlen(out));
    while (*text && n + 1 < capacity) out[n++] = *text++;
    out[n] = 0;
}

int Save(const SnipSaveJob& job, SnipSaveResult& result) {
    const uint64_t start = ElapsedClockNs();
    const uint32_t w = uint32_t(job.rect.w), h = uint32_t(job.rect.h);
    result.width = w; result.height = h;
    if (!job.pixels || !w || !h) return -22;
    if (!g_encoder) {
        g_encoderPages = (sizeof(PngEncoder) + 4095) / 4096;
        g_encoder = reinterpret_cast<PngEncoder*>(VmmAllocPages(g_encoderPages).raw());
        if (!g_encoder) { g_encoderPages = 0; return -12; }
    }
    const uint64_t filteredPages = (PngFilteredBytes(w, h) + 4095) / 4096;
    auto filtered = VmmAllocPages(filteredPages);
    if (!filtered) return -12;
    constexpr uint32_t BufferPages = 64; // 256 KiB writes
    auto buffer = VmmAllocPages(BufferPages);
    if (!buffer) { VmmFreePages(filtered, filteredPages); return -12; }

    VfsPath root{};
    int error = VfsPathRoot(&root);
    const bool haveRoot = !error;
    char temp[192]{};
    Vnode* file = nullptr;
    if (!error) error = EnsureDirectory(root);
    if (!error) {
        // A hidden temporary in the same directory; published by a rename
        // that never replaces an existing screenshot.
        Append(temp, sizeof(temp), SnipDirectory);
        Append(temp, sizeof(temp), "/.snip-");
        char digits[24]; uint32_t n = 0; uint64_t seq = job.sequence;
        do { digits[n++] = char('0' + seq % 10); seq /= 10; } while (seq);
        char reversed[24]; for (uint32_t i = 0; i < n; ++i) reversed[i] = digits[n - 1 - i]; reversed[n] = 0;
        Append(temp, sizeof(temp), reversed);
        Append(temp, sizeof(temp), ".png.tmp");
        (void)VfsRemoveAt(root, root, temp, false);
        file = VfsOpenAt(root, root, temp, VFS_O_WRITE | VFS_O_CREATE | VFS_O_EXCL, 0644, 0, &error, false);
        if (!file && !error) error = -5;
    }
    uint32_t encodeMs = 0;
    if (!error) {
        FileSink sink{file, 0, 0, reinterpret_cast<uint8_t*>(buffer.raw()), 0, BufferPages * 4096};
        const uint64_t e0 = ElapsedClockNs();
        const uint32_t* origin = job.pixels + uint64_t(job.rect.y) * job.stride + uint32_t(job.rect.x);
        const bool ok = g_encoder->Encode(origin, job.stride, w, h, reinterpret_cast<uint8_t*>(filtered.raw()),
                                          {&sink, FileSink::Write});
        if (ok) sink.Flush();
        encodeMs = uint32_t((ElapsedClockNs() - e0) / 1000000);
        error = sink.error ? sink.error : ok ? 0 : -5;
        result.bytes = sink.offset;
        if (!error) error = VfsFsync(file);
        VfsClose(file);
        if (!error) (void)VfsChownAt(root, root, temp, DesktopUid, DesktopGid, false);
        if (!error) {
            const SnipCivilTime t = SnipCivil(job.localTime);
            for (unsigned suffix = 0; suffix < 100; ++suffix) {
                SnipFileName(result.name, t.year, t.month, t.day, t.hour, t.minute, t.second, suffix ? suffix + 1 : 0);
                result.path[0] = 0;
                Append(result.path, sizeof(result.path), SnipDirectory);
                Append(result.path, sizeof(result.path), "/");
                Append(result.path, sizeof(result.path), result.name);
                error = VfsRenameNoReplaceAt(root, root, temp, root, result.path);
                if (error != -17) break;
            }
            if (!error)
                if (Vnode* dir = VfsOpenAt(root, root, SnipDirectory, 0, 0, 0, nullptr, false)) { (void)VfsFsync(dir); VfsClose(dir); }
        }
        if (error) (void)VfsRemoveAt(root, root, temp, false);
    }
    if (haveRoot) VfsPathRelease(root);
    VmmFreePages(buffer, BufferPages);
    VmmFreePages(filtered, filteredPages);
    result.encodeMs = encodeMs;
    result.totalMs = uint32_t((ElapsedClockNs() - start) / 1000000);
    return error;
}

void Worker(void*) {
    Process* self = ProcessCurrent();
    for (;;) {
        SnipSaveJob job{};
        bool have = false;
        SpinLockAcquire(&g_lock);
        if (g_queueCount) {
            job = g_queue[g_queueHead];
            g_queueHead = (g_queueHead + 1) % QueueDepth;
            --g_queueCount;
            have = true;
        }
        SpinLockRelease(&g_lock);
        if (!have) {
            // SchedulerUnblock latches a wake that arrives before this block.
            self->wakeupTick = 0;
            SchedulerBlock(self);
            continue;
        }
        if (job.open) {
            const int r = job.folder ? WmOpenFolderInFiles(job.openPath)
                          : job.edit ? WmEditInPhotos(job.openPath) : WmOpenInPhotos(job.openPath);
            if (r) KPrintf("snip: opening %s in %s failed (%d)\n", job.openPath,
                           job.folder ? "Files" : job.edit ? "Photos (edit)" : "Photos", r);
            continue;
        }
        SnipSaveResult result{};
        result.sequence = job.sequence;
        result.error = Save(job, result);
        FreePixels(job);
        if (result.error)
            KPrintf("snip: saving a %ux%u screenshot failed (%d)\n", result.width, result.height, result.error);
        else
            KPrintf("snip: saved %s (%ux%u, %lu bytes, encode %u ms, total %u ms)\n", result.path, result.width,
                    result.height, (unsigned long)result.bytes, result.encodeMs, result.totalMs);
        SpinLockAcquire(&g_lock);
        g_last = result;
        if (g_resultCount == ResultDepth) { g_resultHead = (g_resultHead + 1) % ResultDepth; --g_resultCount; }
        g_results[(g_resultHead + g_resultCount++) % ResultDepth] = result;
        SpinLockRelease(&g_lock);
        CompositorWake();
        // Copy to the clipboard as well, as Windows does; after the toast's
        // result so the copy never delays it.
        if (!result.error) {
            const int r = WmCopyImageToClipboard(result.path);
            if (r) KPrintf("snip: copying %s to the clipboard failed (%d)\n", result.path, r);
        }
    }
}

bool Enqueue(const SnipSaveJob& job) {
    bool start = false, queued = false;
    Process* worker = nullptr;
    SpinLockAcquire(&g_lock);
    if (g_queueCount < QueueDepth) {
        g_queue[(g_queueHead + g_queueCount++) % QueueDepth] = job;
        queued = true;
    }
    worker = g_worker;
    if (!worker && !g_workerStarting) { g_workerStarting = true; start = true; }
    SpinLockRelease(&g_lock);
    if (start) {
        Process* thread = KernelThreadCreate("snip", Worker, nullptr);
        SpinLockAcquire(&g_lock);
        g_worker = thread;
        g_workerStarting = false;
        SpinLockRelease(&g_lock);
        if (thread) SchedulerAddProcess(thread);
        else KPrintf("snip: worker could not start\n");
        worker = thread;
    }
    if (worker) SchedulerUnblock(worker);
    return queued;
}
} // namespace

bool SnipSubmit(const SnipSaveJob& job) {
    SnipSaveJob copy = job;
    copy.open = false;
    if (Enqueue(copy)) return true;
    FreePixels(job);
    return false;
}

namespace {
bool EnqueueLaunch(const char* path, bool folder, bool edit) {
    SnipSaveJob job{};
    job.open = true;
    job.folder = folder;
    job.edit = edit && !folder;
    uint32_t n = 0;
    while (path && path[n] && n + 1 < sizeof(job.openPath)) { job.openPath[n] = path[n]; ++n; }
    job.openPath[n] = 0;
    return n && Enqueue(job);
}
} // namespace

bool SnipOpenInPhotos(const char* path, bool folder) { return EnqueueLaunch(path, folder, false); }
bool SnipEditInPhotos(const char* path) { return EnqueueLaunch(path, false, true); }

bool SnipTakeResult(SnipSaveResult* out) {
    bool have = false;
    SpinLockAcquire(&g_lock);
    if (g_resultCount) {
        *out = g_results[g_resultHead];
        g_resultHead = (g_resultHead + 1) % ResultDepth;
        --g_resultCount;
        have = true;
    }
    SpinLockRelease(&g_lock);
    return have;
}

SnipSaveResult SnipLastResult() {
    SpinLockAcquire(&g_lock);
    const SnipSaveResult r = g_last;
    SpinLockRelease(&g_lock);
    return r;
}

uint32_t SnipPendingJobs() {
    SpinLockAcquire(&g_lock);
    const uint32_t n = g_queueCount;
    SpinLockRelease(&g_lock);
    return n;
}

} // namespace brook
