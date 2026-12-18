#include "serial.h"
#include "panic_serial.h"
#include "fault_output.h"
#ifdef __BROOK_KERNEL__
#include "lock_watch.h"
#include "apic.h"
#include "serial_shutdown_wait.h"
#endif

namespace brook {

// IRQ-safe ticket spinlock for serialising serial output across CPUs.
// Disables interrupts while held to prevent ISR-on-same-CPU deadlock.
struct SerialSpinlock {
    volatile uint32_t next;
    volatile uint32_t serving;
};
static SerialSpinlock g_serialLock = {0, 0};

// Protected by the ticket: the owner reads its flags before advancing
// serving. No dependence on a dense hardware APIC ID space.
static uint64_t g_serialSavedFlags;

static inline void SerialLockAcquire()
{
    // Save flags and disable interrupts.  IF stays disabled across the
    // entire acquire+critical+release sequence so that no ISR on this
    // CPU can re-enter SerialPrintf and take a *second* ticket.  If
    // re-entry were possible, the inner call would advance `serving`
    // past the outer call's ticket and the outer's "serving == ticket"
    // wait would never succeed — a self-induced ticket-skip deadlock.
    // After boot this lock serializes publication to the software tail;
    // producers do not wait for the UART while they own it.
    uint64_t flags;
    __asm__ volatile("pushfq; pop %0; cli" : "=r"(flags) :: "memory");

    uint32_t ticket = __atomic_fetch_add(&g_serialLock.next, 1, __ATOMIC_RELAXED);

    while (__atomic_load_n(&g_serialLock.serving, __ATOMIC_ACQUIRE) != ticket)
        __asm__ volatile("pause" ::: "memory");

    g_serialSavedFlags = flags;
#ifdef __BROOK_KERNEL__
    LockWatchAcquire(&g_serialLock,LockWatchKind::Serial);
#endif
}

static inline void SerialLockRelease()
{
    uint64_t flags = g_serialSavedFlags;
#ifdef __BROOK_KERNEL__
    LockWatchRelease(&g_serialLock);
#endif
    __atomic_fetch_add(&g_serialLock.serving, 1, __ATOMIC_RELEASE);

    // Restore interrupt flag after releasing the lock.
    __asm__ volatile("push %0; popfq" :: "r"(flags) : "memory");
}

static constexpr uint16_t COM1_BASE = 0x3F8;
static constexpr uint16_t COM1_DATA = COM1_BASE + 0;
static constexpr uint16_t COM1_IER  = COM1_BASE + 1;
static constexpr uint16_t COM1_FCR  = COM1_BASE + 2;
static constexpr uint16_t COM1_LCR  = COM1_BASE + 3;
static constexpr uint16_t COM1_MCR  = COM1_BASE + 4;
static constexpr uint16_t COM1_LSR  = COM1_BASE + 5;

static inline void outb(uint16_t port, uint8_t val)
{
    __asm__ volatile("outb %0, %1" : : "a"(val), "Nd"(port));
}

static inline uint8_t inb(uint16_t port)
{
    uint8_t ret;
    __asm__ volatile("inb %1, %0" : "=a"(ret) : "Nd"(port));
    return ret;
}

void SerialInit()
{
    outb(COM1_IER, 0x00);   // Disable interrupts
    outb(COM1_LCR, 0x80);   // Enable DLAB
    outb(COM1_DATA, 0x01);  // Divisor low byte (115200 baud)
    outb(COM1_IER,  0x00);  // Divisor high byte
    outb(COM1_LCR, 0x03);   // Clear DLAB; 8N1
    outb(COM1_FCR, 0xC7);   // Enable FIFO, 14-byte trigger, clear TX/RX
    outb(COM1_MCR, 0x03);   // DTR + RTS
}

// Normal output must stop even if it entered its lock before panic began.
static volatile uint32_t g_panicInProgress = 0;

static constexpr uint32_t kSerialTailBytes = 65536;
static char g_serialTail[kSerialTailBytes];
static uint64_t g_serialTailHead;   // total bytes ever recorded

#ifdef __BROOK_KERNEL__
static bool g_serialDeferred;
static bool g_serialDrainOwned;
static uint64_t g_serialDrained;
static uint64_t g_serialWritten;
static uint64_t g_serialDroppedThrough;
static bool g_serialPendingLf;
void SerialDeferredEnable()
{
    SerialLockAcquire();
    g_serialDrained = SerialTailTotal();
    __atomic_store_n(&g_serialWritten, g_serialDrained, __ATOMIC_RELEASE);
    __atomic_store_n(&g_serialDeferred, true, __ATOMIC_RELEASE);
    SerialLockRelease();
}

static void SerialDrainOwned(uint64_t watermark)
{
    // UART ownership spans the port reads, FIFO staging and port writes.
    // The producer lock is needed only while copying bytes out of the ring.
    if (g_serialDrained >= watermark) return;
    const uint8_t status = inb(COM1_LSR);
    if (status == 0xff || !(status & 0x20)) return;
    const unsigned width = (inb(COM1_FCR) & 0xc0) == 0xc0 ? 16 : 1;

    // Take an idle lock only and stage at most one FIFO. Producers
    // can publish while the subsequent port writes run.
    uint32_t serving = __atomic_load_n(&g_serialLock.serving, __ATOMIC_ACQUIRE);
    uint32_t next = serving;
    if (!__atomic_compare_exchange_n(&g_serialLock.next, &next, serving + 1,
                                    false, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) return;
    const uint64_t head = SerialTailTotal();
    if (head - g_serialDrained > kSerialTailBytes) {
        g_serialDrained = head - kSerialTailBytes;
        __atomic_store_n(&g_serialDroppedThrough, g_serialDrained, __ATOMIC_RELEASE);
        g_serialPendingLf = false;
    }
    uint8_t bytes[16];
    const uint64_t end = head < watermark ? head : watermark;
    const unsigned count = SerialStageFifo(g_serialTail, kSerialTailBytes - 1, g_serialDrained,
                                           end, g_serialPendingLf, bytes, width);
    __atomic_fetch_add(&g_serialLock.serving, 1, __ATOMIC_RELEASE);
    for (unsigned i = 0; i < count; ++i) {
        if (__atomic_load_n(&g_panicInProgress, __ATOMIC_ACQUIRE)) return;
        outb(COM1_DATA, bytes[i]);
    }
    // Only publish bytes after writing the FIFO. An inserted CR without its
    // LF does not advance the logical cursor. TEMT is checked by the waiter.
    // If the ring lapped our watermark without staging a byte, the
    // dropped-through marker reports the loss independently of this cursor.
    __atomic_store_n(&g_serialWritten, g_serialDrained, __ATOMIC_RELEASE);
}

static void SerialTryDrain(uint64_t watermark)
{
    if (!__atomic_load_n(&g_serialDeferred, __ATOMIC_ACQUIRE) ||
        __atomic_load_n(&g_panicInProgress, __ATOMIC_ACQUIRE) ||
        __atomic_load_n(&g_serialWritten, __ATOMIC_ACQUIRE) >= watermark) return;
    // The timer can interrupt the shutdown caller, or run on another CPU.
    // Try once and let the owner finish. Never wait behind a UART owner with
    // IRQs disabled and never advance the FIFO cursor from two contexts.
    bool free = false;
    if (!__atomic_compare_exchange_n(&g_serialDrainOwned, &free, true, false,
                                     __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) return;
    SerialDrainOwned(watermark);
    __atomic_store_n(&g_serialDrainOwned, false, __ATOMIC_RELEASE);
}

void SerialDeferredDrain()
{
    SerialTryDrain(SerialTailTotal());
}

bool SerialDeferredPendingThrough(uint64_t tailPosition)
{
    if (!__atomic_load_n(&g_serialDeferred, __ATOMIC_ACQUIRE) ||
        __atomic_load_n(&g_panicInProgress, __ATOMIC_ACQUIRE)) return false;
    const uint64_t sent = __atomic_load_n(&g_serialWritten, __ATOMIC_ACQUIRE);
    const uint8_t status = inb(COM1_LSR);
    return status != 0xff && (sent < tailPosition ||
                              !(status & 0x40)); // TEMT includes the transmitter shift register.
}

static uint64_t SerialWaitCycles()
{
    uint32_t lo, hi;
    __asm__ volatile("rdtsc" : "=a"(lo), "=d"(hi));
    return (uint64_t(hi) << 32) | lo;
}

bool SerialWaitForPowerOff()
{
    constexpr uint64_t waitMs = 1000;
    constexpr uint32_t maxPolls = 1000000;
    const auto alreadyWritten = __atomic_load_n(&g_serialWritten, __ATOMIC_ACQUIRE);
    const auto watermark = SerialTailTotal();
    struct Port {
        bool deferred;
        uint64_t watermark, startMs, startCycles, cycleBudget;
        bool panic() const { return __atomic_load_n(&g_panicInProgress, __ATOMIC_ACQUIRE); }
        void progress() const { if (deferred) SerialTryDrain(watermark); }
        uint64_t written() const {
            return deferred ? __atomic_load_n(&g_serialWritten, __ATOMIC_ACQUIRE) : watermark;
        }
        uint64_t droppedThrough() const {
            return __atomic_load_n(&g_serialDroppedThrough, __ATOMIC_ACQUIRE);
        }
        uint8_t status() const { return inb(COM1_LSR); }
        bool expired() const {
            const auto nowMs = ApicTickCount();
            const auto cycles = SerialWaitCycles();
            return (nowMs >= startMs && nowMs - startMs >= waitMs) ||
                (cycleBudget && cycles >= startCycles && cycles - startCycles >= cycleBudget);
        }
        void pause() const { __asm__ volatile("pause" ::: "memory"); }
    } port{__atomic_load_n(&g_serialDeferred, __ATOMIC_ACQUIRE), watermark,
           ApicTickCount(), SerialWaitCycles(), uint64_t(ApicGetTscKhz()) * waitMs};

    return SerialAwaitDrain(port, watermark, alreadyWritten, maxPolls);
}
#endif

uint64_t SerialTailTotal()
{
    return __atomic_load_n(&g_serialTailHead, __ATOMIC_ACQUIRE);
}

uint32_t SerialTailSnapshot(char* out, uint32_t capacity)
{
    if (!out || !capacity) return 0;
    const uint64_t head = __atomic_load_n(&g_serialTailHead, __ATOMIC_ACQUIRE);
    // Leave slack so writers racing the copy rarely reach the bytes copied.
    uint64_t n = head < kSerialTailBytes - 4096 ? head : kSerialTailBytes - 4096;
    if (n > capacity) n = capacity;
    const uint64_t start = head - n;
    uint32_t skip = 0;
    if (start) {
        while (skip < n && g_serialTail[(start + skip) & (kSerialTailBytes - 1)] != '\n') ++skip;
        if (skip < n) ++skip; else skip = 0;
    }
    uint32_t used = 0;
    for (uint64_t i = start + skip; i < head; ++i) out[used++] = g_serialTail[i & (kSerialTailBytes - 1)];
    return used;
}

// Set by a fault path that halts only its own CPU (#DF, #MC; fault_guard.h)
// while the others keep running: from then on output that a declared panic
// silences or sends only to the UART is still appended to the in-memory tail,
// so lastlog (and the RAM stall record) can carry it off the machine. Never
// cleared; the machine is going down.
static volatile uint8_t g_tailAfterPanic;
void SerialTailKeepAfterPanic() { __atomic_store_n(&g_tailAfterPanic, uint8_t(1), __ATOMIC_RELEASE); }
bool SerialTailOnlyAfterPanic()
{
    return __atomic_load_n(&g_panicInProgress, __ATOMIC_ACQUIRE) && __atomic_load_n(&g_tailAfterPanic, __ATOMIC_ACQUIRE);
}
static inline void SerialTailAppend(char c)
{
    g_serialTail[__atomic_fetch_add(&g_serialTailHead, 1, __ATOMIC_RELAXED) & (kSerialTailBytes - 1)] = c;
}

void SerialPutChar(char c)
{
    if (__atomic_load_n(&g_panicInProgress,__ATOMIC_ACQUIRE)) {
        if (__atomic_load_n(&g_tailAfterPanic, __ATOMIC_ACQUIRE)) SerialTailAppend(c);
        return;
    }
    SerialTailAppend(c);
#ifdef __BROOK_KERNEL__
    if (__atomic_load_n(&g_serialDeferred, __ATOMIC_ACQUIRE)) return;
#endif
    if (c == '\n') {
        // QEMU serial stdio expects CRLF
        while ((inb(COM1_LSR) & 0x20) == 0)
            if (__atomic_load_n(&g_panicInProgress,__ATOMIC_ACQUIRE)) return;
        if (__atomic_load_n(&g_panicInProgress,__ATOMIC_ACQUIRE)) return;
        outb(COM1_DATA, '\r');
    }
    while ((inb(COM1_LSR) & 0x20) == 0)
        if (__atomic_load_n(&g_panicInProgress,__ATOMIC_ACQUIRE)) return;
    if (__atomic_load_n(&g_panicInProgress,__ATOMIC_ACQUIRE)) return;
    outb(COM1_DATA, static_cast<uint8_t>(c));
}

// Set by the panic path before printing the kernel exception dump.  When
// non-zero, any normal SerialPuts call drops its output immediately.  This
// prevents other CPUs that haven't yet been halted by SmpHaltAllAPs from
// interleaving their SCHED/CLOSE/etc. messages into the panic register
// dump and rendering it unreadable on the serial log.
static PanicSerialState g_panicSerialState;
void SerialPanicBegin() { __atomic_store_n(&g_panicInProgress,1,__ATOMIC_RELEASE); }
void SerialPanicPutChar(char c) {
    if (__atomic_load_n(&g_tailAfterPanic, __ATOMIC_ACQUIRE)) SerialTailAppend(c);
    struct Port {
        bool ready() {return (inb(COM1_LSR)&0x20)!=0;}
        void write(uint8_t b) {outb(COM1_DATA,b);}
        void pause() {__asm__ volatile("pause" ::: "memory");}
    } port;
    PanicSerialWrite(g_panicSerialState,port,c,100000);
}
void SerialPanicPuts(const char* text) {
    if(text)while(*text)SerialPanicPutChar(*text++);
}

bool SerialPanicInProgress() { return __atomic_load_n(&g_panicInProgress,__ATOMIC_ACQUIRE)!=0; }
void SerialFaultPutChar(char c) {
    struct Port {
        bool panicInProgress() {return SerialPanicInProgress();}
        void tail(char b) {SerialPutChar(b);}
        void polled(char b) {SerialPanicPutChar(b);}
    } port;
    FaultOutputPutChar(port,c);
}

// BRO-179 stress-test toggle (see serial.h). Default false = verbose.
volatile bool g_hotLogQuiet = false;

void SerialPuts(const char* str)
{
    if (!str) return;
    if (__atomic_load_n(&g_panicInProgress, __ATOMIC_ACQUIRE)) {
        // Tail only, unlocked: the lock may belong to the halted CPU.
        if (__atomic_load_n(&g_tailAfterPanic, __ATOMIC_ACQUIRE)) while (*str) SerialTailAppend(*str++);
        return;
    }
    SerialLockAcquire();
    while (*str) SerialPutChar(*str++);
    SerialLockRelease();
}

// Unlocked puts — for use inside already-locked contexts (SerialVPrintf etc.).
static void SerialPutsRaw(const char* str)
{
    if (!str) return;
    while (*str) SerialPutChar(*str++);
}

void SerialLock()  { SerialLockAcquire(); }
void SerialUnlock() { SerialLockRelease(); }

} // namespace brook

// Force-acquire serial lock for exception handler (breaks ticket ordering
// but safe since we're about to kill the process / halt).
extern "C" void ExcForceSerialLock()
{
    // Mark panic in progress — silences SerialPuts/SerialPrintf on every
    // other CPU so they can't garble the panic register dump while we
    // wait for SmpHaltAllAPs to land.
    __atomic_store_n(&brook::g_panicInProgress, 1, __ATOMIC_RELEASE);

    // Reset the ticket lock so no other CPU can acquire it.
    // Set serving = next = 0 atomically enough for our purposes.
    __atomic_store_n(&brook::g_serialLock.serving, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&brook::g_serialLock.next, 1, __ATOMIC_RELEASE);
}

// Global panic-print mutex.  Distinct from the serial ticket lock because
// ExcForceSerialLock above intentionally *resets* the ticket lock (so a
// dying CPU can't be blocked by a held ticket).  The cost is that two CPUs
// faulting at the same instant can both reset and produce interleaved
// output.  This dedicated panic lock serialises kernel-fault dumps:
// first CPU in writes a full report; later CPUs spin or skip after a
// timeout (so a single broken CPU can't deadlock the rest).
static volatile uint32_t g_panicPrintOwner = 0xFFFFFFFFu;
extern "C" bool ExcPanicLockTry(uint32_t cpuId)
{
    uint32_t expected = 0xFFFFFFFFu;
    return __atomic_compare_exchange_n(&g_panicPrintOwner, &expected, cpuId,
                                       false, __ATOMIC_ACQ_REL,
                                       __ATOMIC_ACQUIRE);
}
extern "C" bool ExcPanicLockHeldBy(uint32_t cpuId)
{
    return __atomic_load_n(&g_panicPrintOwner, __ATOMIC_ACQUIRE) == cpuId;
}

namespace brook {

// ---- Internal helper for SerialPrintf ----

static constexpr int SERIAL_PRINTF_MAX_STRING = 1024;

static void PrintPtr(unsigned long val)
{
    SerialPutsRaw("0x");
    for (int shift = 60; shift >= 0; shift -= 4) {
        int nibble = static_cast<int>((val >> shift) & 0xF);
        SerialPutChar(static_cast<char>(nibble < 10 ? '0' + nibble : 'a' + nibble - 10));
    }
}

void SerialVPrintf(const char* fmt, __builtin_va_list args)
{
    while (*fmt) {
        if (*fmt != '%') {
            SerialPutChar(*fmt++);
            continue;
        }
        fmt++;  // skip '%'
        if (*fmt == '\0') break;

        // Parse flags
        bool leftAlign = false;
        bool zeroPad   = false;
        while (*fmt == '-' || *fmt == '0') {
            if (*fmt == '-') leftAlign = true;
            if (*fmt == '0') zeroPad   = true;
            fmt++;
        }
        if (leftAlign) zeroPad = false;  // '-' overrides '0'

        // Parse width
        int width = 0;
        while (*fmt >= '0' && *fmt <= '9') {
            width = width * 10 + (*fmt - '0');
            fmt++;
        }
        if (*fmt == '\0') break;

        // Parse 'l' length modifier
        bool isLong = false;
        if (*fmt == 'l') { isLong = true; fmt++; }
        if (*fmt == '\0') break;

        // Temporary buffer for formatted number/string
        char buf[24];
        int len = 0;

        switch (*fmt) {
            case 's': {
                const char* s = __builtin_va_arg(args, const char*);
                if (!s) s = "(null)";
                // Serial output must never walk arbitrarily far through kernel
                // memory just because a diagnostic string lost its terminator.
                const char* p = s;
                while (*p && len < SERIAL_PRINTF_MAX_STRING) { ++p; ++len; }
                // Pad right (left-align: print string then spaces)
                if (!leftAlign) { for (int i = len; i < width; ++i) SerialPutChar(' '); }
                for (int i = 0; i < len; ++i) SerialPutChar(s[i]);
                if (leftAlign) { for (int i = len; i < width; ++i) SerialPutChar(' '); }
                break;
            }
            case 'd': {
                long val;
                if (isLong) val = __builtin_va_arg(args, long);
                else        val = static_cast<long>(__builtin_va_arg(args, int));
                bool neg = val < 0;
                unsigned long uval = neg ? static_cast<unsigned long>(-val) : static_cast<unsigned long>(val);
                len = 0;
                if (uval == 0) { buf[len++] = '0'; }
                else { while (uval > 0) { buf[len++] = static_cast<char>('0' + (uval % 10)); uval /= 10; } }
                int totalLen = len + (neg ? 1 : 0);
                if (!leftAlign && !zeroPad) { for (int i = totalLen; i < width; ++i) SerialPutChar(' '); }
                if (neg) SerialPutChar('-');
                if (!leftAlign && zeroPad) { for (int i = totalLen; i < width; ++i) SerialPutChar('0'); }
                while (len > 0) SerialPutChar(buf[--len]);
                if (leftAlign) { for (int i = totalLen; i < width; ++i) SerialPutChar(' '); }
                break;
            }
            case 'u': {
                unsigned long val;
                if (isLong) val = __builtin_va_arg(args, unsigned long);
                else        val = static_cast<unsigned long>(__builtin_va_arg(args, unsigned int));
                len = 0;
                if (val == 0) { buf[len++] = '0'; }
                else { while (val > 0) { buf[len++] = static_cast<char>('0' + (val % 10)); val /= 10; } }
                char padChar = zeroPad ? '0' : ' ';
                if (!leftAlign) { for (int i = len; i < width; ++i) SerialPutChar(padChar); }
                while (len > 0) SerialPutChar(buf[--len]);
                if (leftAlign) { for (int i = len; i < width; ++i) SerialPutChar(' '); }
                break;
            }
            case 'x': {
                unsigned long val;
                if (isLong) val = __builtin_va_arg(args, unsigned long);
                else        val = static_cast<unsigned long>(__builtin_va_arg(args, unsigned int));
                len = 0;
                if (val == 0) { buf[len++] = '0'; }
                else { while (val > 0) { int n = static_cast<int>(val & 0xF); buf[len++] = static_cast<char>(n < 10 ? '0' + n : 'a' + n - 10); val >>= 4; } }
                char padChar = zeroPad ? '0' : ' ';
                if (!leftAlign) { for (int i = len; i < width; ++i) SerialPutChar(padChar); }
                while (len > 0) SerialPutChar(buf[--len]);
                if (leftAlign) { for (int i = len; i < width; ++i) SerialPutChar(' '); }
                break;
            }
            case 'p': {
                void* ptr = __builtin_va_arg(args, void*);
                PrintPtr(reinterpret_cast<unsigned long>(ptr));
                break;
            }
            case 'c': {
                int c = __builtin_va_arg(args, int);
                SerialPutChar(static_cast<char>(c));
                break;
            }
            case '%': {
                SerialPutChar('%');
                break;
            }
            default: {
                SerialPutChar('%');
                if (isLong) SerialPutChar('l');
                SerialPutChar(*fmt);
                break;
            }
        }
        fmt++;
    }
}

void SerialPrintf(const char* fmt, ...)
{
    __builtin_va_list args;
    if (__atomic_load_n(&g_panicInProgress, __ATOMIC_ACQUIRE)) {
        // Tail only, unlocked (SerialPutChar appends while panicking only
        // when the tail is kept): the lock may belong to the halted CPU.
        if (!__atomic_load_n(&g_tailAfterPanic, __ATOMIC_ACQUIRE)) return;
        __builtin_va_start(args, fmt);
        SerialVPrintf(fmt, args);
        __builtin_va_end(args);
        return;
    }
    __builtin_va_start(args, fmt);
    SerialLockAcquire();
    SerialVPrintf(fmt, args);
    SerialLockRelease();
    __builtin_va_end(args);
}

} // namespace brook
