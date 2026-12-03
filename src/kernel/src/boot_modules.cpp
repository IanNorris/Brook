#include "boot_modules.h"
#include "boot_stick.h"
#include "klog.h"
#include "kprintf.h"
#include "process.h"
#include "scheduler.h"
#include "shutdown.h"
#include "system_notification.h"
#include "../../shared/update/payload.h"
#include <string.h>

namespace brook {
namespace {
BootModuleFailureRecord current{};
BootModuleFailureRecord previous{};
bool claimed = false;
bool ready = false;

void Append(char* out, unsigned capacity, unsigned& used, const char* text) {
    while (*text && used + 1 < capacity) {
        const char c = *text++;
        out[used++] = c >= ' ' && c <= '~' ? c : '?';
    }
    out[used] = 0;
}

void RejectTrial(void*) {
    char fallback[48]{};
    if (!BootStickReadTrialPrevious(fallback)) {
        KPrintf("BOOT_MODULE_DEGRADED no verified fallback available\n");
        return;
    }
    const int stored = BootStickRecordModuleFailure(current);
    KPrintf("BOOT_MODULE_TRIAL_REJECTED fallback=%s persist=%d reason=%s\n",
            fallback, stored, current.reason);
    KLog("boot module trial rejected: %s (persist=%d)", current.reason, stored);
    ShutdownDesktopRequest(true, ShutdownOrigin::System);
}
}

bool BootModuleFailed() {
    return __atomic_load_n(&claimed, __ATOMIC_ACQUIRE);
}

void BootModuleRequiredFailure(const char* kind, const char* name) {
    if (__atomic_exchange_n(&claimed, true, __ATOMIC_ACQ_REL)) return;
    unsigned length = 0;
    Append(current.reason, sizeof(current.reason), length, "Required ");
    Append(current.reason, sizeof(current.reason), length, kind);
    Append(current.reason, sizeof(current.reason), length, " ");
    Append(current.reason, sizeof(current.reason), length, name);
    Append(current.reason, sizeof(current.reason), length, " unavailable");
    current.checksum = BrookUpdateCrc(reinterpret_cast<const uint8_t*>(current.reason), sizeof(current.reason));
    __atomic_store_n(&ready, true, __ATOMIC_RELEASE);
    KPrintf("BOOT_MODULE_FAILURE %s\n", current.reason);
    KLog("boot module failure: %s", current.reason);
    if (BootStickBootedTrial()) {
        if (auto* worker = KernelThreadCreate("boot_module_reject", RejectTrial, nullptr))
            SchedulerAddProcess(worker);
        else
            KPrintf("BOOT_MODULE_DEGRADED restart worker unavailable\n");
    } else {
        KPrintf("BOOT_MODULE_DEGRADED continuing with the known-good boot\n");
        SystemNotice notice{0x4d4f4446u, SystemNoticeSeverity::Critical,
            {0, 0, "Brook", "Booted with a required module missing", {}, {}}, nullptr};
        memcpy(notice.content.body, current.reason, sizeof(current.reason));
        SystemNoticePublish(notice);
    }
}

bool BootModuleCopyFailureRecord(BootModuleFailureRecord& out) {
    if (!__atomic_load_n(&ready, __ATOMIC_ACQUIRE)) return false;
    out = current;
    return true;
}

void BootModuleRestoreFailure(const BootModuleFailureRecord& loaded) {
    if (loaded.reason[sizeof(loaded.reason) - 1] || !loaded.reason[0] ||
        loaded.checksum != BrookUpdateCrc(reinterpret_cast<const uint8_t*>(loaded.reason), sizeof(loaded.reason)))
        return;
    for (auto c : loaded.reason) if (c && (c < ' ' || c > '~')) return;
    previous = loaded;
    KPrintf("BOOT_MODULE_PREVIOUS_FAILURE %s\n", previous.reason);
    KLog("last trial rejected: %s", previous.reason);
}

void BootModuleReadPreviousFailure() {
    if (!BootStickModuleFailureReadable()) return;
    BootModuleFailureRecord loaded{};
    uint32_t length = 0;
    if (!BootStickReadRootFile(BootModuleFailureFile, reinterpret_cast<char*>(&loaded), sizeof(loaded), &length) &&
        length == sizeof(loaded))
        BootModuleRestoreFailure(loaded);
}

void BootModulePrependBuildNotes(char* notes, unsigned capacity) {
    const bool active = __atomic_load_n(&ready, __ATOMIC_ACQUIRE);
    if (!active && !previous.reason[0]) return;
    char header[224]{};
    unsigned length = 0;
    Append(header, sizeof(header), length, active ? "Degraded boot - " : "Last trial rejected - ");
    Append(header, sizeof(header), length, active ? current.reason : previous.reason);
    if (length + 2 >= capacity) return;
    header[length++] = '\n';
    header[length++] = '\n';
    unsigned retained = 0;
    while (retained + length + 1 < capacity && notes[retained]) ++retained;
    memmove(notes + length, notes, retained);
    memcpy(notes, header, length);
    notes[length + retained] = 0;
}
}
