#include "last_gasp.h"
// lastlog.cpp -- keep the kernel log tail and compat census on disk so the
// previous boot's last seconds are readable after a hang and power cycle.
//
// A low-priority kernel thread writes one fixed-size record (lastlog_format.h)
// at most every LastLogIntervalMs, only when serial output or the census has
// changed, to /nix/var/log/brook/lastlog{0,1}.bin on the persistent ext2
// store. It uses the ordinary VFS write + fsync path that applications use;
// nothing here runs in IRQ context, takes GPU/display locks or touches raw
// block devices. The serial-tail snapshot is a lock-free copy.
//
// Before its first write in a boot the thread reads both slots, keeps the
// newest valid record (the previous boot's last one) in RAM for the debug
// bridge, and copies it to previous.bin. It never writes once shutdown has
// begun, so it cannot race the final sync and clean-marker transaction.

#include "lastlog.h"
#include "fault_guard.h"
#include "sched_watchdog.h"
#include "lastlog_format.h"
#include "compat_census.h"
#include "compat_census_runtime.h"
#include "apic.h"
#include "bridge_reply.h"
#include "debug_epoch.h"
#include "debug_overlay.h"
#include "mount_namespace.h"
#include "net.h"
#include "process.h"
#include "scheduler.h"
#include "serial.h"
#include "shell_service.h"
#include "shutdown.h"
#include "spinlock.h"
#include "string.h"
#include "tpm.h"
#include "vfs.h"
#include "writable_desktop.h"
#include "boot_timing_runtime.h"
#include "dell_input_diagnostics.h"
#include "spinlock.h"
#include "debug_bridge_v3.h"
#include "boot_protocol/boot_protocol.h"

uint64_t SoftRandU64();
bool RdrandU64(uint64_t* out);

namespace brook {

static bool g_dellSkipXhciHandoff;

bool DellNormalInputDiagnostics()
{
#if defined(BROOK_GENERIC_INSTALL)
    // The installed generic loader hands off no guard slot. It reaches the
    // kernel only after verifying a signed pair, and only a normal slot carries
    // the install policy handoff; Recovery sets BootTimingRecovery instead.
    const uint32_t flags=BootTimingHandoffFlags();
    return !(flags&BootTimingRecovery) && (flags&BootTimingInstallPolicy) &&
           BootTimingHandoffInstallPolicy(nullptr);
#else
    return false;
#endif
}

void DellInputDiagnosticsConfigure()
{
    if(!DellNormalInputDiagnostics())return;
    auto* node=VfsOpen("/etc/xhci-skip-legacy-handoff",VFS_O_READ);
    if(!node)return;
    char marker[3]{};
    uint64_t offset=0;
    const auto count=VfsRead(node,marker,sizeof(marker),&offset);
    VfsClose(node);
    g_dellSkipXhciHandoff=DellXhciSkipMarker(marker,count);
}

extern "C" bool DellXhciSkipLegacyHandoff() { return g_dellSkipXhciHandoff; }

namespace {

constexpr uint32_t LastLogIntervalMs = 5000;
const char* const kDirectories[] = {"/nix/var", "/nix/var/log", "/nix/var/log/brook"};
const char* const kSlots[2] = {"/nix/var/log/brook/lastlog0.bin", "/nix/var/log/brook/lastlog1.bin"};
const char* const kPreviousPath = "/nix/var/log/brook/previous.bin";

enum class State : uint32_t { Waiting, Ready, Failed, Stopped };
const char* StateName(State s)
{
    switch (s) {
    case State::Waiting: return "waiting_for_store";
    case State::Ready: return "ready";
    case State::Failed: return "failed";
    case State::Stopped: return "stopped_for_shutdown";
    }
    return "?";
}

uint8_t g_file[LastLogFileBytes];
char g_text[LastLogPayloadMax];
uint8_t g_previous[LastLogFileBytes];
LastLogRecord g_previousRecord;
bool g_previousPublished;          // release-published after g_previous is filled
char g_fallbackBootId[33];
SpinLock g_bootIdLock;
IrqSpinLock g_xhciDiagnosticLock;
DellXhciSnapshot g_xhciDiagnostics[4];
uint64_t g_xhciDiagnosticRevision;
uint64_t g_lastInputRevision=~uint64_t(0);

bool g_enabled = true;
bool g_flushRequested;
bool g_spawned;
uint32_t g_state = static_cast<uint32_t>(State::Waiting);
State LoadState() { return static_cast<State>(__atomic_load_n(&g_state, __ATOMIC_ACQUIRE)); }
void StoreState(State s) { __atomic_store_n(&g_state, static_cast<uint32_t>(s), __ATOMIC_RELEASE); }
uint64_t g_sequence;               // next sequence to write
uint64_t g_writes, g_failures, g_lastWriteMs, g_lastBytes;
int g_lastError, g_prepareError;
// EINVAL-style, like the -22 ReadWhole returns for a file of the wrong size.
constexpr int LastLogErrorEncodeRefused = -22;
bool g_encodeRefusalLogged;
uint64_t g_lastSerial = ~uint64_t(0);
uint64_t g_lastCensus = ~uint64_t(0);

// The bridge boot epoch once a bridge has established one (hw_attach);
// before that a random per-boot nonce, so records from different boots
// are still distinguishable.
void CopyFallbackBootId(char (&out)[33])
{
    SpinLockAcquire(&g_bootIdLock);
    if (!g_fallbackBootId[0]) {
        const char* hex = "0123456789abcdef";
        uint64_t parts[2];
        for (uint64_t& part : parts) if (!RdrandU64(&part)) part = SoftRandU64();
        if (!parts[0] && !parts[1]) parts[0] = 1;
        for (uint32_t i = 0; i < 32; ++i)
            g_fallbackBootId[i] = hex[(parts[i / 16] >> (4 * (i % 16))) & 15];
    }
    memcpy(out, g_fallbackBootId, sizeof(out));
    SpinLockRelease(&g_bootIdLock);
}

bool PersistentStoreMounted()
{
#if defined(BROOK_SSD_AUTO_RECOVERY)
    // Guarded SSD boots: only the admitted writable desktop store, never a
    // volume the guard checker may still be inspecting or repairing.
    const auto store = WritableDesktopRead();
    if (!store.ready) return false;
#endif
    MountNamespace* ns = VfsMountNamespaceInitial();
    const uint32_t count = VfsMountNamespaceCount(ns);
    for (uint32_t i = 0; i < count; ++i) {
        const VfsMountSnapshot mount = VfsMountNamespaceSnapshotAt(ns, i);
        if (mount.used && !strcmp(mount.mountPoint, "/nix") &&
            (!strcmp(mount.fsType, "ext2") || !strcmp(mount.fsType, "ext4")))
            return true;
    }
    return false;
}

bool ShutdownBegun()
{
    return !ShutdownLaunchAllowed();
}

int ReadWhole(const char* path, uint8_t* out)
{
    VnodeStat st{};
    if (VfsStatPath(path, &st)) return -2;
    if (st.isDir || st.size != LastLogFileBytes) return -22;
    Vnode* node = VfsOpen(path, VFS_O_READ);
    if (!node) return -2;
    uint64_t offset = 0;
    const int n = VfsRead(node, out, LastLogFileBytes, &offset);
    VfsRelease(node);
    return n == static_cast<int>(LastLogFileBytes) ? 0 : -5;
}

// Overwrite a whole fixed-size file in place and fsync it. Creation (and
// extension of a wrong-sized file) happens only from Prepare.
int WriteWhole(const char* path, const uint8_t* data, bool create)
{
    Vnode* node = create ? VfsOpenMode(path, VFS_O_WRITE | VFS_O_READWRITE | VFS_O_CREATE, 0644)
                         : VfsOpen(path, VFS_O_WRITE | VFS_O_READWRITE);
    if (!node) return -2;
    uint64_t offset = 0;
    const int n = VfsWrite(node, data, LastLogFileBytes, &offset);
    const int synced = VfsSync(node);
    VfsRelease(node);
    if (n != static_cast<int>(LastLogFileBytes)) return n < 0 ? n : -5;
    return synced;
}

int Prepare()
{
    for (const char* dir : kDirectories) {
        const int r = VfsMkdir(dir, 0755);
        if (r && r != -17) return r;
    }
    LastLogRecord slots[2];
    for (uint32_t i = 0; i < 2; ++i) {
        if (ReadWhole(kSlots[i], g_file)) continue;
        slots[i] = LastLogDecode(g_file, LastLogFileBytes);
        const int newest = LastLogNewest(slots[0], slots[1]);
        if (slots[i].valid && newest == static_cast<int>(i)) {
            memcpy(g_previous, g_file, LastLogFileBytes);
            g_previousRecord = slots[i];
        }
    }
    if (LastLogNewest(slots[0], slots[1]) < 0) g_previousRecord = LastLogRecord{};
    g_sequence = LastLogNextSequence(slots[0], slots[1]);
    if (g_previousRecord.valid) __atomic_store_n(&g_previousPublished, true, __ATOMIC_RELEASE);

    // One-time creation at full size; later writes overwrite in place.
    memset(g_file, 0, LastLogFileBytes);
    for (uint32_t i = 0; i < 2; ++i) {
        VnodeStat st{};
        if (!VfsStatPath(kSlots[i], &st) && !st.isDir && st.size == LastLogFileBytes) continue;
        if (const int r = WriteWhole(kSlots[i], g_file, true)) return r;
    }
    if (g_previousRecord.valid) {
        VnodeStat st{};
        const bool exists = !VfsStatPath(kPreviousPath, &st) && !st.isDir && st.size == LastLogFileBytes;
        (void)WriteWhole(kPreviousPath, g_previous, !exists);
    }
    return 0;
}

void WriteAuxInit(CompatText& t,const char* route,const Ps2AuxInitSnapshot& s)
{
    static constexpr const char* stages[]={"not-run","no-controller","reset-failed","irq-ready"};
    t.str("PS2_AUX path="); t.str(route); t.str(" stage="); t.str(stages[unsigned(s.stage)]);
    if(s.stage==Ps2AuxInitStage::NotRun){t.str("\n");return;}
    const auto reply=[&](const char* field,const Ps2AuxReply& value) {
        t.str(field);
        if(value.present)t.num(value.value,true);
        else t.str("missing");
    };
    t.str(" status=");t.num(s.controllerStatus,true);
    if(s.stage==Ps2AuxInitStage::NoController){t.str("\n");return;}
    reply(" cfg_before=",s.configBefore); t.str(" cfg_written=");t.num(s.configWritten,true);
    t.str(" reset=");t.num(unsigned(s.reset.result));
    reply(" reset_first=",{s.reset.firstPresent,s.reset.firstReply});
    t.str(" bat=");t.num(s.reset.selfTest,true);
    reply(" reset_id=",{s.reset.idPresent,s.reset.deviceId});
    if(s.stage==Ps2AuxInitStage::ResetFailed){t.str("\n");return;}
    reply(" f4_reply=",s.reporting); reply(" cfg_after=",s.configAfter);
    t.str(" parser=");t.str(s.absolute?"synaptics":"relative-or-vmport");
    t.str(" width=");t.num(s.packetBytes);t.str(" id=");t.num(s.protocolId);
    if(s.wheelQueried) {reply(" wheel_ack=",s.wheelAck);reply(" wheel_id=",s.wheelId);}
    if(s.explorerQueried) {reply(" explorer_ack=",s.explorerAck);reply(" explorer_id=",s.explorerId);}
    t.str(" registered=");t.num(s.registered);t.str("\nPS2_AUX synaptics=");t.str(s.synaptics);
    t.str(" requested=");t.num(s.modeRequested,true);t.str(" mode=");t.num(s.modeReadback,true);
    static constexpr const char* queries[]={" identify="," caps="," ext09="," ext0c="," modes="," max="," min="};
    for(unsigned i=0;i<sizeof(queries)/sizeof(queries[0]);++i) {
        t.str(queries[i]);
        if(s.rawValid&(1u<<i))t.num((uint32_t(s.raw[i][0])<<16)|(uint32_t(s.raw[i][1])<<8)|s.raw[i][2],true);
        else t.str("missing");
    }
    t.str("\n");
}

void WriteDellInputDiagnostics(CompatText& t)
{
    if(!DellNormalInputDiagnostics())return;
    // Identity: this boot's lastlog ID plus the measured INITRD digest, which
    // names the signed arm (the generic loader hands off no slot selector).
    const char* initrd=DebugBridgeV3InitrdSha256();
    char bootId[33];
    LastLogCopyBootId(bootId);
    t.str("\n== Dell input diagnostics boot_id=");t.str(bootId);
    t.str(" initrd_sha256=");t.str(initrd && initrd[0]?initrd:"unavailable");
    t.str(" xhci_skip=");t.num(g_dellSkipXhciHandoff);
    t.str(" ==\n");
    const auto snapshot=MouseAuxSnapshot();
    WriteAuxInit(t,"module",snapshot.module);
    WriteAuxInit(t,"direct",snapshot.direct);
    const auto& c=snapshot.counts;
    t.str("PS2_AUX counts irq12=");t.num(c.irq);t.str(" empty=");t.num(c.empty);
    t.str(" bytes=");t.num(c.bytes);t.str(" aux_status_clear=");t.num(c.otherStatus);
    t.str(" packets=");t.num(c.packets);t.str(" sync_rejects=");t.num(c.syncRejects);
    t.str(" overflow=");t.num(c.overflow);t.str(" queued=");t.num(c.queued);
    t.str(" queue_full=");t.num(c.queueFull);t.str(" seat_delivered=");t.num(c.seatDelivered);t.str("\n");

    DellXhciSnapshot controllers[4];
    const auto flags=IrqSpinLockAcquire(&g_xhciDiagnosticLock);
    memcpy(controllers,g_xhciDiagnostics,sizeof(controllers));
    IrqSpinLockRelease(&g_xhciDiagnosticLock,flags);
    static constexpr const char* outcomes[]={"none","normal","normal-failed","skip-invalid",
        "skip-no-cap","skip-ownership","skip-smi-active","skip-already-owned","skip-memory-decode-off","discovery-failed"};
    for(const auto& x:controllers) {
        if(x.handoff==DellXhciHandoff::None)continue;
        t.str("DELL_XHCI bdf=");t.num(x.bus,true);t.str(":");t.num(x.device,true);t.str(".");t.num(x.function);
        t.str(" handoff=");t.str(outcomes[unsigned(x.handoff)]);t.str(" legacy=");t.num(x.legacy,true);
        t.str(" sem=");t.num(x.ownership,true);t.str(" ctl=");t.num(x.control,true);
        t.str(" driving=");t.num(x.driving);t.str("\n");
    }
}

int WriteRecord()
{
    CompatText t(g_text, sizeof(g_text));
    const uint64_t serial = SerialTailTotal();
    char boot[33]{};
    LastLogCopyBootId(boot);
    t.str("brook lastlog v1 boot="); t.str(boot);
    t.str(" seq="); t.num(g_sequence);
    t.str(" uptime_ms="); t.num(ApicTickCount());
    t.str(" serial_bytes="); t.num(serial);
    t.str(" census_total="); t.num(CompatCensusTotal());
    WriteDellInputDiagnostics(t);
    t.str("\n== compat census (top 40 by count) ==\n");
    if (t.used + 8192 < sizeof(g_text)) {
        t.used += CompatCensusFormatSummary(g_text + t.used, 8192, 40);
        g_text[t.used] = 0;
    }
    // The previous boot's RAM stall record (sched_watchdog.h): copied out at
    // boot, so this is the first place it reaches disk.
    if (t.used + 8192 < sizeof(g_text)) {
        const uint32_t mark = t.used;
        t.str("== previous boot stall record ==\n");
        const uint32_t n = SchedWatchdogFormatPrevious(g_text + t.used, 8192 - (t.used - mark));
        if (n) t.used += n;
        else t.used = mark;
        g_text[t.used] = 0;
    }
    // Fault guard counters and the newest breadcrumbs of every CPU.
    if (t.used + 8192 < sizeof(g_text)) {
        t.str("== fault guard ==\n");
        t.used += FaultGuardFormat(g_text + t.used, 8192);
        g_text[t.used] = 0;
    }
    // Last-gasp breadcrumbs: this boot's per-CPU state (<= one write interval
    // old after a reset) and the previous boot's RAM report.
    // The previous boot's report only rides the first few records (it is
    // also in the boot klog), so the serial tail keeps its room.
    const bool withPrevious = g_writes < 3;
    const uint32_t gaspBudget = withPrevious ? 16384 : 4096;
    if (t.used + gaspBudget < sizeof(g_text)) {
        t.str("== last gasp ==\n");
        t.used += LastGaspFormat(g_text + t.used, gaspBudget, withPrevious);
        g_text[t.used] = 0;
    }
    // The serial tail is a superset of the kernel log ring (KPrintf and
    // KLog also print to serial) and includes SerialPrintf diagnostics.
    t.str("== serial tail (newest bytes that fit) ==\n");
    uint32_t bytes = t.used + SerialTailSnapshot(g_text + t.used, sizeof(g_text) - t.used);
    if (bytes > LastLogPayloadMax) bytes = LastLogPayloadMax;

    if (!LastLogEncode(g_file, g_sequence, boot, reinterpret_cast<const uint8_t*>(g_text), bytes)) {
        // The encoder wrote nothing, so the slot on disk keeps its last good record. Say so once.
        ++g_failures;
        g_lastError = LastLogErrorEncodeRefused;
        if (!g_encodeRefusalLogged) {
            g_encodeRefusalLogged = true;
            SerialPuts("lastlog: encode refused, record not written\n");
        }
        return g_lastError;
    }
    const int r = WriteWhole(kSlots[LastLogSlotFor(g_sequence)], g_file, false);
    if (r) {
        // Retry the same sequence and slot: the other slot keeps the last
        // good record until a write succeeds.
        ++g_failures;
        g_lastError = r;
        return r;
    }
    ++g_writes;
    g_lastBytes = bytes;
    g_lastWriteMs = ApicTickCount();
    __atomic_store_n(&g_lastSerial, serial, __ATOMIC_RELEASE);
    if (g_sequence != ~uint64_t(0)) ++g_sequence;
    return 0;
}

void LastLogThread(void*)
{
    uint32_t waitedMs = LastLogIntervalMs;
    bool tpmReplay = false;
    for (;;) {
        SchedulerSleepMs(250);
        waitedMs += 250;
        if (ShutdownBegun()) {
            StoreState(State::Stopped);
            continue;
        }
        if (!tpmReplay && ShellServiceTaskbarReady()) {
            char boot[33]{};
            LastLogCopyBootId(boot);
            TpmReplayBootDiscovery(boot);
            LastLogRequestFlush();
            tpmReplay = true;
        }
        const bool flush = __atomic_exchange_n(&g_flushRequested, false, __ATOMIC_ACQ_REL);
        if (!flush && (waitedMs < LastLogIntervalMs || !__atomic_load_n(&g_enabled, __ATOMIC_ACQUIRE)))
            continue;
        waitedMs = 0;
        State state = LoadState();
        if (state == State::Failed || state == State::Stopped) continue;
        if (state == State::Waiting) {
            if (!PersistentStoreMounted()) continue;
            g_prepareError = Prepare();
            state = g_prepareError ? State::Failed : State::Ready;
            StoreState(state);
            if (g_prepareError) {
                char line[96];
                CompatText t(line, sizeof(line));
                t.str("lastlog: store preparation failed error=-"); t.num(static_cast<uint64_t>(-g_prepareError)); t.str("\n");
                SerialPuts(line);
                continue;
            }
            char line[160];
            CompatText t(line, sizeof(line));
            t.str("lastlog: ready (/nix/var/log/brook) next_seq="); t.num(g_sequence);
            t.str(g_previousRecord.valid ? " previous=" : " previous=none");
            if (g_previousRecord.valid) { t.str(g_previousRecord.bootId); t.str(" seq="); t.num(g_previousRecord.sequence); }
            t.str("\n");
            SerialPuts(line);
            DebugOverlayPuts(line);
        }
        const uint64_t inputRevision=DellNormalInputDiagnostics() ?
            MouseAuxRevision()+__atomic_load_n(&g_xhciDiagnosticRevision,__ATOMIC_RELAXED) : 0;
        if (!flush && SerialTailTotal() == g_lastSerial && CompatCensusTotal() == g_lastCensus &&
            inputRevision==g_lastInputRevision) continue;
        g_lastCensus = CompatCensusTotal();
        if(!WriteRecord())g_lastInputRevision=inputRevision;
    }
}

using Reply = BridgeReplyBuffer<DebugChannelSend>;

void RecordJson(Reply& r, const LastLogRecord& rec)
{
    r.text("{\"valid\":"); r.text(rec.valid ? "true" : "false");
    if (rec.valid) {
        r.text(","); r.field("sequence", rec.sequence);
        r.text(","); r.field("bytes", rec.payloadBytes);
        r.text(","); r.field("crc32", rec.payloadCrc);
        r.text(",\"boot_id\":"); r.quoted(rec.bootId);
    }
    r.text("}");
}

bool Decimal(const char*& p, uint32_t& out)
{
    if (*p < '0' || *p > '9') return false;
    uint64_t v = 0;
    while (*p >= '0' && *p <= '9') { v = v * 10 + static_cast<uint64_t>(*p++ - '0'); if (v > 0xffffffffu) return false; }
    out = static_cast<uint32_t>(v);
    return true;
}

} // namespace

extern "C" void DellXhciRecordHandoff(unsigned index,const DellXhciSnapshot* snapshot)
{
    if(!snapshot || index>=sizeof(g_xhciDiagnostics)/sizeof(g_xhciDiagnostics[0]) || !DellNormalInputDiagnostics())return;
    const auto flags=IrqSpinLockAcquire(&g_xhciDiagnosticLock);
    g_xhciDiagnostics[index]=*snapshot;
    __atomic_add_fetch(&g_xhciDiagnosticRevision,1,__ATOMIC_RELAXED);
    IrqSpinLockRelease(&g_xhciDiagnosticLock,flags);
}

void LastLogStart()
{
    if (__atomic_exchange_n(&g_spawned, true, __ATOMIC_ACQ_REL)) return;
    Process* thread = KernelThreadCreate("lastlog", LastLogThread, nullptr, 3);
    if (!thread) { SerialPuts("lastlog: thread creation failed\n"); return; }
    SchedulerAddProcess(thread);
}

bool LastLogReady() { return LoadState() == State::Ready && __atomic_load_n(&g_enabled, __ATOMIC_ACQUIRE); }
uint64_t LastLogPersistedSerial() { return __atomic_load_n(&g_lastSerial, __ATOMIC_ACQUIRE); }

void LastLogRequestFlush()
{
    __atomic_store_n(&g_flushRequested, true, __ATOMIC_RELEASE);
}

void LastLogCopyBootId(char (&out)[33])
{
    DebugEpochCopy(out);
    if (!strcmp(out, "00000000000000000000000000000000")) CopyFallbackBootId(out);
}

bool LastLogPreviousBootId(char (&out)[33])
{
    if (!__atomic_load_n(&g_previousPublished, __ATOMIC_ACQUIRE)) return false;
    memcpy(out, g_previousRecord.bootId, sizeof(out));
    return true;
}

bool LastLogHandleCommand(const char* cmd)
{
    auto prefix = [cmd](const char* p) { uint32_t i = 0; for (; p[i]; ++i) if (cmd[i] != p[i]) return false; return true; };
    if (!prefix("lastlog")) return false;
    const char* rest = cmd + 7;
    if (!strcmp(rest, " on") || !strcmp(rest, " off")) {
        __atomic_store_n(&g_enabled, rest[2] == 'n', __ATOMIC_RELEASE);
    } else if (!strcmp(rest, " flush")) {
        __atomic_store_n(&g_flushRequested, true, __ATOMIC_RELEASE);
    } else if (prefix("lastlog previous ")) {
        const char* p = cmd + 17;
        uint32_t offset = 0, count = 0;
        if (!Decimal(p, offset) || *p++ != ' ' || !Decimal(p, count) || *p || count > 4096) {
            DebugChannelSend("{\"lastlog_error\":\"Expected: lastlog previous OFFSET COUNT (COUNT 0..4096)\"}\n");
            return true;
        }
        if (!__atomic_load_n(&g_previousPublished, __ATOMIC_ACQUIRE)) {
            DebugChannelSend("{\"lastlog_error\":\"No previous-boot record (store not ready yet, or none on disk)\"}\n");
            return true;
        }
        const uint32_t bytes = g_previousRecord.payloadBytes;
        if (offset > bytes) offset = bytes;
        if (count > bytes - offset) count = bytes - offset;
        Reply r;
        r.text("{\"lastlog_api\":1,\"record\":"); RecordJson(r, g_previousRecord);
        r.text(","); r.field("offset", offset); r.text(","); r.field("count", count);
        r.text(",\"more\":"); r.text(offset + count < bytes ? "true" : "false");
        r.text(",\"text\":\"");
        const char* hex = "0123456789abcdef";
        for (uint32_t i = 0; i < count; ++i) {
            const uint8_t c = g_previous[LastLogHeaderBytes + offset + i];
            if (c == '"' || c == '\\') { r.append('\\'); r.append(static_cast<char>(c)); }
            else if (c < 32 || c >= 127) { r.text("\\u00"); r.append(hex[c >> 4]); r.append(hex[c & 15]); }
            else r.append(static_cast<char>(c));
        }
        r.text("\"}\n");
        r.send();
        return true;
    } else if (strcmp(rest, " status") && *rest) {
        DebugChannelSend("{\"lastlog_error\":\"Usage: lastlog status|on|off|flush|previous OFFSET COUNT\"}\n");
        return true;
    }
    const State state = LoadState();
    Reply r;
    r.text("{\"lastlog_api\":1,\"enabled\":"); r.text(__atomic_load_n(&g_enabled, __ATOMIC_ACQUIRE) ? "true" : "false");
    r.text(",\"state\":"); r.quoted(StateName(state));
    char boot[33]{};
    LastLogCopyBootId(boot);
    r.text(",\"boot_id\":"); r.quoted(boot);
    r.text(",\"slots\":[\""); r.text(kSlots[0]); r.text("\",\""); r.text(kSlots[1]); r.text("\"]");
    r.text(","); r.field("interval_ms", LastLogIntervalMs);
    r.text(","); r.field("next_sequence", g_sequence);
    r.text(","); r.field("writes", g_writes);
    r.text(","); r.field("failures", g_failures);
    r.text(",\"last_error\":"); if (g_lastError < 0) r.text("-"); r.number(static_cast<uint64_t>(g_lastError < 0 ? -g_lastError : g_lastError));
    r.text(",\"prepare_error\":"); if (g_prepareError < 0) r.text("-"); r.number(static_cast<uint64_t>(g_prepareError < 0 ? -g_prepareError : g_prepareError));
    r.text(","); r.field("last_write_ms", g_lastWriteMs);
    r.text(","); r.field("last_bytes", g_lastBytes);
    r.text(","); r.field("now_ms", ApicTickCount());
    r.text(",\"previous\":");
    if (__atomic_load_n(&g_previousPublished, __ATOMIC_ACQUIRE)) RecordJson(r, g_previousRecord);
    else r.text("{\"valid\":false}");
    r.text(",\"scope\":\"record = header + census top 40 + newest serial-tail bytes (superset of the kernel log ring); written at most every interval_ms when serial output or the census changed, fsync per write; previous = newest valid record found before this boot's first write, also copied to previous.bin; boot_id = bridge boot epoch once established, else a random per-boot nonce\"}\n");
    r.send();
    return true;
}

} // namespace brook
