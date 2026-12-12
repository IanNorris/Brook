#include "fido_hidraw.h"
#include "ksymtab.h"
#include "usb_system.h"
#include "dell_input_diagnostics.h"
#include "vmware_tools.h"
#include "serial.h"

// The linker script places all .ksymtab entries between these two symbols.
// Declared as arrays so &__start_ksymtab gives the address of the first entry.
extern "C" brook::KernelSymbol __start_ksymtab[];
extern "C" brook::KernelSymbol __stop_ksymtab[];

// ---- Exported kernel symbols ----
// Include the headers that declare each symbol we want to export.

#include "memory/heap.h"
#include "kprintf.h"
#include "memory/virtual_memory.h"
#include "memory/physical_memory.h"
#include "device.h"
#include "storage_io_stats.h"
#include "vfs.h"
#include "fatfs_glue.h"
#include "ext2_vfs.h"
#include "ext4_vfs.h"
#include "serial.h"
#include "panic.h"
#include "pci.h"
#include "virtio_blk.h"
#include "keyboard.h"
#include "input.h"
#include "boot_timing_runtime.h"
#include "boot_pointer_usb.h"
#include "scheduler.h"
#include "sched_decision_trace.h"
#include "display.h"
#include "gpu_compositor.h"
#include "frame_timing.h"
#include "gpu_app.h"
#include "gpu_completion.h"
#include "cpu.h"
#include "tty.h"
#include "compositor.h"
#include "mouse.h"
#include "cursor_timing.h"
#include "idt.h"
#include "apic.h"
#include "net.h"
#include "audio.h"
#include "sync/kmutex.h"
#include "kvmclock.h"
#include "usb_boot_health.h"
#include "boot_status.h"
#include "debug_hardware.h"
#include "pci_quiesce.h"
#include "platform_power.h"

// Bring all brook:: names into scope so EXPORT_SYMBOL(fn) resolves correctly.
using namespace brook;

// Non-inline wrapper for PhysToVirt (inlined in header, but modules need a callable symbol).
extern "C" uint64_t KsymPhysToVirt(uint64_t physAddr)
{
    return PhysToVirt(PhysicalAddress(physAddr)).raw();
}

// Memory
EXPORT_SYMBOL(kmalloc);
EXPORT_SYMBOL(kfree);
EXPORT_SYMBOL(krealloc);

// Formatted output
EXPORT_SYMBOL(KPrintf);
EXPORT_SYMBOL(KPuts);
EXPORT_SYMBOL(SerialPrintf);
EXPORT_SYMBOL(SerialVPrintf);
EXPORT_SYMBOL(SerialPuts);
EXPORT_SYMBOL(UsbBootReportReset);
EXPORT_SYMBOL(UsbStatusPublish);
EXPORT_SYMBOL(UsbStatusSetProvider);
EXPORT_SYMBOL(UsbStatusChanged);
EXPORT_SYMBOL(DellXhciSkipLegacyHandoff);
EXPORT_SYMBOL(DellXhciRecordHandoff);
EXPORT_SYMBOL(BootStatusPrint);
EXPORT_SYMBOL(KernelWorkerStart);
EXPORT_SYMBOL(BootStatusAddProvider);
EXPORT_SYMBOL(DebugNicCommandSetHandler);
EXPORT_SYMBOL(DebugUsbCommandSetHandler);

// Physical memory
EXPORT_SYMBOL(PmmAllocPage);
EXPORT_SYMBOL(PmmAllocPages);
EXPORT_SYMBOL(PmmAllocPagesAccounted);
EXPORT_SYMBOL(PmmAllocPagesBelow);
EXPORT_SYMBOL(PmmFreePage);

// Virtual memory
EXPORT_SYMBOL(VmmAllocPages);
EXPORT_SYMBOL(VmmAllocPagesAccounted);
EXPORT_SYMBOL(VmmFreePages);
EXPORT_SYMBOL(VmmAllocKernelStack);
EXPORT_SYMBOL(VmmFreeKernelStack);
EXPORT_SYMBOL(VmmVirtToPhys);
EXPORT_SYMBOL(KsymPhysToVirt);
EXPORT_SYMBOL(VmmMapPage);
EXPORT_SYMBOL(VmmDetachPage);

// Device registry
EXPORT_SYMBOL(DeviceRegister);
EXPORT_SYMBOL(StorageIoAccount);
EXPORT_SYMBOL(UsbSystemRequested);
EXPORT_SYMBOL(DeviceFlush);
EXPORT_SYMBOL(DeviceWrite);
EXPORT_SYMBOL(DeviceUnregister);
EXPORT_SYMBOL(DeviceFind);
EXPORT_SYMBOL(DeviceIterate);

// VFS
EXPORT_SYMBOL(VfsMount);
EXPORT_SYMBOL(VfsUnmount);
EXPORT_SYMBOL(VfsRegisterFs);
EXPORT_SYMBOL(VfsUnregisterFs);
EXPORT_SYMBOL(VfsOpen);
EXPORT_SYMBOL(VfsRead);
EXPORT_SYMBOL(VfsWrite);
EXPORT_SYMBOL(VfsClose);
EXPORT_SYMBOL(VfsReaddir);

// FatFS glue
EXPORT_SYMBOL(FatFsBindDrive);

// Ext2
EXPORT_SYMBOL(Ext2BindDevice);
EXPORT_SYMBOL(Ext4BindDevice);
EXPORT_SYMBOL(Ext4GetDevice);

// PCI
EXPORT_SYMBOL(PciFindDevice);
EXPORT_SYMBOL(PciFindNextDevice);
EXPORT_SYMBOL(PciEnumerate);
EXPORT_SYMBOL(PciEnableBusMaster);
EXPORT_SYMBOL(PciEnableMemSpace);
EXPORT_SYMBOL(PciConfigRead32);
EXPORT_SYMBOL(PciConfigRead16);
EXPORT_SYMBOL(PciConfigRead8);
EXPORT_SYMBOL(PciConfigWrite16);
EXPORT_SYMBOL(PciConfigWrite32);
EXPORT_SYMBOL(PciQuiesceFunctionForReset);
EXPORT_SYMBOL(PlatformPowerAddQuiesce);

// Display
EXPORT_SYMBOL(DisplayRegister);
EXPORT_SYMBOL(DisplayBeginFramebufferChange);
EXPORT_SYMBOL(DisplayEndFramebufferChange);
EXPORT_SYMBOL(DisplayRegisterCursor);
EXPORT_SYMBOL(DisplayRegisterModePoll);
EXPORT_SYMBOL(VmwareToolsRegisterResolution);
EXPORT_SYMBOL(VmwareToolsTakeResolution);
EXPORT_SYMBOL(VmwareToolsFinishResolution);
EXPORT_SYMBOL(DisplaySet3DActive);
EXPORT_SYMBOL(GpuCompositorRegister);
EXPORT_SYMBOL(FrameTimingEnter);
EXPORT_SYMBOL(FrameTimingLeave);
EXPORT_SYMBOL(FrameTimingCommand);
EXPORT_SYMBOL(GpuAppRegister);
EXPORT_SYMBOL(CpuWriteCombiningReady);

// TTY
EXPORT_SYMBOL(TtyGetFramebuffer);
EXPORT_SYMBOL(TtyGetFramebufferPhys);
EXPORT_SYMBOL(TtyRemap);

// Compositor
EXPORT_SYMBOL(CompositorRemap);
EXPORT_SYMBOL(CompositorRemapLinearDisplay);
EXPORT_SYMBOL(CompositorGetPhysDims);
EXPORT_SYMBOL(CompositorWake);

// Mouse
EXPORT_SYMBOL(MouseInit);
EXPORT_SYMBOL(MouseIsAvailable);
EXPORT_SYMBOL(MouseGetPosition);
EXPORT_SYMBOL(MouseSetBounds);
EXPORT_SYMBOL(MouseGetButtons);
EXPORT_SYMBOL(MouseSetPosition);
EXPORT_SYMBOL(MouseMoveRelative);
EXPORT_SYMBOL(MouseMoveUsbRelative);
EXPORT_SYMBOL(CursorTimingMode);
EXPORT_SYMBOL(CursorTimingHidReport);
EXPORT_SYMBOL(CursorTimingDrain);
EXPORT_SYMBOL(MouseSetButtons);
EXPORT_SYMBOL(MouseSetAvailable);
EXPORT_SYMBOL(MouseSetUsbAvailable);
EXPORT_SYMBOL(MouseSetUsbButtons);

// virtio-blk
EXPORT_SYMBOL(VirtioBlkInitAll);

// Keyboard
EXPORT_SYMBOL(KbdInit);
EXPORT_SYMBOL(KbdGetChar);
EXPORT_SYMBOL(KbdPeekChar);
EXPORT_SYMBOL(KbdIsAvailable);
EXPORT_SYMBOL(KbdPushChar);
EXPORT_SYMBOL(KbdPushCodepoint);
EXPORT_SYMBOL(KbdTranslateKey);
EXPORT_SYMBOL(KbdLayout);

// Input subsystem
EXPORT_SYMBOL(InputInit);
EXPORT_SYMBOL(InputRegister);
EXPORT_SYMBOL(HidrawAttach);
EXPORT_SYMBOL(HidrawAttachQueued);
EXPORT_SYMBOL(HidrawActivate);
EXPORT_SYMBOL(HidrawDetach);
EXPORT_SYMBOL(HidrawReceive);
EXPORT_SYMBOL(HidrawOutputComplete);
EXPORT_SYMBOL(HidrawRetireOutput);
EXPORT_SYMBOL(HidrawTransportFailed);
EXPORT_SYMBOL(InputPollEvent);
EXPORT_SYMBOL(InputWaitEvent);
EXPORT_SYMBOL(InputHasEvents);
EXPORT_SYMBOL(InputWakeWaiters);
EXPORT_SYMBOL(InputNextSequence);
EXPORT_SYMBOL(InputFlightRecorderKey);
EXPORT_SYMBOL(InputMarkPointerIngress);
EXPORT_SYMBOL(BootTimingUsbPointer);
EXPORT_SYMBOL(BootTimingUsbPointerTransfer);

// Scheduler — for dynamic policy modules
EXPORT_SYMBOL(SchedulerRegisterPolicy);
EXPORT_SYMBOL(SchedulerObserveMlfqDecision);
EXPORT_SYMBOL(SchedulerBlock);
EXPORT_SYMBOL(SchedulerUnblock);
EXPORT_SYMBOL(SchedulerYield);
EXPORT_SYMBOL(SchedulerSleepMs);
EXPORT_SYMBOL(KMutexLock);
EXPORT_SYMBOL(KMutexUnlock);
EXPORT_SYMBOL(KMutexTryLock);
EXPORT_SYMBOL(KvmClockReadStableNs);

// Process
EXPORT_SYMBOL(ProcessCurrent);
EXPORT_SYMBOL(ProcessFindByPid);
EXPORT_SYMBOL(ProcessSendSignal);

// Panic
EXPORT_SYMBOL(KernelPanic);

// IDT / APIC — for driver IRQ setup
EXPORT_SYMBOL(IdtInstallHandler);
EXPORT_SYMBOL(ApicGetId);
EXPORT_SYMBOL(IoApicUnmaskIrq);
EXPORT_SYMBOL(IoApicRegisterHandler);
EXPORT_SYMBOL(IoApicResolvePin);
EXPORT_SYMBOL(IoApicUnregisterHandler);
EXPORT_SYMBOL(ApicSendEoi);

// Network
EXPORT_SYMBOL(NetRegisterIf);
EXPORT_SYMBOL(NetEarlyBootPolling);
EXPORT_SYMBOL(NetReceive);
EXPORT_SYMBOL(NetWakePollThread);
EXPORT_SYMBOL(NetSetMsiPolling);
EXPORT_SYMBOL(NetWakeMsiPollThread);

// Audio
EXPORT_SYMBOL(AudioRegister);
EXPORT_SYMBOL(AudioOutputControlState);
EXPORT_SYMBOL(AudioTrySetHardwareOutputControl);
EXPORT_SYMBOL(AudioRegisterWithHdaStatus);
EXPORT_SYMBOL(AudioMixerRequestDefaultStaging);
EXPORT_SYMBOL(AudioClockNowNs);
EXPORT_SYMBOL(AudioDeliveryTimingToken);
EXPORT_SYMBOL(AudioDeliveryTimingRecord);

// C runtime support (compiler may emit calls to these)
extern "C" void* memcpy(void* dest, const void* src, uint64_t n);
extern "C" void* memset(void* dest, int c, uint64_t n);
extern "C" void* memmove(void* dest, const void* src, uint64_t n);
EXPORT_SYMBOL(memcpy);
EXPORT_SYMBOL(memset);
EXPORT_SYMBOL(memmove);

// Timer / timing
EXPORT_SYMBOL(ApicTickCount);
namespace brook { extern volatile uint64_t g_lapicTickCount; }
static __attribute__((section(".ksymtab"), used)) const brook::KernelSymbol
    __ksym_named_g_lapicTickCount = {
        "g_lapicTickCount",
        reinterpret_cast<const void*>(const_cast<const uint64_t*>(&brook::g_lapicTickCount))
    };

namespace brook {

// ---- KsymLookup ----

static bool StrEq(const char* a, const char* b)
{
    while (*a && *b) { if (*a++ != *b++) return false; }
    return *a == *b;
}

// Try to extract the function name from an Itanium-mangled symbol.
// Handles the common case: _ZN5brook<len><name>E...
// Returns pointer to a static buffer with the extracted name, or nullptr.
static const char* TryDemangleBase(const char* mangled)
{
    // Must start with "_ZN5brook"
    if (mangled[0] != '_' || mangled[1] != 'Z' || mangled[2] != 'N')
        return nullptr;

    // Skip "_ZN", then parse the namespace length+name
    const char* p = mangled + 3;

    // Parse first component (namespace): digit(s) then that many chars
    uint32_t nsLen = 0;
    while (*p >= '0' && *p <= '9')
        nsLen = nsLen * 10 + (*p++ - '0');
    if (nsLen == 0) return nullptr;
    p += nsLen; // skip namespace chars (e.g. "brook")

    // Parse second component (function name): digit(s) then that many chars
    uint32_t fnLen = 0;
    while (*p >= '0' && *p <= '9')
        fnLen = fnLen * 10 + (*p++ - '0');
    if (fnLen == 0 || fnLen > 127) return nullptr;

    // Extract function name
    static char buf[128];
    for (uint32_t i = 0; i < fnLen; i++)
        buf[i] = p[i];
    buf[fnLen] = '\0';
    return buf;
}

const void* KsymLookup(const char* name)
{
    if (!name) return nullptr;

    // Exact match first
    for (KernelSymbol* sym = __start_ksymtab; sym < __stop_ksymtab; ++sym)
    {
        if (StrEq(sym->name, name)) return sym->addr;
    }

    // Fallback: if mangled C++ name, try extracting the base function name
    const char* base = TryDemangleBase(name);
    if (base)
    {
        for (KernelSymbol* sym = __start_ksymtab; sym < __stop_ksymtab; ++sym)
        {
            if (StrEq(sym->name, base)) return sym->addr;
        }
    }

    return nullptr;
}

void KsymDump()
{
    uint32_t count = static_cast<uint32_t>(__stop_ksymtab - __start_ksymtab);
    SerialPrintf("ksymtab: %u exported symbols\n", count);
    for (KernelSymbol* sym = __start_ksymtab; sym < __stop_ksymtab; ++sym)
        SerialPrintf("  %-32s  0x%016lx\n", sym->name,
                     reinterpret_cast<uint64_t>(sym->addr));
}

} // namespace brook

EXPORT_SYMBOL(GpuCompletionRegister);
EXPORT_SYMBOL(GpuCompletionEnabled);
EXPORT_SYMBOL(GpuCompletionPause);
