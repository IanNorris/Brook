#include <cassert>
#include <cstring>
#include <string_view>
#include <vector>

#include "../../shared/update/feature_flags.h"
#include "monocypher-ed25519.h"

using namespace brook::features;

namespace {
uint8_t secret[64], signer[32];
const uint8_t esp[16] = {42};

bool Check(void* key, const uint8_t* message, size_t size, const uint8_t* signature) {
    return crypto_ed25519_check_strict(signature, static_cast<const uint8_t*>(key), message, size) == 0;
}

std::vector<uint8_t> Sign(uint64_t gen, std::string_view payload) {
    std::vector<uint8_t> bytes(kHeaderBytes + payload.size() + kSignatureBytes);
    memcpy(bytes.data(), "BRKFEAT1", 8);
    BrookUpdatePut64(bytes.data() + 8, gen);
    memcpy(bytes.data() + 16, esp, sizeof(esp));
    BrookUpdatePut32(bytes.data() + 32, payload.size());
    if (!payload.empty()) memcpy(bytes.data() + kHeaderBytes, payload.data(), payload.size());
    const size_t message = bytes.size() - kSignatureBytes;
    crypto_ed25519_sign(bytes.data() + message, secret, bytes.data(), message);
    return bytes;
}

Record View(const std::vector<uint8_t>& bytes) { return {bytes.data(), bytes.size()}; }
size_t Index(const char* label) {
    const size_t index = Lookup({label, strlen(label)});
    assert(index != kFlagCount);
    return index;
}

void Defaults() {
    for (size_t i = 0; i < kFlagCount; ++i) {
        const auto& flag = kFlags[i];
        assert(Index(flag.name) == i);
        assert(flag.description[0]);
        for (bool rtxDaily : {false, true}) {
            const auto* value = Default(flag, rtxDaily);
            assert(ValidateValue(flag, {value, strlen(value)}));
        }
    }
    assert(!strcmp(Default(kFlags[Index("nv-drm-bar1-mode")], true), "pool"));
    assert(!strcmp(Default(kFlags[Index("nv-drm-bar1-programs")], true), "bg3"));
    assert(!strcmp(Default(kFlags[Index("nv-drm-bar1-max-bo-kib")], true), "16384"));
    assert(!strcmp(Default(kFlags[Index("ext2-writeback-mib")], true), "16"));
    assert(!strcmp(Default(kFlags[Index("nv-drm-completion-irq")], true), "off"));
    assert(kFlags[Index("nv-gpu-perf-hold")].phase == Phase::Runtime);
}

void Decode() {
    auto good = Sign(7, "nv-drm-bar1-mode=pool\nnv-drm-bar1-programs=\n");
    Config config;
    assert(ParseRecord(View(good), esp, Check, signer, config) == Error::None);
    assert(config.generation == 7);
    assert(Matches(config.saved[Index("nv-drm-bar1-mode")], "pool"));
    const auto programs = config.saved[Index("nv-drm-bar1-programs")];
    assert(programs.data && programs.size == 0);
    assert(!config.saved[Index("nv-drm-pages")].data);

    const uint8_t otherEsp[16] = {43};
    assert(ParseRecord(View(good), otherEsp, Check, signer, config) == Error::Target);
    assert(config.generation == 0);
    good[kHeaderBytes] ^= 1;
    assert(ParseRecord(View(good), esp, Check, signer, config) == Error::Signature);

    for (const auto& invalid : {
        "nv-drm-pages=64K\n", "nv-drm-bar1-programs=,bg3\n",
        "nv-drm-bar1-programs=bg3,\n", "nv-drm-bar1-programs=../bg3\n",
        "nv-drm-bar1-max-bo-kib=01\n", "nv-drm-bar1-max-bo-kib=9999999999999999999999\n",
        "storage-barriers=false\n"}) {
        const auto signedInvalid = Sign(8, invalid);
        assert(ParseRecord(View(signedInvalid), esp, Check, signer, config) == Error::Value);
        assert(!config.generation);
    }
    const auto unknown = Sign(8, "enable-raw-boot-writes=on\n");
    assert(ParseRecord(View(unknown), esp, Check, signer, config) == Error::Key);
    const auto duplicate = Sign(8, "nv-drm-pages=2m\nnv-drm-pages=64k\n");
    assert(ParseRecord(View(duplicate), esp, Check, signer, config) == Error::Duplicate);
    const auto unfinished = Sign(8, "nv-drm-pages=2m");
    assert(ParseRecord(View(unfinished), esp, Check, signer, config) == Error::Format);
    const auto complete = Sign(91, "nv-drm-pages=2m\n");
    for (size_t cut = 1; cut < complete.size(); ++cut)
        assert(ParseRecord({complete.data(), cut}, esp, Check, signer, config) == Error::Format);
    auto badKey = Sign(8, "nv-drm-completion-irq=on\n");
    uint8_t wrongSigner[32]{};
    assert(ParseRecord(View(badKey), esp, Check, wrongSigner, config) == Error::Signature);
    auto oversized = Sign(8, std::string_view{});
    oversized.resize(kRecordMax + 1);
    assert(ParseRecord(View(oversized), esp, Check, signer, config) == Error::Format);
}

void Recovery() {
    const auto prior = Sign(9, "nv-drm-pages=64k\n");
    auto latest = Sign(10, "nv-drm-pages=2m\n");
    assert(Select(View(prior), View(latest), esp, Check, signer, false).overrides.generation == 10);
    const auto reset = Sign(11, "");
    const auto selected = Select(View(latest), View(reset), esp, Check, signer, false);
    assert(selected.overrides.generation == 11 && !selected.overrides.saved[Index("nv-drm-pages")].data);
    latest.resize(latest.size() - 20);
    const auto torn = Select(View(prior), View(latest), esp, Check, signer, false);
    assert(torn.second == Error::Format && torn.overrides.generation == 9);
    const auto equal = Sign(9, "nv-drm-pages=4k\n");
    const auto conflict = Select(View(equal), View(prior), esp, Check, signer, false);
    assert(conflict.conflict && !conflict.overrides.generation);
    const auto mirror = Select(View(prior), View(prior), esp, Check, signer, false);
    assert(!mirror.conflict && mirror.overrides.generation == 9);
    const auto safe = Select(View(prior), View(reset), esp, Check, signer, true);
    assert(!safe.overrides.generation && safe.first == Error::Missing);
}
}

int main() {
    uint8_t seed[32]{};
    seed[0] = 7;
    crypto_ed25519_key_pair(secret, signer, seed);
    Defaults();
    Decode();
    Recovery();
}
