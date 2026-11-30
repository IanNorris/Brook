// Included by nv_drm.cpp. The VFS writer runs in the authenticated bridge
// request, after the capture is sealed and without file, RM or capture locks.
namespace {
namespace ed = nvexec;
KMutex g_execDumpLock{}, g_execDumpArmLock{};
bool g_execDumpReady;
VirtualAddress g_execDumpStorage{};
uint64_t g_execDumpPages;
char g_execDumpPath[nvdump::kMaxPath];
constexpr uint64_t kExecDrainUs = 1000000;

bool ExecDumpBusy(ed::State state) {
    return state == ed::State::Armed || state == ed::State::Capturing ||
           state == ed::State::Draining || state == ed::State::Writing;
}
const char* ExecDumpState(ed::State state) {
    switch (state) {
    case ed::State::Idle: return "idle";
    case ed::State::Armed: return "armed";
    case ed::State::Capturing: case ed::State::Draining: return "capturing";
    case ed::State::Writing: return "writing";
    case ed::State::Done: return "done";
    case ed::State::Failed: return "failed";
    case ed::State::Cancelled: return "cancelled";
    }
    return "failed";
}
void ExecDumpStatus(const char* error = nullptr) {
    char reply[768];
    nvdump::Json json(reply, sizeof(reply), "nv_gsp", "gpu exec dump");
    {
        nvdrm::ExecCaptureGuard lock;
        const auto& cap = nvdrm::g_execCapture;
        json.kb("ok", !error && cap.state != ed::State::Failed);
        if (error) json.ks("error", error);
        json.ks("state", ExecDumpState(cap.state));
        json.kd("pid", cap.pid); json.kd("jobs", cap.njobs);
        json.kd("pending", cap.pending); json.kd("bytes", cap.bytes);
        json.kb("truncated", cap.truncated); json.kb("maps_truncated", cap.maps_truncated);
        json.ks("path", g_execDumpPath); json.ki("write_result", cap.write_result);
    }
    json.ks("scope", "target render files; push copies under file lock; status finalizes file");
    json.End();
    DebugChannelSend(reply);
}
void ExecDumpRelease(ed::State state, int result) {
    VirtualAddress storage;
    uint64_t pages;
    {
        nvdrm::ExecCaptureGuard lock;
        auto& capture = nvdrm::g_execCapture;
        capture.state = state;
        capture.write_result = result;
        __atomic_store_n(&nvdrm::g_execCapturePid, 0, __ATOMIC_RELEASE);
        storage = g_execDumpStorage;
        pages = g_execDumpPages;
        g_execDumpStorage = VirtualAddress{};
        g_execDumpPages = 0;
        capture.jobs = nullptr; capture.pushes = nullptr; capture.words = nullptr;
        capture.start = nullptr; capture.end = nullptr; capture.objects = nullptr;
    }
    if (storage) VmmFreePages(storage, pages);
}

int ExecDumpWrite(const ed::Capture& cap, const char* path) {
    struct Section { const char* name; const void* data; uint64_t length; };
    const Section sections[] = {
        {"jobs", cap.jobs, cap.njobs * sizeof(ed::Job)},
        {"pushes", cap.pushes, cap.npushes * sizeof(ed::Push)},
        {"words", cap.words, cap.bytes},
        {"mappings_start", cap.start, cap.nstart * sizeof(ed::Map)},
        {"mappings_end", cap.end, cap.nend * sizeof(ed::Map)},
        {"objects", cap.objects, cap.nobjects * sizeof(ed::Object)},
    };
    char header[1024];
    nvdump::Json json(header, sizeof(header), "magic", "BROOKEXEC1");
    json.kd("version", 1); json.ks("time_unit", "us"); json.ks("tree", BuildGitHash());
    json.kd("pid", cap.pid); json.kd("jobs", cap.njobs); json.kd("pushes", cap.npushes);
    json.kb("truncated", cap.truncated); json.kb("maps_truncated", cap.maps_truncated);
    json.k("sections"); json.raw("{");
    uint64_t offset = 0;
    for (const auto& section : sections) {
        if (&section != sections) json.raw(",");
        json.raw("\""); json.raw(section.name); json.raw("\":{\"offset\":"); json.dec(offset);
        json.kd("length", section.length); json.raw("}");
        offset += section.length;
    }
    json.raw("}"); json.End();
    if (json.over) return -75;
    int error = 0;
    Vnode* file = VfsOpenModeChecked(path, VFS_O_WRITE | VFS_O_CREATE | VFS_O_EXCL, 0600, &error);
    if (!file) return error ? error : -5;
    uint64_t fileOffset = 0;
    auto write = [&](const void* data, uint64_t length) {
        const auto* bytes = static_cast<const uint8_t*>(data);
        while (length && !error) {
            const uint64_t chunk = length < (256u << 10) ? length : (256u << 10);
            const int written = VfsWrite(file, bytes, chunk, &fileOffset);
            if (written <= 0) { error = written ? written : -5; break; }
            bytes += written;
            length -= uint64_t(written);
        }
    };
    write(header, json.n);
    for (const auto& section : sections) write(section.data, section.length);
    if (!error) error = VfsSync(file);
    VfsClose(file);
    return error;
}

// The final ACCEPT snapshot already covers that job's file exactly. Other
// participating files get a best-effort end snapshot at finalization. Never
// wait for a second file while an EXEC holds the first file's lock.
void ExecDumpOtherEndMaps() {
    NvDrmFile* list[kMaxFiles];
    uint32_t n = 0;
    KMutexLock(&g_filesLock);
    for (auto* f : g_files) if (f && TryRef(f)) list[n++] = f;
    KMutexUnlock(&g_filesLock);

    auto& capture = nvdrm::g_execCapture;
    const uint64_t finalFile = capture.end_file;
    uint32_t collected = 0;
    for (uint32_t i = 0; i < n; ++i) {
        auto* file = list[i];
        const uint64_t id = file->core.capture_file;
        bool involved = false;
        for (uint32_t j = 0; id != finalFile && j < capture.njobs; ++j)
            if (capture.jobs[j].file == id) { involved = true; break; }
        if (involved && KMutexTryLock(&file->lock)) {
            {
                nvdrm::ExecCaptureGuard lock;
                nvdrm::CaptureMaps(file->core, capture.end, capture.nend);
                ++collected;
            }
            KMutexUnlock(&file->lock);
        }
        NvDrmFileUnref(file);
    }
    uint32_t expected = 0;
    for (uint32_t i = 0; i < capture.njobs; ++i) {
        if (capture.jobs[i].file == finalFile) continue;
        uint32_t j = 0;
        while (j < i && capture.jobs[j].file != capture.jobs[i].file) ++j;
        if (j == i) ++expected;
    }
    if (collected != expected) {
        nvdrm::ExecCaptureGuard lock;
        capture.maps_truncated = true;
    }
}

bool ExecDumpDecimal(const char*& args, uint32_t& out) {
    char token[16];
    return nvdump::Token(args, token, sizeof(token)) &&
           !(token[0] == '0' && (token[1] == 'x' || token[1] == 'X')) &&
           nvdump::ParseU32(token, &out);
}
} // namespace

void NvDrmExecDumpVerb(const char* args) {
    if (!__atomic_load_n(&g_execDumpReady, __ATOMIC_ACQUIRE)) {
        DebugChannelSend("{\"nv_gsp\":\"gpu exec dump\",\"ok\":false,\"error\":\"renderD130 unavailable\"}\n");
        return;
    }
    while (*args == ' ') ++args;
    auto& capture = nvdrm::g_execCapture;
    if (!strcmp(args, "status")) {
        uint32_t pid = 0;
        uint64_t generation = 0, incarnation = 0;
        {
            nvdrm::ExecCaptureGuard lock;
            if (capture.state == ed::State::Armed || capture.state == ed::State::Capturing) {
                pid = capture.pid;
                generation = capture.generation;
                incarnation = capture.incarnation;
            }
        }
        ProcessSnapshot process{};
        const bool targetExited = pid &&
            (!SchedulerSnapshotProcess(uint16_t(pid), &process) || process.groupIncarnation != incarnation ||
             (process.state == ProcessState::Terminated && !process.threadCount));
        bool write = false;
        {
            nvdrm::ExecCaptureGuard lock;
            if (targetExited && capture.generation == generation &&
                (capture.state == ed::State::Armed || capture.state == ed::State::Capturing)) {
                capture.truncated = true;
                capture.drain_us = nvdrm::g_execCaptureOps.now_us();
                capture.state = ed::State::Draining;
                __atomic_store_n(&nvdrm::g_execCapturePid, 0, __ATOMIC_RELEASE);
            }
            if (capture.state == ed::State::Draining &&
                (!capture.pending || nvdrm::g_execCaptureOps.now_us() - capture.drain_us >= kExecDrainUs)) {
                capture.state = ed::State::Writing;
                write = true;
            }
        }
        if (write) {
            ExecDumpOtherEndMaps();
            const int rc = ExecDumpWrite(capture, g_execDumpPath);
            ExecDumpRelease(rc ? ed::State::Failed : ed::State::Done, rc);
        }
        ExecDumpStatus();
        return;
    }
    if (!strcmp(args, "cancel")) {
        bool cancel;
        {
            nvdrm::ExecCaptureGuard lock;
            cancel = ExecDumpBusy(capture.state) && capture.state != ed::State::Writing;
            if (cancel) capture.state = ed::State::Writing; // claim storage until released
        }
        if (cancel) ExecDumpRelease(ed::State::Cancelled, 0);
        ExecDumpStatus(cancel ? nullptr : "no cancellable capture");
        return;
    }
    if (!NvDrmNodeEnabled()) { ExecDumpStatus("renderD130 unavailable"); return; }
    uint32_t pid, jobs, mib = 16;
    char path[nvdump::kMaxPath];
    if (!ExecDumpDecimal(args, pid) || !pid || pid > 0xffffu ||
        !ExecDumpDecimal(args, jobs) || !jobs || jobs > ed::MaxJobs ||
        !nvdump::Token(args, path, sizeof(path)) || !nvdump::PathOk(path)) {
        ExecDumpStatus("expected <pid> <jobs 1..256> <absolute path> [max_mib 1..64]");
        return;
    }
    while (*args == ' ') ++args;
    if (*args && (!ExecDumpDecimal(args, mib) || !mib || mib > 64)) {
        ExecDumpStatus("max_mib must be 1..64");
        return;
    }
    while (*args == ' ') ++args;
    if (*args) { ExecDumpStatus("unexpected arguments"); return; }
    ProcessSnapshot process{};
    if (!SchedulerSnapshotProcess(uint16_t(pid), &process) || process.kernelThread ||
        process.state == ProcessState::Terminated) { ExecDumpStatus("target process unavailable"); return; }

    if (!KMutexTryLock(&g_execDumpArmLock)) { ExecDumpStatus("busy"); return; }
    struct ArmUnlock {
        ~ArmUnlock() { KMutexUnlock(&g_execDumpArmLock); }
    } armUnlock;
    bool alreadyBusy;
    {
        nvdrm::ExecCaptureGuard lock;
        alreadyBusy = ExecDumpBusy(capture.state);
    }
    if (alreadyBusy) { ExecDumpStatus("busy"); return; }

    const uint32_t bytes = mib << 20;
    const uint64_t allocation = bytes + jobs * (sizeof(ed::Job) + nvdrm::kMaxPushes * sizeof(ed::Push) +
                                               nvdrm::kMaxObjects * sizeof(ed::Object)) +
                                2 * ed::MaxMaps * sizeof(ed::Map);
    const uint64_t pages = (allocation + 4095) / 4096;
    auto storage = VmmAllocPages(pages, VMM_WRITABLE | VMM_NO_EXEC, MemTag::KernelData, KernelPid);
    if (!storage) { ExecDumpStatus("capture allocation failed"); return; }
    bool armed = false;
    {
        nvdrm::ExecCaptureGuard lock;
        if (!ExecDumpBusy(capture.state)) {
            const uint64_t generation = capture.generation + 1;
            capture = ed::Capture{};
            capture.generation = generation;
            capture.pid = process.tgid;
            capture.incarnation = process.groupIncarnation;
            capture.target = jobs;
            capture.capacity = bytes;
            auto* ptr = reinterpret_cast<uint8_t*>(storage.raw());
            capture.jobs = reinterpret_cast<ed::Job*>(ptr); ptr += jobs * sizeof(ed::Job);
            capture.pushes = reinterpret_cast<ed::Push*>(ptr); ptr += jobs * nvdrm::kMaxPushes * sizeof(ed::Push);
            capture.objects = reinterpret_cast<ed::Object*>(ptr); ptr += jobs * nvdrm::kMaxObjects * sizeof(ed::Object);
            capture.start = reinterpret_cast<ed::Map*>(ptr); ptr += ed::MaxMaps * sizeof(ed::Map);
            capture.end = reinterpret_cast<ed::Map*>(ptr); ptr += ed::MaxMaps * sizeof(ed::Map);
            capture.words = ptr;
            g_execDumpStorage = storage;
            g_execDumpPages = pages;
            nvdump::CopyPath(g_execDumpPath, path);
            capture.state = ed::State::Armed;
            __atomic_store_n(&nvdrm::g_execCapturePid, capture.pid, __ATOMIC_RELEASE);
            armed = true;
        }
    }
    if (!armed) VmmFreePages(storage, pages);
    ExecDumpStatus(armed ? nullptr : "busy");
}
