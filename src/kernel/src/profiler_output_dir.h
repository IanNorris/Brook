#pragma once

#include <stdint.h>

namespace brook {

inline constexpr uint32_t ProfilerOutputDirCapacity = 96;
inline constexpr const char ProfilerDefaultOutputDir[] = "/data/home";

inline int ProfilerOutputDir(const char* requested, char (&out)[ProfilerOutputDirCapacity])
{
    const char* path = requested ? requested : ProfilerDefaultOutputDir;
    if (path[0] != '/') return -22;

    uint32_t length = 0;
    for (; path[length]; ++length) {
        const auto ch = static_cast<unsigned char>(path[length]);
        if (length + 1 >= ProfilerOutputDirCapacity || ch < 33 || ch > 126) return -22;
    }
    while (length > 1 && path[length - 1] == '/') --length;
    for (uint32_t i = 0; i < length; ++i) out[i] = path[i];
    out[length] = '\0';
    return 0;
}

template <typename Find, typename Make>
int ProfilerResolveOutputDir(bool explicitDirectory, Find find, Make make)
{
    const int result = find();
    if (result != -2 || !explicitDirectory) return result;
    const int created = make();
    if (created && created != -17) return created;
    // Check type/permissions after creation, including an EEXIST race.
    return find();
}

}
