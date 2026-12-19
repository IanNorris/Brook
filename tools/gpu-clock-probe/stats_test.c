// Host test for the probe's clock arithmetic (built and run by default.nix).
#include <math.h>
#include <stdio.h>
#include "stats.h"

static int failures;
#define EXPECT(c) do { if (!(c)) { printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #c); ++failures; } } while (0)

// A GPU at mhz running cpi cycles per iteration, with a fixed launch overhead in ns.
static struct Sample simulate(uint32_t iterations, double mhz, double cpi, double overheadNs)
{
    const uint64_t cycles = (uint64_t)(iterations * cpi);
    struct Sample s = { iterations, cycles, (double)cycles * 1000.0 / mhz + overheadNs };
    return s;
}

int main(void)
{
    EXPECT(fabs(clock_mhz(1515000, 1e6) - 1515.0) < 1e-9);
    EXPECT(clock_mhz(1, 0.0) == 0.0);

    struct Sample one[8], two[8];
    for (unsigned i = 0; i < 8; ++i) { one[i] = simulate(1000000, 1515.0, 4.0, 20000.0); two[i] = simulate(2000000, 1515.0, 4.0, 20000.0); }
    struct ClockSummary s = clock_summarise(one, two, 8);
    EXPECT(s.clean == 8 && s.selfCheckOk);
    EXPECT(fabs(s.diffP50 - 1515.0) < 0.5);            // the difference cancels the overhead
    EXPECT(s.ratioP50 < 1515.0 && s.ratioP50 > 1500.0); // the ratio is slightly low
    EXPECT(fabs(s.bestCyclesPerIteration - 4.0) < 1e-9);

    // Two preempted samples: their cycles per iteration rise, so they are not clean.
    two[2].cycles = (uint64_t)(two[2].cycles * 1.4); two[2].ns *= 1.4;
    one[5].cycles = (uint64_t)(one[5].cycles * 1.2); one[5].ns *= 1.2;
    s = clock_summarise(one, two, 8);
    EXPECT(s.clean == 6 && s.selfCheckOk && fabs(s.diffP50 - 1515.0) < 0.5);

    // A counter that does not scale with the loop (hoisted reads, or a ns timer by mistake) has
    // no useful difference: the self-check must fail.
    for (unsigned i = 0; i < 8; ++i) { one[i] = (struct Sample){ 1000000, 3000000, 2e6 }; two[i] = (struct Sample){ 2000000, 3000000, 4e6 }; }
    s = clock_summarise(one, two, 8);
    EXPECT(!s.selfCheckOk);

    // Fixed overhead in cycles (N runs 10% above 2N per iteration) must not make every pair unclean.
    for (unsigned i = 0; i < 8; ++i) { one[i] = (struct Sample){ 1000000, 4400000, 4400000 / 1.5 }; two[i] = (struct Sample){ 2000000, 8400000, 8400000 / 1.5 }; }
    s = clock_summarise(one, two, 8);
    EXPECT(s.clean == 8 && s.selfCheckOk && fabs(s.diffP50 - 1500.0) < 0.5);

    // Too few clean pairs fails too.
    s = clock_summarise(one, two, 0);
    EXPECT(!s.selfCheckOk && s.clean == 0);

    printf(failures ? "GPU_CLOCK_STATS_TEST_FAIL\n" : "GPU_CLOCK_STATS_TEST_PASS\n");
    return failures != 0;
}
