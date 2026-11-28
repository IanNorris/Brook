#include <cassert>
#include <cstdio>
#include <cstring>
#include "../../kernel/src/thread_diag.h"
using namespace brook;

static const char* Name(uint64_t nr) { return nr == 24 ? "sched_yield" : nr == 0 ? "read" : nullptr; }

int main() {
    // In-syscall stamp.
    assert(!ThreadDiagIsInSyscall(0));
    const uint64_t stamp = 1000 | ThreadDiagInSyscall;
    assert(ThreadDiagIsInSyscall(stamp) && ThreadDiagIsInSyscall(ThreadDiagInSyscall));
    assert(ThreadDiagElapsedMs(stamp, 1250) == 250 && ThreadDiagElapsedMs(0, 1250) == 0);
    assert(ThreadDiagElapsedMs(stamp, 900) == 0);

    // Slots.
    assert(ThreadDiagSlot(0) == 0 && ThreadDiagSlot(511) == 511);
    assert(ThreadDiagSlot(512) == ThreadDiagSyscallSlots && ThreadDiagSlot(0xAFF) == ThreadDiagSyscallSlots);
    assert(ThreadDiagSlot(0xB00) == 512 && ThreadDiagSlot(0xBFF) == 767 && ThreadDiagSlot(0xC00) == ThreadDiagSyscallSlots);
    assert(ThreadDiagSlot(~0ull) == ThreadDiagSyscallSlots);
    for (uint32_t i = 0; i < ThreadDiagSyscallSlots; ++i) assert(ThreadDiagSlot(ThreadDiagSlotNr(i)) == i);

    // Comm writes and view.
    char comm[ThreadDiagCommLen];
    ThreadDiagCommFromWrite("dxvk-submit\n", 12, comm); assert(!strcmp(comm, "dxvk-submit"));
    ThreadDiagCommFromWrite("0123456789abcdefXYZ", 19, comm); assert(!strcmp(comm, "0123456789abcde"));
    ThreadDiagCommFromWrite("ab\0cd", 5, comm); assert(!strcmp(comm, "ab"));
    ThreadDiagCommFromWrite("", 0, comm); assert(!comm[0]);
    ThreadDiagComm("", "wine64-preloader_t", comm); assert(!strcmp(comm, "wine64-preloade"));
    ThreadDiagComm("dxvk-cs", "wine64", comm); assert(!strcmp(comm, "dxvk-cs"));

    // Histogram: sorted by count, ties by number, Brook block mapped back.
    uint32_t counts[ThreadDiagSyscallSlots] = {};
    counts[24] = 900; counts[0] = 5; counts[7] = 5; counts[ThreadDiagSlot(0xB10)] = 40;
    char buf[512];
    uint32_t n = ThreadDiagFormatHistogram(counts, 1500, 24, 3, Name, buf, sizeof(buf));
    assert(n == strlen(buf));
    assert(!strcmp(buf, "# total 950 window_ms 1500 current 24 for_ms 3\n"
                        "24 900 sched_yield\n2832 40\n0 5 read\n7 5\n"));
    n = ThreadDiagFormatHistogram(counts, 0, ~0ull, 0, Name, buf, sizeof(buf));
    assert(!strncmp(buf, "# total 950 window_ms 0 current -1\n", 35));
    // Truncation at whole lines.
    char small[70];
    n = ThreadDiagFormatHistogram(counts, 1500, 24, 3, Name, small, sizeof(small));
    assert(n == strlen(small) && small[n - 1] == '\n' && !strstr(small, "2832"));
    uint32_t zero[ThreadDiagSyscallSlots] = {};
    n = ThreadDiagFormatHistogram(zero, 5, ~0ull, 0, Name, buf, sizeof(buf));
    assert(!strcmp(buf, "# total 0 window_ms 5 current -1\n"));

    // Rate limiter: 200/s, suppressed count reported when the next window opens.
    StraceKlogLimiter limiter{};
    uint32_t reported = 0, admitted = 0;
    for (int i = 0; i < 1000; ++i) { if (StraceKlogAdmit(limiter, 5000 + i / 10, 200, &reported)) ++admitted; assert(!reported); }
    assert(admitted == 200 && limiter.suppressed == 800);
    assert(StraceKlogAdmit(limiter, 6000, 200, &reported) && reported == 800);
    assert(StraceKlogAdmit(limiter, 6001, 200, &reported) && !reported);
    assert(StraceKlogAdmit(limiter, 3000, 200, &reported) && !reported); // clock regress opens a window
    StraceKlogLimiter fresh{};
    assert(StraceKlogAdmit(fresh, 0, 200, &reported) && !reported);
    puts("test_thread_diag: OK");
    return 0;
}
