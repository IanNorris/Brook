#include "stress.h"

#include <assert.h>
#include <stdint.h>
#include <string.h>

#define MIB UINT64_C(1048576)

int main(void)
{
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
