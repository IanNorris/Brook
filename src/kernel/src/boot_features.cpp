#include "boot_features.h"

#include "../../shared/boot_protocol/boot_protocol.h"
#include "../../shared/update/feature_flag_boot.h"
#include "kprintf.h"
#include "monocypher-ed25519.h"
#include "vfs.h"

namespace brook {
namespace {
BootFeatureFiles g_files{};
uint8_t g_esp[16]{};
bool g_present = false;
features::Config g_effective{};

int Hex(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    return -1;
}

bool ReadSigner(uint8_t (&key)[32]) {
    auto* file = VfsOpen("/etc/rtx-update-signer", VFS_O_STREAM);
    if (!file) return false;
    char text[66]{};
    uint64_t offset = 0;
    const auto bytes = VfsRead(file, text, sizeof(text), &offset);
    VfsRelease(file);
    if (bytes != 64 && !(bytes == 65 && text[64] == '\n')) return false;
    for (unsigned i = 0; i < sizeof(key); ++i) {
        const int hi = Hex(text[2 * i]), lo = Hex(text[2 * i + 1]);
        if (hi < 0 || lo < 0) return false;
        key[i] = uint8_t(16 * hi + lo);
    }
    return true;
}

bool VerifySigner(void* key, const uint8_t* bytes, size_t length, const uint8_t* signature) {
    return crypto_ed25519_check_strict(signature, static_cast<uint8_t*>(key), bytes, length) == 0;
}
} // namespace

void BootFeaturesCapture(const BootProtocol* protocol) {
    if (!BootHasFeatureFiles(protocol)) return;
    g_files = protocol->featureFiles;
    for (unsigned i = 0; i < sizeof(g_esp); ++i)
        g_esp[i] = protocol->bootStick.partitionGuid[i];
    g_present = true;
}

void BootFeaturesInspect() {
    if (!g_present) return;
    if (g_files.safe) {
        KPrintf("features: safe boot requested; using image defaults\n");
        return;
    }
    uint8_t key[32]{};
    const auto inspected = features::InspectBootFiles(g_files, g_esp,
        ReadSigner(key) ? VerifySigner : nullptr, key);
    KPrintf("features: journal=%lu known_good=%lu proposal=%lu phase=%u\n",
        static_cast<unsigned long>(inspected.journal.revision),
        static_cast<unsigned long>(inspected.good.generation),
        static_cast<unsigned long>(inspected.proposal.generation),
        static_cast<unsigned>(inspected.journal.trial.phase));
    g_effective = inspected.Selected((g_files.flags & BootFeatureAttemptCommitted) != 0);
    KPrintf("features: selected=%lu\n", static_cast<unsigned long>(g_effective.generation));
}
features::Text BootFeatureOverride(const char* name, features::Platform platform) {
    return features::BootOverride(g_effective, name, platform);
}
} // namespace brook
