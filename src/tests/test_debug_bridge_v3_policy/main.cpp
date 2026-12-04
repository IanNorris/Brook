#include <cassert>
#include <cstring>

#include "debug_bridge_v3_policy.h"
#include "debug_bridge_ro_policy.h"

int main()
{
    const auto allowed = [](const char* command, unsigned operation) {
        return brook::DebugBridgeV3CommandAllowed(command, std::strlen(command), operation);
    };
    assert(allowed("@17 bridge hardware caps\n", 0));
    assert(allowed("@17 bridge hardware caps\n", 1));
    assert(allowed("@17 bridge hardware logs 0 16\n", 1));
    assert(!allowed("@17 bridge hardware logs 0 16\n", 0));
    assert(!allowed("@17 bridge hardware caps \n", 0));
    assert(!allowed("@17 bridge hardware caps\n", 2));
    assert(!allowed("bridge hardware caps\n", 0));
    assert(!allowed("@17 bridge hardware caps", 0));
    assert(!allowed("@17 bridge hardware caps\r\n", 0));
    assert(!allowed("@17 bridge hardware caps\n@18 bridge hardware caps\n", 1));
    assert(!allowed("@17 @18 bridge hardware caps\n", 1));
    assert(!allowed("@17  bridge hardware caps\n", 1));
    assert(!allowed("@17 \n", 1));
    assert(!allowed("@x bridge hardware caps\n", 1));
    assert(allowed("@12345678901234567890123 bridge hardware caps\n", 0));
    assert(!allowed("@123456789012345678901234 bridge hardware caps\n", 0));
    constexpr char embeddedZero[] = "@17 bridge hardware caps\0\n";
    assert(!brook::DebugBridgeV3CommandAllowed(embeddedZero, sizeof(embeddedZero) - 1, 1));
    char largest[brook::DebugBridgeV3CommandBytes + 1];
    std::memset(largest, 'a', sizeof(largest));
    std::memcpy(largest, "@1 ", 3);
    largest[sizeof(largest) - 2] = '\n';
    assert(brook::DebugBridgeV3CommandAllowed(largest, sizeof(largest) - 1, 1));
    assert(!brook::DebugBridgeV3CommandAllowed(largest, sizeof(largest), 1));
    using brook::DebugRoClassify;
    using brook::DebugRoKind;
    assert(DebugRoClassify("bridge hardware caps")==DebugRoKind::Inspect);
    assert(DebugRoClassify("bridge hardware tpm info")==DebugRoKind::Inspect);
    assert(DebugRoClassify("bridge hardware tpm info extra")==DebugRoKind::Denied);
    assert(DebugRoClassify("bridge hardware tpm shutdown")==DebugRoKind::Denied);
    assert(DebugRoClassify("bridge hardware logs 0 64")==DebugRoKind::Inspect);
    assert(DebugRoClassify("bridge hardware pci 0 16")==DebugRoKind::Inspect);
    assert(DebugRoClassify("bridge ui windows 00000000000000000000000000000000")==DebugRoKind::Inspect);
    assert(DebugRoClassify("bridge ui windows 0")==DebugRoKind::Denied);
    assert(DebugRoClassify("bridge hardware logs 0 65")==DebugRoKind::Denied);
    assert(DebugRoClassify("bridge hardware logs 0 10 tail")==DebugRoKind::Denied);
    assert(DebugRoClassify("bridge hardware pci 4294967296 2")==DebugRoKind::Denied);
    assert(DebugRoClassify("bridge frame request")==DebugRoKind::Denied);
    assert(DebugRoClassify("bridge job cancel 1")==DebugRoKind::Denied);
    assert(DebugRoClassify("bridge guard ffffffffffffffffffffffffffffffff bridge run /bin/sh")==DebugRoKind::Denied);
    assert(DebugRoClassify("bridge guard ffffffffffffffffffffffffffffffff bridge stats")==DebugRoKind::Inspect);
    assert(DebugRoClassify("bridge ro fetch 0 1 /tmp/brook-desktop-stats.json")==DebugRoKind::Fetch);
    assert(DebugRoClassify("bridge ro frame request 0 0 0")==DebugRoKind::Frame);
    using brook::DebugRoArtifactAllowed;
    assert(DebugRoArtifactAllowed("/tmp/brook-desktop-stats.json"));
    assert(DebugRoArtifactAllowed("/tmp/brook-stamps-nvk.json"));
    assert(DebugRoArtifactAllowed("/tmp/prof/frame.json"));
    assert(DebugRoArtifactAllowed("/tmp/PROF_20261203_170000.TXT"));
    assert(DebugRoArtifactAllowed("/data/home/aq-i/README.txt"));
    assert(DebugRoArtifactAllowed("/data/home/prof/profile.txt"));
    assert(DebugRoArtifactAllowed("/data/home/gfxcap/demo.bin"));
    assert(!DebugRoArtifactAllowed("/tmp/other.txt"));
    assert(!DebugRoArtifactAllowed("/tmp/brook-stamps-foo/other.txt"));
    assert(!DebugRoArtifactAllowed("/data/home/aq-i/../.ssh/id_rsa"));
    assert(!DebugRoArtifactAllowed("/data/home/aq-i/.ssh/id_rsa"));
    assert(!DebugRoArtifactAllowed("/data/home//prof/profile.txt"));
    assert(!DebugRoArtifactAllowed("/data/home/profile.txt"));
    assert(!DebugRoArtifactAllowed("/data/home/gfxcapture/demo.bin"));

}
