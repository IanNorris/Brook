#include "profiler_output_dir.h"
#include <cassert>
#include <cstring>
#include <string>

int main()
{
    using brook::ProfilerOutputDir;
    using brook::ProfilerOutputDirCapacity;
    using brook::ProfilerResolveOutputDir;
    char output[ProfilerOutputDirCapacity]{};
    assert(ProfilerOutputDir(nullptr, output) == 0 && std::strcmp(output, "/data/home") == 0);
    assert(ProfilerOutputDir("/tmp/proof///", output) == 0 && std::strcmp(output, "/tmp/proof") == 0);
    assert(ProfilerOutputDir("/", output) == 0 && std::strcmp(output, "/") == 0);
    assert(ProfilerOutputDir("relative", output) == -22);
    assert(ProfilerOutputDir("/tmp/not allowed", output) == -22);
    assert(ProfilerOutputDir("/tmp/bad\npath", output) == -22);
    const std::string maximum = "/" + std::string(ProfilerOutputDirCapacity - 2, 'a');
    assert(ProfilerOutputDir(maximum.c_str(), output) == 0);
    assert(ProfilerOutputDir((maximum + 'b').c_str(), output) == -22);

    for (int error : {0, -2, -13, -20, -30}) {
        for (bool explicitDirectory : {false, true}) {
            int finds = 0, makes = 0;
            const int result = ProfilerResolveOutputDir(explicitDirectory,
                [&] { return ++finds == 1 ? error : 0; },
                [&] { ++makes; return 0; });
            const bool creates = explicitDirectory && error == -2;
            assert(result == (creates ? 0 : error));
            assert(finds == (creates ? 2 : 1));
            assert(makes == creates);
        }
    }

    for (int mkdirError : {0, -17, -2, -13, -30}) {
        int finds = 0;
        const int result = ProfilerResolveOutputDir(true, [&] { return ++finds == 1 ? -2 : -20; },
                                                   [&] { return mkdirError; });
        const bool rechecked = mkdirError == 0 || mkdirError == -17;
        assert(result == (rechecked ? -20 : mkdirError));
        assert(finds == (rechecked ? 2 : 1));
    }
}
