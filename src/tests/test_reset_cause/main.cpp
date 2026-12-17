// Decode helpers for the boot-time reset-cause snapshot (reset_cause.h):
// MCA bank classification and the PCH reset/power-failure flag list.
#ifndef BROOK_HOST_TEST
#define BROOK_HOST_TEST 1
#endif
#include "reset_cause.h"
#include <cassert>
#include <cstdio>
#include <cstring>

using namespace brook;

static void TestMca() {
    assert(mca::BankCount(0x0c000c0a) == 10);  // MCG_CAP of a Coffee Lake desktop: 10 banks
    assert(mca::BankCount(0xff) == mca::kMaxBanks);
    assert(!strcmp(mca::Severity(0), "-"));
    // Corrected memory read error: VAL|EN, MCACOD 0x009f.
    const uint64_t corrected = mca::kStatusValid | mca::kStatusEnabled | 0x009f;
    assert(!strcmp(mca::Severity(corrected), "ce"));
    assert(mca::McaCode(corrected) == 0x9f);
    // Uncorrected with processor context corrupt: fatal (shutdown follows).
    const uint64_t fatal = mca::kStatusValid | mca::kStatusUncorrected | mca::kStatusContextCorrupt |
                           mca::kStatusEnabled | (uint64_t(0x0800) << 16) | 0x0400;
    assert(!strcmp(mca::Severity(fatal), "fatal"));
    assert(mca::ModelCode(fatal) == 0x0800 && mca::McaCode(fatal) == 0x0400);
    assert(!strcmp(mca::Severity(fatal & ~mca::kStatusContextCorrupt), "uc"));
}

static void TestPchFlags() {
    assert(!strcmp(pch::Decode(0, 0, false, 0, false, 0).text, "none"));
    assert(!strcmp(pch::Decode(pch::kGblRstSts | pch::kHostRstSts, 0, false, 0, false, 0).text,
                   "GBL_RST_STS HOST_RST_STS"));
    assert(!strcmp(pch::Decode(pch::kPwrFlrA, pch::kPwrFlrB, true, pch::kPwrBtnOverride, true,
                               pch::kSecondTimeout).text,
                   "PWR_FLR PWR_FLR_B PWRBTNOR_STS SECOND_TO_STS"));
    // Status words that could not be read are not decoded.
    assert(!strcmp(pch::Decode(0, 0, false, 0xffff, false, 0xffff).text, "none"));
    // Every flag at once still fits and stays terminated.
    const auto all = pch::Decode(0xffffffff, 0xffffffff, true, 0xffff, true, 0xffff);
    assert(strlen(all.text) < sizeof(all.text) && strstr(all.text, "BOOT_STS"));
}

int main() {
    TestMca();
    TestPchFlags();
    std::puts("test_reset_cause: OK");
    return 0;
}
