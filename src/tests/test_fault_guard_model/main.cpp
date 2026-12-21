// Fault guard pure logic (kernel/src/fault_guard_model.h): breadcrumb ring,
// kernel-half snapshot and comparison, the CR3 guard verdicts, machine-check
// decisions, IST canaries and the fatal-path flush condition.
#include <cstdint>
#include <cstdio>
#include <cstring>
#include "../../kernel/src/fault_guard_model.h"
using namespace brook::faultguard;
namespace { int failures = 0; }
#define CHECK(x) do { if (!(x)) { std::fprintf(stderr, "fault guard line %d: %s\n", __LINE__, #x); ++failures; } } while (0)

namespace {

CrumbEntry Entry(uint64_t a)
{
    CrumbEntry e{};
    e.a = a;
    e.kind = static_cast<uint8_t>(Crumb::Switch);
    return e;
}

void Crumbs()
{
    static CrumbRing ring{};
    CrumbEntry out{};
    CHECK(!CrumbAt(ring, 0, out));
    for (uint64_t i = 1; i <= 5; ++i) CrumbPush(ring, Entry(i));
    CHECK(CrumbAt(ring, 0, out) && out.a == 5);  // newest first
    CHECK(CrumbAt(ring, 4, out) && out.a == 1);
    CHECK(!CrumbAt(ring, 5, out));
    for (uint64_t i = 6; i <= 100; ++i) CrumbPush(ring, Entry(i));
    CHECK(CrumbAt(ring, 0, out) && out.a == 100);
    CHECK(CrumbAt(ring, CrumbsPerCpu - 1, out) && out.a == 100 - CrumbsPerCpu + 1);
    CHECK(!CrumbAt(ring, CrumbsPerCpu, out));  // older entries were overwritten
    CHECK(!std::strcmp(CrumbName(uint8_t(Crumb::Cr3Reject)), "cr3_reject"));
    CHECK(!std::strcmp(CrumbName(200), "?"));
}

struct Tables {
    alignas(4096) uint64_t master[512];
    alignas(4096) uint64_t user[512];
};

void FillMaster(Tables& t)
{
    std::memset(&t, 0, sizeof(t));
    t.master[256] = 0x1000003;   // direct map
    t.master[384] = 0x2000003;   // vmalloc
    t.master[385] = 0x3000003;   // heap
    t.master[511] = 0x4000003;   // kernel image
    t.master[300] = 0x5000002;   // not present: not a slot
    std::memcpy(t.user + 256, t.master + 256, 256 * sizeof(uint64_t));
    t.user[0] = 0x9000007;       // user half is never compared
}

void Slots()
{
    static Tables t;
    FillMaster(t);
    KernelSlots a{}, b{};
    KernelSlotsBuild(t.master, a);
    CHECK(a.count == 4 && !a.overflow);
    CHECK(a.slot[0].index == 256 && a.slot[3].index == 511);
    KernelSlotsBuild(t.master, b);
    CHECK(KernelSlotsEqual(a, b));
    CHECK(KernelHalfMismatch(t.user, a) == -1);
    t.user[384] |= 0x20;         // accessed bit set by the CPU in this copy
    t.user[385] |= 0x40;         // ignored bit
    CHECK(KernelHalfMismatch(t.user, a) == -1);
    t.user[385] = 0x3001003;     // a different table
    CHECK(KernelHalfMismatch(t.user, a) == 2);
    t.user[385] = 0;             // missing
    CHECK(KernelHalfMismatch(t.user, a) == 2);
    t.master[257] = 0x6000003;   // a new kernel slot
    KernelSlotsBuild(t.master, b);
    CHECK(b.count == 5 && !KernelSlotsEqual(a, b));
    t.master[257] = 0;
    t.master[511] |= 0x20;
    KernelSlotsBuild(t.master, b);
    CHECK(KernelSlotsEqual(a, b));
    for (uint32_t i = 256; i < 512; ++i) t.master[i] = (uint64_t(i) << 12) | 3;
    KernelSlotsBuild(t.master, b);
    CHECK(b.count == MaxKernelSlots && b.overflow);
}

void Cr3()
{
    static Tables t;
    FillMaster(t);
    KernelSlots slots{};
    KernelSlotsBuild(t.master, slots);
    const uint64_t kernelRoot = 0x100000, userRoot = 0x7e34c000;
    Cr3Inputs in{userRoot, kernelRoot, userRoot, true, t.user};
    int slot = 7;
    CHECK(Cr3Check(in, slots, &slot) == Cr3Verdict::Ok && slot == -1);
    in.cr3 = kernelRoot;           // exec on the kernel root: no task root needed
    in.taskRoot = 0;
    CHECK(Cr3Check(in, slots) == Cr3Verdict::Ok);
    in.cr3 = userRoot | 0x18;      // PWT/PCD allowed
    in.taskRoot = userRoot;
    CHECK(Cr3Check(in, slots) == Cr3Verdict::Ok);
    in.cr3 = userRoot | 0x1;       // PCID bits without PCID
    CHECK(Cr3Check(in, slots) == Cr3Verdict::BadBits);
    in.cr3 = 1ull << 60;
    CHECK(Cr3Check(in, slots) == Cr3Verdict::BadBits);
    in.cr3 = 0x7e350000;           // someone else's (or a freed) root
    CHECK(Cr3Check(in, slots) == Cr3Verdict::WrongSpace);
    in.cr3 = userRoot;
    in.taskRoot = 0;               // a kernel thread must stay on the kernel root
    CHECK(Cr3Check(in, slots) == Cr3Verdict::WrongSpace);
    in.taskRoot = userRoot;
    in.tagIsPageTable = false;     // freed and reused frame
    CHECK(Cr3Check(in, slots) == Cr3Verdict::NotPageTable);
    in.tagIsPageTable = true;
    t.user[511] = 0;               // kernel image unmapped in this copy
    CHECK(Cr3Check(in, slots, &slot) == Cr3Verdict::KernelHalf && slot == 3);
    in.pml4 = nullptr;             // frame outside the direct map: not read
    CHECK(Cr3Check(in, slots) == Cr3Verdict::Ok);
    CHECK(!std::strcmp(Cr3VerdictName(Cr3Verdict::NotPageTable), "not_page_table"));
}

void MachineCheck()
{
    const uint64_t valid = McStatusVal;
    CHECK(!McBankFatal(0));
    CHECK(!McBankFatal(valid));                          // corrected
    CHECK(!McBankFatal(valid | McStatusUc));             // uncorrected, not enabled (UCNA)
    CHECK(McBankFatal(valid | McStatusUc | McStatusEn));
    CHECK(McBankFatal(valid | McStatusPcc));
    CHECK(!McBankFatal(McStatusPcc));                    // not valid
    const uint64_t live = McgStatusMcip | McgStatusRipv;
    CHECK(McDecide(0, false, false) == McAction::Halt);  // int $18 (software)
    CHECK(McDecide(McgStatusMcip, false, false) == McAction::Halt);  // context lost
    CHECK(McDecide(live, false, false) == McAction::Return);         // corrected, broadcast
    CHECK(McDecide(live, true, false) == McAction::Return);          // another CPU owns it
    CHECK(McDecide(live, true, true) == McAction::Halt);
}

void Canary()
{
    uint64_t stack[16] = {};
    CHECK(!IstCanaryIntact(stack));
    IstCanaryWrite(stack);
    CHECK(IstCanaryIntact(stack));
    stack[IstCanaryWords - 1] ^= 1;
    CHECK(!IstCanaryIntact(stack));
}

void Flush()
{
    CHECK(!FlushDone(~0ull, 0));
    CHECK(!FlushDone(99, 100));   // a record cut before the report
    CHECK(FlushDone(100, 100));
    CHECK(FlushDone(250, 100));
}

} // namespace

int main()
{
    Crumbs();
    Slots();
    Cr3();
    MachineCheck();
    Canary();
    Flush();
    if (failures) return 1;
    std::puts("test_fault_guard_model: ok");
    return 0;
}
