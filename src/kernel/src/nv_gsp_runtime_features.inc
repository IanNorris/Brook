// Included in the NVIDIA policy implementation. The runtime policy lock
// covers preflight, journal publication and checked policy readback.
namespace {
enum class RuntimeOption { Invalid, Hold, Cap, Stats, FrameUnlock, ImportCache, Standby, StandbyMinutes,
                            GlassPriority, GlassLight, Count };

RuntimeOption RuntimeOptionFor(features::LiveControl control) {
    using features::LiveControl;
    switch (control) {
    case LiveControl::NvidiaPerfHold: return RuntimeOption::Hold;
    case LiveControl::NvidiaHoldLimit: return RuntimeOption::Cap;
    case LiveControl::NvidiaGpuStats: return RuntimeOption::Stats;
    case LiveControl::NvidiaAuxFrameUnlock: return RuntimeOption::FrameUnlock;
    case LiveControl::NvidiaGlassImportCache: return RuntimeOption::ImportCache;
    case LiveControl::NvidiaDisplayStandby: return RuntimeOption::Standby;
    case LiveControl::NvidiaDisplayStandbyMinutes: return RuntimeOption::StandbyMinutes;
    case LiveControl::NvidiaGlassPriority: return RuntimeOption::GlassPriority;
    case LiveControl::NvidiaGlassLightPresent: return RuntimeOption::GlassLight;
    case LiveControl::None: break;
    }
    return RuntimeOption::Invalid;
}

RuntimeOption RuntimeOptionFor(unsigned index) {
    return index < features::kFlagCount
        ? RuntimeOptionFor(features::kFlags[index].control) : RuntimeOption::Invalid;
}

bool RuntimeOptionSupported(RuntimeOption option) {
    if (option == RuntimeOption::FrameUnlock || option == RuntimeOption::ImportCache ||
        option == RuntimeOption::GlassPriority || option == RuntimeOption::GlassLight)
        return NvGspAuxRuntimeSupported();
#if defined(BROOK_NV_DISPLAY)
    if (option == RuntimeOption::Standby || option == RuntimeOption::StandbyMinutes)
        return NvDispStandbySupported();
#else
    if (option == RuntimeOption::Standby || option == RuntimeOption::StandbyMinutes) return false;
#endif
    return option != RuntimeOption::Invalid;
}

struct RuntimePolicyLock {
    const bool acquired = !__atomic_exchange_n(&g_busy, 1u, __ATOMIC_ACQUIRE);
    ~RuntimePolicyLock() {
        if (acquired) __atomic_store_n(&g_busy, 0u, __ATOMIC_RELEASE);
    }
};

unsigned ReadRuntimeOption(RuntimeOption option) {
    switch (option) {
    case RuntimeOption::Hold: return unsigned(g_perfHold.mode());
    case RuntimeOption::Cap: return g_perfHold.MaxHoldS() / 60;
    case RuntimeOption::Stats: return nvgpustats::g_stats.Enabled();
    // The policy, not RM's readback: a refused live change still governs the
    // next Glass channel (`nv-gsp glass priority status` shows both).
    case RuntimeOption::GlassPriority: return __atomic_load_n(&g_nvGlassPriority, __ATOMIC_ACQUIRE);
#if defined(BROOK_NV_DISPLAY)
    case RuntimeOption::GlassLight: return DesktopPresentLightEnabled();
    case RuntimeOption::FrameUnlock: return NvAuxSharedLock()->FrameUnlocked();
    case RuntimeOption::ImportCache: return NvAuxSharedLock()->ImportCacheEnabled();
    case RuntimeOption::Standby: return NvDispStandbyEnabled();
    case RuntimeOption::StandbyMinutes: return NvDispStandbyMinutes();
#endif
    case RuntimeOption::Invalid:
    case RuntimeOption::Count:
#if !defined(BROOK_NV_DISPLAY)
    case RuntimeOption::FrameUnlock:
    case RuntimeOption::ImportCache:
    case RuntimeOption::Standby:
    case RuntimeOption::StandbyMinutes:
    case RuntimeOption::GlassLight:
#endif
        return 0;
    }
    return 0;
}

unsigned RuntimeValue(RuntimeOption option, features::Text value) {
    using namespace features;
    switch (option) {
    case RuntimeOption::Hold:
        if (!value.data) return unsigned(g_imagePerfHold.mode);
        if (Matches(value, "busy")) return unsigned(nvperfhold::Mode::Busy);
        return unsigned(Matches(value, "display") ? nvperfhold::Mode::Display : nvperfhold::Mode::Off);
    case RuntimeOption::Cap: return value.data ? FeatureNumber(value) : g_imagePerfHold.cap_min;
    case RuntimeOption::Stats: return value.data ? Matches(value, "on") : g_imageGpuStats;
    case RuntimeOption::FrameUnlock:
        return ResolveBootSwitch(value, Matches(BootFeatureTrial2cRuntimeDefault("nv-aux-frame-unlock"), "on"));
#if defined(BROOK_NV_DISPLAY)
    case RuntimeOption::ImportCache: return ResolveBootSwitch(value, NvAuxSharedLock()->ImageImportCache());
    case RuntimeOption::Standby: return ResolveBootSwitch(value, NvDispStandbyImageDefault());
#endif
    case RuntimeOption::StandbyMinutes: return value.data ? FeatureNumber(value) : 10;
    case RuntimeOption::GlassPriority: return ResolveBootSwitch(value, g_nvGlassImagePriority);
    case RuntimeOption::GlassLight: return ResolveBootSwitch(value, true);   // default on (20 Dec, T37)
    case RuntimeOption::Invalid:
    case RuntimeOption::Count:
#if !defined(BROOK_NV_DISPLAY)
    case RuntimeOption::ImportCache:
    case RuntimeOption::Standby:
#endif
        return 0;
    }
    return 0;
}

void FormatRuntimeOption(RuntimeOption option, unsigned value, char (&out)[NvRuntimeFeatureValueSize]) {
    if (option == RuntimeOption::Hold) strcpy(out, nvperfhold::ModeName(nvperfhold::Mode(value)));
    else if (option == RuntimeOption::Stats || option == RuntimeOption::FrameUnlock ||
             option == RuntimeOption::ImportCache || option == RuntimeOption::Standby ||
             option == RuntimeOption::GlassPriority || option == RuntimeOption::GlassLight) strcpy(out, value ? "on" : "off");
    else if (option == RuntimeOption::Cap || option == RuntimeOption::StandbyMinutes) {
        unsigned digits = value >= 100 ? 3 : value >= 10 ? 2 : 1;
        out[digits] = '\0';
        while (digits) {
            out[--digits] = char('0' + value % 10);
            value /= 10;
        }
    }
}

void WriteRuntimeOption(RuntimeOption option, unsigned value) {
    switch (option) {
    case RuntimeOption::Hold: PerfHoldSet(nvperfhold::Mode(value)); break;
    case RuntimeOption::Cap: g_perfHold.SetMaxHoldS(uint64_t(value) * 60); break;
    case RuntimeOption::Stats: NvdSetGpuStats(value != 0); break;
    // Stores the policy, then tries the live group; never fails (see ReadRuntimeOption).
    case RuntimeOption::GlassPriority: GlassPrioritySet(value != 0); break;
#if defined(BROOK_NV_DISPLAY)
    case RuntimeOption::GlassLight: DesktopPresentLightSet(value != 0); break;
    case RuntimeOption::FrameUnlock: NvAuxSharedLock()->SetFrameUnlocked(value != 0); break;
    case RuntimeOption::ImportCache: NvAuxSharedLock()->SetImportCache(value != 0); break;
    case RuntimeOption::Standby: NvDispStandbySetEnabled(value != 0); break;
    case RuntimeOption::StandbyMinutes: NvDispStandbySetMinutes(value); break;
#else
    case RuntimeOption::FrameUnlock:
    case RuntimeOption::ImportCache:
    case RuntimeOption::Standby:
    case RuntimeOption::StandbyMinutes:
    case RuntimeOption::GlassLight:
#endif
    case RuntimeOption::Count:
    case RuntimeOption::Invalid: break;
    }
}

}

bool NvGspAuxRuntimeSupported() {
#if defined(BROOK_NV_DISPLAY)
    return NvDrmNodeEnabled() && NvDispGlassBootProvisioned() && NvDispGlassBootEnabled() && !NvDispRmBoot();
#else
    return false;
#endif
}

int NvGspAuxRuntimeControl(features::LiveControl control, const bool* request, bool& effective) {
    if (!features::NvidiaAuxLiveControl(control)) return -22;
    if (!NvGspAuxRuntimeSupported()) return -19;
    const RuntimePolicyLock lock;
    if (!lock.acquired) return -16;
    if (!g_rmRunning || g_finiDone) return -19;
    const auto option = RuntimeOptionFor(control);
    if (request) WriteRuntimeOption(option, *request);
    effective = ReadRuntimeOption(option) != 0;
    return !request || effective == *request ? 0 : -5;
}

int NvGspRuntimeFeatureRead(unsigned index, char (&out)[NvRuntimeFeatureValueSize]) {
    const auto option = RuntimeOptionFor(index);
    if (!RuntimeOptionSupported(option) || !NvDrmNodeEnabled()) return -19;
    const RuntimePolicyLock lock;
    if (!lock.acquired) return -16;
    if (!g_rmRunning || g_finiDone) return -19;
    FormatRuntimeOption(option, ReadRuntimeOption(option), out);
    return 0;
}

int NvGspRuntimeFeaturesApply(const NvRuntimeFeatureEdit* edits, unsigned count,
                              NvRuntimeFeatureCommit commit, void* context) {
    using namespace features;
    struct Change { RuntimeOption option; unsigned before, after; };
    Change changes[unsigned(RuntimeOption::Count) - 1]{};
    if (!count || count > sizeof(changes) / sizeof(changes[0])) return -22;
    if (!NvDrmNodeEnabled()) return -19;
    const RuntimePolicyLock lock;
    if (!lock.acquired) return -16;
    if (!g_rmRunning || g_finiDone) return -19;

    unsigned seen = 0;
    for (unsigned i = 0; i < count; ++i) {
        const auto& edit = edits[i];
        const auto option = RuntimeOptionFor(edit.index);
        if (option == RuntimeOption::Invalid) return -22;
        if (!RuntimeOptionSupported(option)) return -19;
        const unsigned bit = 1u << unsigned(option);
        if (seen & bit) return -22;
        seen |= bit;
        const Text requested{edit.value, edit.length};
        if (requested.data && !ValidateValue(kFlags[edit.index], requested)) return -22;
        const auto current = ReadRuntimeOption(option);
        if (edit.expected) {
            char currentText[NvRuntimeFeatureValueSize]{};
            FormatRuntimeOption(option, current, currentText);
            if (strcmp(edit.expected, currentText)) return -116;
        }
        changes[i] = {option, current, RuntimeValue(option, requested)};
    }
    for (unsigned i = 0; i < count; ++i) {
        const auto& change = changes[i];
        if (change.option == RuntimeOption::Hold && change.before != change.after &&
            !EnsurePerfHoldThread(nvperfhold::Mode(change.after))) return -12;
    }

    // The policy lock covers preflight, durable publication and readback.
    // None of the preflighted setters can fail after the commit.
    if (const int result = commit(context)) return result;
    for (unsigned i = 0; i < count; ++i) {
        const auto& change = changes[i];
        if (change.before == change.after) continue;
        WriteRuntimeOption(change.option, change.after);
    }
    for (unsigned i = 0; i < count; ++i) {
        const auto& change = changes[i];
        if (ReadRuntimeOption(change.option) != change.after) return -5;
        if (change.before == change.after) continue;
        char before[NvRuntimeFeatureValueSize]{}, after[NvRuntimeFeatureValueSize]{};
        FormatRuntimeOption(change.option, change.before, before);
        FormatRuntimeOption(change.option, change.after, after);
        KPrintf("features: runtime %s %s -> %s\n", kFlags[edits[i].index].name, before, after);
    }
    return 0;
}
