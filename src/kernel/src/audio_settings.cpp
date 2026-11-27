// Persisted master volume and mute: restore at desktop session start, save
// debounced on a worker thread, flush before shutdown stops writeback.
#include "audio_settings.h"
#include "audio_settings_runtime.h"
#include "apic.h"
#include "audio.h"
#include "desktop_identity.h"
#include "kprintf.h"
#include "process.h"
#include "scheduler.h"
#include "spinlock.h"
#include "vfs.h"
#include "vfs_path.h"

namespace brook {
namespace {
constexpr const char* Directory = "/data/home/.config/brook";
constexpr const char* FilePath = "/data/home/.config/brook/audio.json";
constexpr const char* TempPath = "/data/home/.config/brook/.audio.json.tmp";
constexpr uint32_t PollMs = 200, RetryMs = 5000;

SpinLock g_lock;
AudioSettingsDebounce g_debounce;  // under g_lock
bool g_restored = false;           // activation path only
volatile bool g_busy = false, g_stopping = false, g_workerStarted = false;
uint32_t g_saves = 0, g_failures = 0;

bool Marker(const char* path)
{
    if (Vnode* v = VfsOpen(path, 0)) { VfsClose(v); return true; }
    return false;
}

// Returns true with the bytes when a regular, bounded file exists; *present
// reports whether any entry exists (a symlink or oversize file is corrupt).
bool ReadSaved(const VfsPath& root, char* data, uint32_t capacity, uint32_t* bytes, bool* present)
{
    *bytes = 0; *present = false;
    VnodeStat st{};
    const int status = VfsStatAt(root, root, FilePath, &st, false);
    if (status) return false;
    *present = true;
    if (st.isDir || st.isSymlink || st.size == 0 || st.size > capacity) return false;
    Vnode* vn = VfsOpenAt(root, root, FilePath, 0, 0, 0, nullptr, false);
    if (!vn) return false;
    uint64_t offset = 0; uint32_t done = 0; bool failed = false;
    while (done < capacity) {
        const int rd = VfsRead(vn, data + done, capacity - done, &offset);
        if (rd < 0) { failed = true; break; }
        if (!rd) break;
        done += uint32_t(rd);
    }
    VfsClose(vn);
    if (failed || done != st.size) return false;
    *bytes = done;
    return true;
}

struct VfsSaveIo {
    const VfsPath& root;
    Vnode* file = nullptr;
    int removeTemp() { return VfsRemoveAt(root, root, TempPath, false); }
    int createTemp()
    {
        int error = 0;
        file = VfsOpenAt(root, root, TempPath, VFS_O_WRITE | VFS_O_CREATE | VFS_O_EXCL, 0600, 0, &error, false);
        return file ? 0 : error ? error : -5;
    }
    int write(const char* text, size_t length)
    {
        uint64_t offset = 0;
        const int written = VfsWrite(file, text, length, &offset);
        return written == int(length) ? 0 : written < 0 ? written : -5;
    }
    int fsync() { return VfsFsync(file); }
    void close() { if (file) VfsClose(file); file = nullptr; }
    int chown() { return VfsChownAt(root, root, TempPath, DesktopUid, DesktopGid, false); }
    int rename() { return VfsRenameAt(root, root, TempPath, root, FilePath); }
    void syncDirectory()
    {
        // Not every backend syncs a directory; the rename is already durable
        // on those that journal or sync the whole mount for a file fsync.
        if (Vnode* dir = VfsOpenAt(root, root, Directory, 0, 0, 0, nullptr, false)) { (void)VfsFsync(dir); VfsClose(dir); }
    }
};

int WriteAtomically(uint32_t control)
{
    VfsPath root{};
    if (const int e = VfsPathRoot(&root)) return e;
    VnodeStat st{};
    int error = VfsStatAt(root, root, Directory, &st, false) || !st.isDir || st.isSymlink ? -2 : 0;
    if (!error) { VfsSaveIo io{root}; error = AudioSettingsWriteAtomically(io, control); }
    VfsPathRelease(root);
    return error;
}

void Save(uint32_t control)
{
    const int error = WriteAtomically(control);
    SpinLockAcquire(&g_lock);
    if (!error) { g_debounce.Saved(control); ++g_saves; }
    else ++g_failures;
    g_busy = false;
    SpinLockRelease(&g_lock);
    if (error) KPrintf("audio: saving %s failed (%d)\n", FilePath, error);
    else KPrintf("audio: saved volume %u%s\n", brook_audio_volume(control),
                 (control & BROOK_AUDIO_MUTED) ? " muted" : "");
}

void Worker(void*)
{
    uint64_t retryAt = 0;
    uint32_t backoff = RetryMs;  // a failing filesystem is retried, slowing to once a minute
    while (!__atomic_load_n(&g_stopping, __ATOMIC_ACQUIRE)) {
        SchedulerSleepMs(PollMs);
        const uint64_t now = ApicTickCount();
        const uint32_t live = AudioOutputControl();
        uint32_t control = 0; bool due = false;
        SpinLockAcquire(&g_lock);
        g_debounce.Observe(live, now);
        if (!g_stopping && now >= retryAt && g_debounce.Due(now, &control)) { due = true; g_busy = true; }
        SpinLockRelease(&g_lock);
        if (!due) continue;
        const uint32_t failures = __atomic_load_n(&g_failures, __ATOMIC_RELAXED);
        Save(control);
        if (__atomic_load_n(&g_failures, __ATOMIC_RELAXED) == failures) { backoff = RetryMs; continue; }
        retryAt = ApicTickCount() + backoff;
        if (backoff < 60000) backoff *= 2;
    }
}
} // namespace

void AudioSettingsRestore()
{
    if (g_restored) return;
    g_restored = true;
    VfsPath root{};
    if (VfsPathRoot(&root)) return;
    VnodeStat dir{};
    if (VfsStatAt(root, root, Directory, &dir, false) || !dir.isDir || dir.isSymlink) {
        VfsPathRelease(root);
        KPrintf("audio: no persistent %s; keeping boot level %u%s\n", Directory,
                brook_audio_volume(AudioOutputControl()), (AudioOutputControl() & BROOK_AUDIO_MUTED) ? " muted" : "");
        return;
    }
    char data[AudioSettingsMaxBytes];
    uint32_t bytes = 0; bool present = false;
    const bool read = ReadSaved(root, data, sizeof(data), &bytes, &present);
    VfsPathRelease(root);
    AudioSettingsSource source{};
    uint32_t control = AudioSettingsLoad(data, read ? bytes : 0, present, &source);
    if (present && !read) { source = AudioSettingsSource::Corrupt; control = AudioSettingsDefaultControl; }
    // Opt-in bring-up behaviour: keep the saved level but start muted.
    const bool forceMuted = Marker("/etc/audio-session-muted");
    if (forceMuted) control |= BROOK_AUDIO_MUTED;
    AudioRestoreUserOutputControl(control);
    KPrintf("audio: session volume %u%s (%s%s)\n", brook_audio_volume(control),
            (control & BROOK_AUDIO_MUTED) ? " muted" : "",
            source == AudioSettingsSource::Saved ? "saved" :
            source == AudioSettingsSource::Missing ? "default, no saved state" : "default, saved state corrupt",
            forceMuted ? ", audio-session-muted" : "");
    SpinLockAcquire(&g_lock);
    // A missing or corrupt file is rewritten only after the user changes the
    // level, so a corrupt file stays for inspection until then.
    g_debounce.Saved(control);
    SpinLockRelease(&g_lock);
    if (Process* thread = KernelThreadCreate("audio-settings", Worker, nullptr)) {
        SchedulerAddProcess(thread);
        __atomic_store_n(&g_workerStarted, true, __ATOMIC_RELEASE);
    } else KPrintf("audio: settings worker could not start; changes will not persist\n");
}

void AudioSettingsFlush()
{
    if (!__atomic_load_n(&g_workerStarted, __ATOMIC_ACQUIRE)) return;
    __atomic_store_n(&g_stopping, true, __ATOMIC_RELEASE);
    // Let an in-progress save finish (bounded), then write what is pending.
    for (unsigned waited = 0; __atomic_load_n(&g_busy, __ATOMIC_ACQUIRE) && waited < 3000; waited += 10)
        SchedulerSleepMs(10);
    uint32_t control = 0; bool pending = false;
    SpinLockAcquire(&g_lock);
    if (!g_busy) {
        g_debounce.Observe(AudioOutputControl(), ApicTickCount());
        pending = g_debounce.Flush(&control);
        if (pending) g_busy = true;
    }
    SpinLockRelease(&g_lock);
    if (pending) Save(control);
}

AudioSettingsStatus AudioSettingsReadStatus()
{
    AudioSettingsStatus s{};
    SpinLockAcquire(&g_lock);
    s.active = g_workerStarted && !g_stopping;
    s.pending = g_debounce.Pending();
    s.saves = g_saves;
    s.failures = g_failures;
    SpinLockRelease(&g_lock);
    return s;
}
} // namespace brook
