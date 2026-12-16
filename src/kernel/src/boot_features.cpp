#include "boot_features.h"

#include "../../shared/boot_protocol/boot_protocol.h"
#include "../../shared/update/stick_set.h"
#include "../../shared/update/feature_flag_boot.h"
#include "../../shared/update/feature_flag_trial2c.h"
#include "apic.h"
#include "boot_stick.h"
#include "ext2_vfs.h"
#include "intel_bdw_scanout.h"
#include "kprintf.h"
#include "monocypher-ed25519.h"
#include "nv_drm.h"
#include "nv_disp_live.h"
#include "nv_gsp_live.h"
#include "process.h"
#include "scheduler.h"
#include "shell_service.h"
#include "spinlock.h"
#include "stall_watch.h"
#include "usb_system.h"
#include "string.h"
#include "vfs.h"

namespace brook {
namespace {
BootFeatureFiles g_files{};
uint8_t g_esp[16]{};
bool g_present = false;
uint8_t g_signer[32]{};
bool g_hasSigner = false;
bool g_trialXwaylandDri3 = false;
bool g_extraScanoutTrial = false;
bool g_directScanoutTrial = false;
features::Trial2cPreset g_trial2c = features::Trial2cPreset::None;
#if defined(BROOK_NV_GSP) && defined(BROOK_RTX_PAIRING_RUNTIME) && !defined(BROOK_RTX_PAIRING_INERT_FIXTURE)
bool g_trial2cBoot = false;
bool g_trial2cConfirmedAttended = false;
bool g_trial2cManagedRoot = false;
uint32_t g_trial2cRawSet = 0;
uint32_t g_trial2cRawTrial = 0;
bool g_trial2cLoaderFeatures = false;
#endif
features::Config g_effective{};
features::Journal g_attempt{};
features::AdmissionMask g_applied{};
SpinLock g_statusLock{};
BootFeatureStatus g_status{};
char g_proposalValues[features::kPayloadMax];
features::Text g_requested[features::kFlagCount];

template<size_t N> void CopyText(char (&out)[N], features::Text text) {
    const auto count = text.size < N ? text.size : N - 1;
    if (count) memcpy(out, text.data, count);
    out[count] = 0;
}

template<size_t N> void CopyText(char (&out)[N], const char* value) {
    CopyText(out, value ? features::Text{value, features::Length(value)} : features::Text{});
}

void SetProposalStatus(const features::Config& proposal) {
    g_status.proposalRequestedAt = proposal.requestedAt;
    g_status.proposalOrigin = proposal.origin;
    for (unsigned i = 0; i < sizeof(g_status.proposalActor); ++i)
        g_status.proposalActor[i] = i < proposal.actor.size ? proposal.actor.data[i] : '\0';
    unsigned used = 0;
    for (unsigned i = 0; i < features::kFlagCount; ++i) {
        const auto item = proposal.saved[i];
        g_requested[i] = {};
        if (!item.data) continue;
        if (item.size) memcpy(g_proposalValues + used, item.data, item.size);
        g_requested[i] = {g_proposalValues + used, item.size};
        used += item.size;
    }
}


void KeepHealthyBoot(void*) {
    using namespace features;
    const auto requested = RequestedAdmissions(g_effective);
    const auto appliedRecord = Identify(g_effective);
    for (;;) {
        const auto now = ApicTickCount();
        if (now < kKeepAfterMs) {
            SchedulerSleepMs(static_cast<uint32_t>(kKeepAfterMs - now));
            continue;
        }
        const BootHealth health{now, ShellServiceTaskbarReady(), false};
        if (!health.desktopReady) {
            SchedulerSleepMs(1000);
            continue;
        }
        const auto applied = BootFeaturesStatus().applied;
        if (!TrialReadyToKeep(requested, applied, health)) {
            KPrintf("features: trial not kept; pending consumer admissions:");
            for (BrookUpdateSize i = 0; i < features::kFlagCount; ++i)
                if (requested.Test(i) && !applied.Test(i)) KPrintf(" %s", features::kFlags[i].name);
            KPrintf("\n");
            return;
        }
        auto kept = g_attempt.trial;
        if (!Keep(kept, appliedRecord, g_attempt.trial.attempt, health)) return;
        const int result = BootStickCommitFeatureKeep(g_attempt, kept, g_effective.origin);
        if (result == -16) {
            SchedulerSleepMs(1000);
            continue;
        }
        if (result) {
            KPrintf("features: trial Keep failed (%d)\n", result);
        } else {
            KPrintf("features: kept generation=%lu uptime_ms=%lu\n",
                    static_cast<unsigned long>(kept.good.generation), static_cast<unsigned long>(now));
        }
        return;
    }
}


int Hex(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    return -1;
}

bool ReadSigner(uint8_t (&key)[32]) {
    auto* file = VfsOpen("/etc/rtx-update-signer", VFS_O_STREAM);
    if (!file) return false;
    char text[66]{};
    uint64_t offset = 0;
    const auto bytes = VfsRead(file, text, sizeof(text), &offset);
    VfsRelease(file);
    if (bytes != 64 && !(bytes == 65 && text[64] == '\n')) return false;
    for (unsigned i = 0; i < sizeof(key); ++i) {
        const int hi = Hex(text[2 * i]), lo = Hex(text[2 * i + 1]);
        if (hi < 0 || lo < 0) return false;
        key[i] = uint8_t(16 * hi + lo);
    }
    return true;
}

bool VerifySigner(void* key, const uint8_t* bytes, size_t length, const uint8_t* signature) {
    return crypto_ed25519_check_strict(signature, static_cast<uint8_t*>(key), bytes, length) == 0;
}
#if defined(BROOK_NV_GSP)
enum class ImageMarker { Missing, Invalid, Unit };

ImageMarker ReadImageMarker(const char* path, char* selector = nullptr)
{
    auto* marker = VfsOpen(path, VFS_O_STREAM);
    if (!marker) return ImageMarker::Missing;
    char bytes[3];
    uint64_t offset = 0;
    const auto count = VfsRead(marker, bytes, sizeof(bytes), &offset);
    VfsClose(marker);
    if (!selector) return features::UnitMarkerBytes(bytes, count) ? ImageMarker::Unit : ImageMarker::Invalid;
    if (count != 2 || bytes[1] != '\n') return ImageMarker::Invalid;
    *selector = bytes[0];
    return selector || bytes[0] == '1' ? ImageMarker::Unit : ImageMarker::Invalid;
}
#endif

#if defined(BROOK_NV_GSP) && defined(BROOK_RTX_PAIRING_RUNTIME) && !defined(BROOK_RTX_PAIRING_INERT_FIXTURE)
const char* MarkerLabel(ImageMarker marker)
{
    switch (marker) {
    case ImageMarker::Missing: return "missing";
    case ImageMarker::Invalid: return "invalid";
    case ImageMarker::Unit: return "match";
    }
    return "invalid";
}

void LogTrial2cGate(ImageMarker preset, ImageMarker coexistence)
{
    KPrintf("features: Trial 2c gate volume=%u raw_set=0x%x trial=%u scoped=%u "
            "preset=%s coexistence=%s loader_features=%u safe=%u active=%u arm=%s\n",
            unsigned(g_status.hasEsp), g_trial2cRawSet, g_trial2cRawTrial,
            unsigned(g_trial2cBoot), MarkerLabel(preset), MarkerLabel(coexistence),
            unsigned(g_trial2cLoaderFeatures), unsigned(g_status.safe),
            unsigned(g_trial2c != features::Trial2cPreset::None && !g_status.safe),
            features::Trial2cPresetLabel(g_trial2c));
}
#endif
} // namespace

void BootFeaturesCapture(const BootProtocol* protocol) {
#if defined(BROOK_NV_GSP) && defined(BROOK_RTX_PAIRING_RUNTIME) && !defined(BROOK_RTX_PAIRING_INERT_FIXTURE)
    if (BootHasBootStick(protocol)) {
        g_trial2cRawSet = protocol->bootStick.set;
        g_trial2cRawTrial = protocol->bootStick.trial;
        g_trial2cLoaderFeatures = (protocol->timing.flags & BootTimingFeatureFiles) != 0;
    }
    g_trial2cBoot = features::Trial2cBootScope(protocol);
    g_trial2cManagedRoot = features::Trial2cManagedRootScope(protocol);
    g_trial2cConfirmedAttended = features::Trial2cConfirmedAttendedScope(protocol,
        features::Trial2cPreset::AttendedFour);
#endif
    if (!BootHasBootStick(protocol) || protocol->bootStick.volumeValid != 1) return;
    for (unsigned i = 0; i < sizeof(g_esp); ++i) {
        g_esp[i] = protocol->bootStick.partitionGuid[i];
        g_status.esp[i] = g_esp[i];
    }
    g_status.hasEsp = true;
    g_status.safe = BootFeatureSafeRequested(protocol);
    // The loader only hands over feature files when it selected the catalog's
    // active entry. Fallback catalog boots keep their own image defaults.
    g_status.rootStick = protocol->bootStick.set == BROOK_STICK_ROOT ||
        (protocol->bootStick.set == 4 && BootHasFeatureFiles(protocol));
    if (!BootHasFeatureFiles(protocol)) return;
    g_files = protocol->featureFiles;
    g_present = true;
}

void BootFeaturesInspect() {
#if defined(BROOK_NV_GSP)
    g_trialXwaylandDri3 = ReadImageMarker("/etc/rtx-trial-xwayland-dri3") == ImageMarker::Unit;
    const auto extraScanout = ReadImageMarker(features::kExtraScanoutTrialMarker);
    g_extraScanoutTrial = extraScanout == ImageMarker::Unit;
    if (extraScanout != ImageMarker::Missing)
        KPrintf("features: extra scanout trial marker %s\n", g_extraScanoutTrial ? "admitted" : "ignored (invalid)");
#endif
#if defined(BROOK_NV_GSP) && defined(BROOK_RTX_PAIRING_RUNTIME) && !defined(BROOK_RTX_PAIRING_INERT_FIXTURE)
    const auto coexistence = ReadImageMarker("/etc/paired-helper-coexistence");
    char selector = 0;
    auto preset = ReadImageMarker("/etc/rtx-trial2c-bg3-defaults", &selector);
    const auto arm = features::DecodeTrial2cPreset(selector);
    if (preset == ImageMarker::Unit && arm == features::Trial2cPreset::None) preset = ImageMarker::Invalid;
    g_trial2cBoot |= g_trial2cConfirmedAttended && arm == features::Trial2cPreset::AttendedFour;
    g_trial2c = g_trial2cBoot && coexistence == ImageMarker::Unit && preset == ImageMarker::Unit
        ? arm : features::Trial2cPreset::None;
    const auto direct = ReadImageMarker(features::kDirectScanoutTrialMarker);
    const auto finishTrial = [&] {
        LogTrial2cGate(preset, coexistence);
        g_directScanoutTrial = features::DirectScanoutTrialEligible(g_effective, g_trial2c, g_status.safe,
            g_trial2cManagedRoot, g_extraScanoutTrial, direct == ImageMarker::Unit);
        if (direct != ImageMarker::Missing) {
            const auto value = BootFeatureOverride(features::kDirectScanoutTrialFlag, features::Platform::Nvidia);
            KPrintf("features: direct scanout trial marker=%s managed_root=%u image_default=%u effective=%u\n",
                    MarkerLabel(direct), unsigned(g_trial2cManagedRoot), unsigned(g_directScanoutTrial),
                    unsigned(features::Matches(value, "on")));
        }
    };
#else
    const auto finishTrial = [] {};
#endif
    g_hasSigner = ReadSigner(g_signer);
    g_status.signedRequests = g_hasSigner;
    if (!g_present) {
        finishTrial();
        return;
    }
    g_status.safe = g_status.safe || g_files.safe != 0;
    if (g_status.safe) {
        finishTrial();
        KPrintf("features: safe boot requested; using image defaults\n");
        return;
    }
    const auto inspected = features::InspectBootFiles(g_files, g_esp,
        g_hasSigner ? VerifySigner : nullptr, g_signer);
    KPrintf("features: journal=%lu known_good=%lu proposal=%lu phase=%u\n",
        static_cast<unsigned long>(inspected.journal.revision),
        static_cast<unsigned long>(inspected.good.generation),
        static_cast<unsigned long>(inspected.proposal.generation),
        static_cast<unsigned>(inspected.journal.trial.phase));
    const bool committed = (g_files.flags & BootFeatureAttemptCommitted) != 0;
    g_effective = inspected.Selected(committed);
    g_status.journal = inspected.journal;
    g_status.selected = g_effective;
    g_status.safe = inspected.safe;
    g_status.localChanges = g_status.rootStick && !g_status.safe && !g_effective.unrecognized;
    if (g_effective.unrecognized)
        KPrintf("features: kept generation contains %u unrecognized overrides; edits disabled\n",
                g_effective.unrecognized);
    if (inspected.proposal.unrecognized &&
        (inspected.journal.trial.phase == features::TrialPhase::Pending ||
         inspected.journal.trial.phase == features::TrialPhase::Booting))
        KPrintf("features: trial skipped; proposal contains %u unrecognized overrides\n",
                inspected.proposal.unrecognized);
    if (inspected.proposal.generation) SetProposalStatus(inspected.proposal);
    if (committed && inspected.journal.trial.phase == features::TrialPhase::Booting &&
        inspected.proposal.generation && g_effective.generation == inspected.proposal.generation)
        g_attempt = inspected.journal;
    KPrintf("features: selected=%lu\n", static_cast<unsigned long>(g_effective.generation));
    finishTrial();
}
bool BootFeatureXwaylandDri3Requested()
{
    if (g_status.safe) return false;
    const auto override = BootFeatureOverride("nv-xwayland-dri3", features::Platform::Nvidia);
    return features::ResolveBootSwitch(override, g_trialXwaylandDri3);
}

features::Text BootFeatureOverride(const char* name, features::Platform platform) {
    return features::Trial2cBootValue(g_effective, name, platform, features::Phase::Boot, g_trial2c, g_status.safe,
                                      g_extraScanoutTrial, g_directScanoutTrial);
}
features::Text BootFeatureRuntimeInitial(const char* name, features::Platform platform) {
    return features::Trial2cBootValue(g_effective, name, platform, features::Phase::Runtime, g_trial2c, g_status.safe,
                                      g_extraScanoutTrial);
}
features::Text BootFeatureTrial2cRuntimeDefault(const char* name)
{
    return features::Trial2cImageDefault(name, features::Platform::Nvidia, features::Phase::Runtime,
                                         g_status.safe ? features::Trial2cPreset::None : g_trial2c);
}
bool BootVerifyRtxUpdateSignature(const uint8_t* bytes, size_t length, const uint8_t* signature) {
    return g_hasSigner && VerifySigner(g_signer, bytes, length, signature);
}

bool BootFeatureVerifyRemote(features::Record record, const uint8_t esp[16], features::Config& config) {
    return g_hasSigner && features::ParseRecord(record, esp, VerifySigner, g_signer, config) == features::Error::None;
}

int BootFeaturesReadHistory(uint64_t index, BootFeatureHistoryPage& page) {
    using namespace features;
    page = {};
    if (!BootFeaturesStatus().hasEsp) return -19;
    const int result = BootStickReadFeatureHistory(index, page.bytes, page.index, page.count);
    if (result) return result;
    page.entry = DecodeHistory({page.bytes, sizeof(page.bytes)});
    if (!page.entry.outcome.revision) return -74;
    const auto parse = [](Record record, Config& config) {
        return ParseLocalRecord(record, g_esp, config, UnknownKeys::KeepKnown) == Error::None ||
            (g_hasSigner &&
             ParseRecord(record, g_esp, VerifySigner, g_signer, config, UnknownKeys::KeepKnown) == Error::None);
    };
    if (page.entry.beforeKnown) {
        page.beforeAvailable = !page.entry.before.generation ||
            (parse(page.entry.beforeRecord, page.before) && Same(Identify(page.before), page.entry.before));
    }
    page.proposedAvailable = parse(page.entry.proposedRecord, page.proposed) &&
        Same(Identify(page.proposed), page.entry.outcome.trial.proposal);
    return 0;
}

void BootFeatureApplied(const char* name) {
    if (!g_effective.generation) return;
    const auto index = features::Lookup({name, features::Length(name)});
    if (index != features::kFlagCount && g_effective.saved[index].data)
        g_applied.AtomicSet(index);
}

void BootFeaturesStartKeepWorker() {
    if (!g_attempt.revision) return;
    if (auto* thread = KernelThreadCreate("feature_keep", KeepHealthyBoot, nullptr))
        SchedulerAddProcess(thread);
    else
        KPuts("features: unable to start trial health worker\n");
}
BootFeatureStatus BootFeaturesStatus() {
    SpinLockAcquire(&g_statusLock);
    auto status = g_status;
    SpinLockRelease(&g_statusLock);
    status.applied = g_applied.AtomicLoad();
    if (BootFeatureOverride("ext2-writeback-mib").data && Ext2BootWritebackAdmitted()) {
        const auto i = features::Lookup({"ext2-writeback-mib", sizeof("ext2-writeback-mib") - 1});
        status.applied.Set(i);
    }
    return status;
}

void BootFeatureDescribe(const BootFeatureStatus& status, unsigned index, BrookFeatureRow& row) {
    using namespace features;
    const auto& flag = kFlags[index];
    static_assert(unsigned(Kind::Programs) == BROOK_FEATURE_PROGRAMS);
    static_assert(unsigned(Phase::Runtime) == BROOK_FEATURE_RUNTIME);
    static_assert(unsigned(ApplyKind::Unavailable) == BROOK_FEATURE_UNAVAILABLE);
    row = {};
    row.revision = status.journal.revision;
    row.index = index;
    row.kind = unsigned(flag.kind);
    row.storage = unsigned(flag.phase);
    row.application = unsigned(flag.application);
    row.limit = flag.limit;
    CopyText(row.name, flag.name);
    CopyText(row.description, flag.description);
    CopyText(row.choices, flag.choices);
    CopyText(row.process, flag.process);
    CopyText(row.registry_default, Default(flag, false));
    CopyText(row.rtx_default, Default(flag, true));
    const bool nvidia = NvDrmNodeEnabled();
    bool supported = Supports(flag, nvidia, BdwGopObserveRead().inventory);
    if (NvidiaAuxLiveControl(flag.control))
        supported = supported && NvGspAuxRuntimeSupported();
    if (!strcmp(flag.name, "nv-glass")) {
#if defined(BROOK_NV_DISPLAY)
        supported = nvidia && NvDispGlassBootProvisioned();
#else
        supported = false;
#endif
    }
    if (!strcmp(flag.name, "nv-dp-idle")) {
#if defined(BROOK_NV_DISPLAY) && !defined(BROOK_HOST_TEST)
        supported = supported && NvDispDpWatchOwnsAux(3);
#else
        supported = false;
#endif
    }
    bool enabledImageSwitch = false;
    bool hasImageSwitch = false;
    if (!strcmp(flag.name, "usb-uas")) {
        supported = UsbSystemUasImageDefault(enabledImageSwitch);
        hasImageSwitch = supported;
    } else if (supported && g_trialXwaylandDri3 && !strcmp(flag.name, "nv-xwayland-dri3")) {
        enabledImageSwitch = !status.safe;
        hasImageSwitch = true;
    }
#if defined(BROOK_NV_DISPLAY)
    else if (supported && flag.platform == Platform::Nvidia) {
        hasImageSwitch = NvDispFeatureImageDefault(flag.name, enabledImageSwitch);
    }
#endif
    if (supported) row.flags |= BROOK_FEATURE_SUPPORTED;
#if defined(BROOK_NV_DISPLAY) && !defined(BROOK_HOST_TEST)
    if (supported && BootFeatureGlassControl(index)) row.flags |= BROOK_FEATURE_GLASS_KEEP_CAPABLE;
#endif
    const auto trialImage = Trial2cImageDefault(flag.name, nvidia ? Platform::Nvidia : Platform::Any,
                                               flag.phase, supported && !status.safe ? g_trial2c : Trial2cPreset::None,
                                               supported && !status.safe && g_extraScanoutTrial,
                                               supported && !status.safe && g_directScanoutTrial);
    if (trialImage.data) {
        CopyText(row.image_default, trialImage);
        row.flags |= BROOK_FEATURE_IMAGE_DEFAULT;
    } else if (hasImageSwitch) {
        CopyText(row.image_default, enabledImageSwitch ? "on" : "off");
        row.flags |= BROOK_FEATURE_IMAGE_DEFAULT;
    } else if (flag.fixedImageDefault) {
        CopyText(row.image_default, Default(flag, false));
        row.flags |= BROOK_FEATURE_IMAGE_DEFAULT;
    } else if (flag.imagePolicy == Flag::ImagePolicy::LockWatchMarker) {
        bool enabled = false;
        if (StallWatchLockWatchImageDefault(enabled)) {
            CopyText(row.image_default, enabled ? "on" : "off");
            row.flags |= BROOK_FEATURE_IMAGE_DEFAULT;
        }
    } else if (supported && flag.platform == Platform::Nvidia &&
               NvGspFeatureImageDefault(index, row.image_default, sizeof(row.image_default))) {
        row.flags |= BROOK_FEATURE_IMAGE_DEFAULT;
    }
    const auto phase = status.journal.trial.phase;
    const bool pending = phase == TrialPhase::Pending || phase == TrialPhase::Booting;
    SpinLockAcquire(&g_statusLock);
    if (g_status.journal.revision != status.journal.revision) {
        // A concurrent publish invalidates this descriptor, never pair a new
        // request with the old revision supplied to the confirmation path.
        row.revision = g_status.journal.revision;
        SpinLockRelease(&g_statusLock);
        return;
    }
    const auto requested = pending ? g_requested[index] : BootFeatureSaved(status, index);
    if (requested.data) {
        row.flags |= BROOK_FEATURE_REQUESTED;
        CopyText(row.requested, requested);
    }
    SpinLockRelease(&g_statusLock);
    const auto bootValue = status.selected.saved[index];
    if (status.applied.Test(index)) row.flags |= BROOK_FEATURE_ADMITTED;
    if (flag.application == ApplyKind::Live) {
        char current[NvRuntimeFeatureValueSize]{};
        if (supported && !NvGspRuntimeFeatureRead(index, current)) {
            row.flags |= BROOK_FEATURE_APPLIED;
            CopyText(row.applied, current);
        }
    } else if (bootValue.data && (row.flags & BROOK_FEATURE_ADMITTED) &&
               !(status.unverifiedGlass | status.acknowledgedGlassOverlay).Test(index)) {
        row.flags |= BROOK_FEATURE_APPLIED;
        CopyText(row.applied, bootValue);
    }
    if ((row.flags & BROOK_FEATURE_REQUESTED) && (row.flags & BROOK_FEATURE_IMAGE_DEFAULT) &&
        DifferentFromImageDefault({row.requested, Length(row.requested)},
                                  {row.image_default, Length(row.image_default)}))
        row.flags |= BROOK_FEATURE_CHANGED;
    if (status.localChanges && supported && !pending && flag.application != ApplyKind::Unavailable &&
        (flag.application != ApplyKind::Live || (row.flags & BROOK_FEATURE_APPLIED)))
        row.flags |= BROOK_FEATURE_EDITABLE;
}

void BootFeatureGlassAppliedUnverified(unsigned index, bool unverified) {
    SpinLockAcquire(&g_statusLock);
    if (unverified) g_status.unverifiedGlass.Set(index);
    else g_status.unverifiedGlass.Clear(index);
    SpinLockRelease(&g_statusLock);
}

void BootFeaturesPublishJournal(const features::Journal& journal, const features::Config* proposal,
                                unsigned acknowledgedGlassIndex) {
    SpinLockAcquire(&g_statusLock);
    g_status.journal = journal;
    if (proposal) {
        SetProposalStatus(*proposal);
        if (journal.trial.attempt == features::kRuntimeCommit) {
            g_status.runtimeOverlay = true;
            if (acknowledgedGlassIndex < features::kFlagCount)
                g_status.acknowledgedGlassOverlay.Set(acknowledgedGlassIndex);
            for (unsigned i = 0; i < features::kFlagCount; ++i) {
                const auto value = proposal->saved[i];
                auto& stored = g_status.savedRuntime[i];
                if (features::kFlags[i].phase != features::Phase::Runtime && !BootFeatureGlassControl(i)) continue;
                stored[0] = 0;
                if (!value.data || value.size >= sizeof(stored)) continue;
                for (unsigned j = 0; j < value.size; ++j) stored[j] = value.data[j];
                stored[value.size] = 0;
            }
        }
    }
    SpinLockRelease(&g_statusLock);
}
} // namespace brook
