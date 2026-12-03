#define _GNU_SOURCE
#include "stress.h"

#include <assert.h>
#include <stdint.h>
#include <string.h>

#define MIB UINT64_C(1048576)

static void test_online_cpus(void)
{
    char stat[] =
        "cpu 11 0 0 12\n"
        "cpu0 1 0 0 2\n"
        "cpu5 0 0 0 0\n"
        "cpu19 10 0 0 10\n"
        "cpu19 10 0 0 10\n"
        "cpu11extra 10 0 0 10\n"
        "cpu-1 1 0 0 1\n"
        "cpu7 1 bad 0 1\n"
        "ctxt 0\n";
    FILE *file = fmemopen(stat, sizeof(stat) - 1, "r");
    assert(file);
    assert(stress_count_online_cpus(file, NULL) == 3);
    rewind(file);
    cpu_set_t affinity;
    CPU_ZERO(&affinity);
    CPU_SET(5, &affinity);
    CPU_SET(19, &affinity);
    CPU_SET(20, &affinity);
    assert(stress_count_online_cpus(file, &affinity) == 2);
    rewind(file);
    CPU_ZERO(&affinity);
    CPU_SET(11, &affinity);
    assert(stress_count_online_cpus(file, &affinity) == 0);
    assert(stress_count_online_cpus(file, &affinity) == -1);
    fclose(file);
}

int main(void)
{
    test_online_cpus();
    struct stress_config config;
    char error[128];
    assert(stress_preset("storm", 12, &config) == 0);
    assert(config.cpu_percent == 100 && config.workers == 48 && config.wakes_per_second == 10000);
    assert(stress_validate(&config, 12, 0, error, sizeof(error)) == 0);
    config.memory_mib = 1024;
    assert(stress_validate(&config, 12, 2048 * MIB, error, sizeof(error)) == 0);
    assert(stress_validate(&config, 12, 2048 * MIB - 1, error, sizeof(error)) == -1);
    assert(strstr(error, "half of MemAvailable"));
    assert(stress_validate(&config, 12, 0, error, sizeof(error)) == -1);
    config.memory_mib = 1025;
    assert(stress_validate(&config, 12, UINT64_MAX, error, sizeof(error)) == -1);
    config.memory_mib = 0;
    config.workers = 49;
    assert(stress_validate(&config, 12, 0, error, sizeof(error)) == -1);
    config.workers = 48;
    config.duration_sec = STRESS_MAX_DURATION;
    assert(stress_validate(&config, 12, 0, error, sizeof(error)) == 0);
    ++config.duration_sec;
    assert(stress_validate(&config, 12, 0, error, sizeof(error)) == -1);
    assert(stress_preset("unknown", 12, &config) == -1);
}
