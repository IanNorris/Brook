// Clock arithmetic for brook-gpu-clock-probe, kept apart from Vulkan so stats_test.c can check it.
#pragma once
#include <stdint.h>
#include <stdlib.h>

struct Sample { uint32_t iterations; uint64_t cycles; double ns; };

// A run is clean when its cycles per iteration is within this of the best run seen: more means
// the workgroup was preempted, migrated or starved while the counter kept going.
static const double CleanTolerance = 0.03;
// The ratio and the difference estimates must agree this closely for the self-check to pass.
static const double AgreementLimitPct = 5.0;

struct ClockSummary {
    double ratioP50, ratioMax, diffP50, bestCyclesPerIteration, agreementPct;
    unsigned clean, pairs; int selfCheckOk;
};

static inline double clock_mhz(uint64_t cycles, double ns) { return ns > 0.0 ? (double)cycles * 1000.0 / ns : 0.0; }

static inline double cycles_per_iteration(const struct Sample* s)
{
    return s->iterations ? (double)s->cycles / s->iterations : 0.0;
}

static int compare_doubles(const void* a, const void* b)
{
    const double x = *(const double*)a, y = *(const double*)b;
    return (x > y) - (x < y);
}

static inline double median(double* v, unsigned n)
{
    if (!n) return 0.0;
    qsort(v, n, sizeof *v, compare_doubles);
    return n % 2 ? v[n / 2] : 0.5 * (v[n / 2 - 1] + v[n / 2]);
}

// one[i] runs N iterations and two[i] 2N, back to back. The ratio estimate is the 2N run's
// cycles over its bracketing timestamps (a little low: it includes launch overhead); the
// difference estimate (cycles2N - cyclesN) / (ns2N - nsN) cancels that fixed overhead.
static inline struct ClockSummary clock_summarise(const struct Sample* one, const struct Sample* two, unsigned pairs)
{
    struct ClockSummary s = { 0 };
    s.pairs = pairs;
    // Best (lowest) cycles per iteration for each loop length: fixed overhead makes the N runs
    // a little higher than the 2N runs, so each length is compared with its own best.
    double bestOne = 0.0, bestTwo = 0.0;
    for (unsigned i = 0; i < pairs; ++i) {
        const double a = cycles_per_iteration(&one[i]), b = cycles_per_iteration(&two[i]);
        if (a > 0.0 && (bestOne == 0.0 || a < bestOne)) bestOne = a;
        if (b > 0.0 && (bestTwo == 0.0 || b < bestTwo)) bestTwo = b;
    }
    s.bestCyclesPerIteration = bestTwo;
    double* ratio = calloc(pairs ? pairs : 1, sizeof *ratio);
    double* diff = calloc(pairs ? pairs : 1, sizeof *diff);
    unsigned nd = 0;
    for (unsigned i = 0; i < pairs; ++i) {
        const double a = cycles_per_iteration(&one[i]), b = cycles_per_iteration(&two[i]);
        if (bestOne <= 0.0 || bestTwo <= 0.0 || a > bestOne * (1.0 + CleanTolerance) || b > bestTwo * (1.0 + CleanTolerance)) continue;
        const double r = clock_mhz(two[i].cycles, two[i].ns);
        ratio[s.clean++] = r;
        if (r > s.ratioMax) s.ratioMax = r;
        const double dns = two[i].ns - one[i].ns;
        if (dns > 0.0 && two[i].cycles > one[i].cycles) diff[nd++] = clock_mhz(two[i].cycles - one[i].cycles, dns);
    }
    s.ratioP50 = median(ratio, s.clean);
    s.diffP50 = median(diff, nd);
    s.agreementPct = s.diffP50 > 0.0 ? 100.0 * (s.diffP50 > s.ratioP50 ? s.diffP50 - s.ratioP50 : s.ratioP50 - s.diffP50) / s.diffP50 : 100.0;
    const unsigned needed = pairs / 2 > 2 ? pairs / 2 : 2;
    s.selfCheckOk = s.clean >= needed && nd >= needed && s.agreementPct <= AgreementLimitPct;
    free(ratio); free(diff);
    return s;
}
