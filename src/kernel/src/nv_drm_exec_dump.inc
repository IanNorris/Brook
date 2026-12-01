// Included by nv_drm_core.h after mapping operations. File lock -> capture
// lock is the only nesting. The bridge never holds the capture lock over I/O.
inline nvexec::Capture g_execCapture;
inline uint32_t g_execCapturePid;
struct ExecCaptureOps {
    void (*lock)() = nullptr;
    void (*unlock)() = nullptr;
    uint64_t (*now_us)() = nullptr;
};
inline ExecCaptureOps g_execCaptureOps;
struct ExecCaptureGuard {
    ExecCaptureGuard() { if (g_execCaptureOps.lock) g_execCaptureOps.lock(); }
    ~ExecCaptureGuard() { if (g_execCaptureOps.unlock) g_execCaptureOps.unlock(); }
};

inline void CaptureMaps(File& f, nvexec::Map* out, uint32_t& count) {
    auto& capture = g_execCapture;
    for (uint32_t i = 0; i < f.nmaps; ++i) {
        if (count == nvexec::MaxMaps) { capture.maps_truncated = true; break; }
        const auto& m = f.maps[i];
        const Bo* bo = m.sparse ? nullptr : FindBo(f, m.bo);
        const uint32_t domain = !bo ? nvexec::NoBacking :
                                bo->aper() == Aper::Vram ? nvexec::Video : nvexec::Gart;
        out[count++] = {f.capture_file, m.va, m.range, bo ? bo->size : 0, m.bo_offset,
                        m.bo, domain, m.kind, uint32_t(m.sparse) | (uint32_t(m.split) << 1)};
    }
}

inline uint64_t CaptureExec(File& f, const Channel& channel, const ExecJob& job, uint32_t signals) {
    ExecCaptureGuard guard;
    auto& capture = g_execCapture;
    if (!capture.Accepting() ||
        __atomic_load_n(&g_execCapturePid, __ATOMIC_RELAXED) != f.capture_pid ||
        capture.incarnation != f.capture_incarnation) return 0;

    bool newFile = true, newChannel = true;
    for (uint32_t i = 0; i < capture.njobs; ++i) {
        if (capture.jobs[i].file != f.capture_file) continue;
        newFile = false;
        if (capture.jobs[i].channel == uint32_t(channel.id)) newChannel = false;
    }
    if (newFile) CaptureMaps(f, capture.start, capture.nstart);
    if (newChannel) {
        for (uint32_t i = 0; i < channel.nobj; ++i) {
            const auto& o = channel.obj[i];
            capture.objects[capture.nobjects++] = {f.capture_file, uint32_t(channel.id), o.handle, uint32_t(o.oclass), 0};
        }
    }
    capture.state = nvexec::State::Capturing;
    const uint64_t now = g_execCaptureOps.now_us();
    const uint32_t index = capture.njobs++;
    auto& record = capture.jobs[index];
    record = {f.capture_file, now, 0, 0, f.capture_pid, uint32_t(channel.id), channel.hw, 0,
              capture.npushes, job.npush, job.nwaits, signals};
    auto copy = [&](const Mapping& m, uint64_t delta, uint64_t bytes, uint8_t* dst) -> nvexec::Span {
        const Bo* bo = FindBo(f, m.bo);
        if (!bo) return {0, nvexec::Unmapped};
        if (bo->aper() == Aper::Vram) return {0, nvexec::Vram};
        if (m.bo_offset > bo->size || delta > bo->size - m.bo_offset ||
            bytes > bo->size - m.bo_offset - delta || !f.be->capture_read)
            return {0, nvexec::Unreadable};
        if (dst && !f.be->capture_read(f.be->ctx, bo->backing, m.bo_offset + delta, bytes, dst))
            return {0, nvexec::Unreadable};
        return {bytes, nvexec::Captured};
    };
    for (uint32_t i = 0; i < job.npush; ++i) {
        const auto& push = job.push[i];
        auto& entry = capture.pushes[capture.npushes++];
        entry = {push.va, 0, push.va_len, push.flags, nvexec::Budget, 0};
        if (capture.truncated) continue;
        const bool room = capture.Reserve(push.va_len);
        // Always classify VRAM and holes, even if this push would exceed the byte budget.
        entry.reason = nvexec::CopyPush(f.maps, f.nmaps, push.va, push.va_len,
                                         room ? capture.words + capture.bytes : nullptr, copy);
        if (entry.reason != nvexec::Captured) continue;
        if (!room) {
            entry.reason = nvexec::Budget;
            capture.truncated = true;
            continue;
        }
        entry.words_offset = capture.bytes;
        capture.bytes += push.va_len;
    }
    bool turing = false;
    for (uint32_t i = 0; i < channel.nobj; ++i)
        turing |= channel.obj[i].oclass == 0xc597; // TU104 graphics class
    if (turing && capture.descriptors && !capture.descriptors_truncated) {
        // Collisions only lose deduplication. Every recorded value remains
        // keyed by its own job and address in the stream.
        uint32_t recent[128]{};
        nvexec::ScanDescriptorCalls(capture.pushes + record.first_push, record.push_count,
                                    capture.words, [&](uint64_t va) {
            auto& previous = recent[((va >> 3) ^ (va >> 15)) % 128];
            if (previous && capture.descriptors[previous - 1].va == va) return true;
            if (capture.ndescriptors == nvexec::MaxDescriptors) {
                capture.descriptors_truncated = true;
                return false;
            }
            auto& desc = capture.descriptors[capture.ndescriptors++];
            desc = {va, 0, index, nvexec::InvalidLength};
            if (va && !(va & 7))
                desc.reason = nvexec::CopyPush(f.maps, f.nmaps, va, sizeof(desc.value),
                    reinterpret_cast<uint8_t*>(&desc.value), copy);
            if (desc.reason != nvexec::Captured) desc.value = 0;
            previous = capture.ndescriptors;
            return true;
        });
    }
    ++capture.pending;
    if (capture.bytes == capture.capacity && capture.njobs < capture.target)
        capture.truncated = true;
    if (capture.truncated || capture.njobs == capture.target) {
        CaptureMaps(f, capture.end, capture.nend);
        capture.end_file = f.capture_file;
        capture.Drain(now);
        __atomic_store_n(&g_execCapturePid, 0, __ATOMIC_RELEASE);
    }
    return capture.Cookie(index);
}

inline void CaptureSubmit(uint64_t cookie, uint32_t sequence) {
    ExecCaptureGuard guard;
    if (auto* job = g_execCapture.Lookup(cookie)) {
        job->sequence = sequence;
        job->submitted_us = g_execCaptureOps.now_us();
    }
}
inline void CaptureFinish(uint64_t cookie, bool completed) {
    ExecCaptureGuard guard;
    if (auto* job = g_execCapture.Lookup(cookie)) {
        if (completed) job->completed_us = g_execCaptureOps.now_us();
        --g_execCapture.pending;
    }
}
