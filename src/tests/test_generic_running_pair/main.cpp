#include "../../kernel/src/generic_running_pair_verify.h"

#include <algorithm>
#include <array>
#include <cassert>
#include <cstring>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

using namespace brook::install_boot;

namespace {
void Put(uint8_t* target, uint64_t value, size_t bytes)
{
    for (size_t i = 0; i < bytes; ++i) target[i] = static_cast<uint8_t>(value >> (8 * i));
}

RunningPairBytes View(const std::vector<uint8_t>& bytes) { return {bytes.data(), bytes.size()}; }

std::vector<uint8_t> FixedElf()
{
    std::vector<uint8_t> elf(0x6400, 0);
    auto* e = elf.data();
    const uint8_t identity[] = {0x7f, 'E', 'L', 'F', 2, 1, 1};
    std::copy(std::begin(identity), std::end(identity), e);
    Put(e + 16, 2, 2);
    Put(e + 18, 62, 2);
    Put(e + 20, 1, 4);
    Put(e + 24, RunningKernelBase + 16, 8);
    Put(e + 32, 64, 8);
    Put(e + 52, 64, 2);
    Put(e + 54, 56, 2);
    Put(e + 56, 4, 2);
    auto header = [e](unsigned ordinal, uint32_t flags, uint64_t offset, uint64_t start,
                      uint64_t file, uint64_t memory) {
        auto* p = e + 64 + ordinal * 56;
        Put(p, 1, 4);
        Put(p + 4, flags, 4);
        Put(p + 8, offset, 8);
        Put(p + 16, start, 8);
        Put(p + 24, start, 8);
        Put(p + 32, file, 8);
        Put(p + 40, memory, 8);
        Put(p + 48, RunningPageBytes, 8);
    };
    header(0, 5, 0x1000, RunningKernelBase, 0x1100, 0x1100);
    header(1, 4, 0x4000, RunningKernelBase + 0x3000, 0x1001, 0x1001);
    header(2, 6, 0x6000, RunningKernelBase + 0x5000, 0x400, 0x2200);
    Put(e + 64 + 3 * 56, 0x6474e551u, 4);
    for (size_t i = 0x1000; i < elf.size(); ++i) e[i] = static_cast<uint8_t>(i * 37 + (i >> 12));
    return elf;
}

RunningPairEvidence Evidence(const RunningElfProjection& p, RunningPairBytes initrd)
{
    RunningPairEvidence evidence{};
    const uint64_t imageEnd = (p.rw.start + p.rw.memory + RunningPageMask) & ~RunningPageMask;
    evidence.kernel = {p.text.start, p.text.start + p.text.stored, p.ro.start, p.ro.start + p.ro.stored,
                       p.rw.start, imageEnd, p.entry};
    evidence.physicalBase = 0x400000;
    evidence.physicalBytes = imageEnd - p.text.start;
    evidence.rawInitrdBytes = initrd.size;
    BrookUpdateHash(initrd.data, initrd.size, evidence.rawInitrdSha);
    assert(RunningKernelBounds(evidence));
    return evidence;
}

void Model()
{
    auto elf = FixedElf();
    RunningElfProjection projection{};
    assert(ReadRunningElfProjection(View(elf), projection));
    std::vector<uint8_t> raw(4096);
    raw[510] = 0x55;
    raw[511] = 0xaa;
    const uint8_t noKey[32]{};
    RunningPairBytes decoded{};
    const auto evidence = Evidence(projection, View(raw));
    assert(DecodeVerifiedGenericInitrd(View(raw), false, noKey, nullptr, 0, decoded) ==
           RunningPairMatch::MatchedProjection);
    assert(decoded.data == raw.data() && CompareRunningInitrd(decoded, evidence) == RunningPairMatch::MatchedProjection);
    raw.back() ^= 1;
    assert(CompareRunningInitrd(decoded, evidence) == RunningPairMatch::DifferentImage);
    raw[511] ^= 1;
    assert(DecodeVerifiedGenericInitrd(View(raw), false, noKey, nullptr, 0, decoded) == RunningPairMatch::BadCapsule);
    assert(!decoded.data);

    const auto pristine = elf;
    const std::array<uint64_t, 4> addresses{RunningKernelBase, RunningKernelBase + 0x1000,
                                            RunningKernelBase + 0x3000, RunningKernelBase + 0x4000};
    const std::array<size_t, 4> lengths{0x1000, 0x100, 0x1000, 1};
    const std::array<size_t, 4> offsets{0x1000, 0x2000, 0x4000, 0x5000};
    unsigned calls = 0;
    auto pages = [&](uint64_t virtualAddress, uint64_t physical, const uint8_t* bytes, size_t size) {
        assert(calls < addresses.size() && virtualAddress == addresses[calls] && size == lengths[calls]);
        assert(physical == evidence.physicalBase + virtualAddress - RunningKernelBase);
        const bool equal = std::memcmp(pristine.data() + offsets[calls++], bytes, size) == 0;
        return equal ? RunningPageMatch::Equal : RunningPageMatch::Different;
    };
    assert(MatchRunningElfProjection(View(elf), projection, evidence, pages) == RunningPairMatch::MatchedProjection);
    assert(calls == 4);
    elf[0x6000] ^= 1; // Mutated RW is intentionally outside the running projection.
    calls = 0;
    assert(MatchRunningElfProjection(View(elf), projection, evidence, pages) == RunningPairMatch::MatchedProjection);
    elf[0x5000] ^= 1; // Last byte of the final read-only page remains part of the projection.
    calls = 0;
    assert(MatchRunningElfProjection(View(elf), projection, evidence, pages) == RunningPairMatch::DifferentImage);
    const auto unmapped = [](auto...) { return RunningPageMatch::Unmapped; };
    assert(MatchRunningElfProjection(View(elf), projection, evidence, unmapped) == RunningPairMatch::BadMapping);
    auto changedLayout = evidence;
    changedLayout.kernel.entry += 1;
    assert(MatchRunningElfProjection(View(elf), projection, changedLayout, unmapped) == RunningPairMatch::DifferentImage);

    auto malformed = pristine;
    Put(malformed.data() + 32, UINT64_MAX - 3, 8);
    assert(!ReadRunningElfProjection(View(malformed), projection));
    malformed = pristine;
    Put(malformed.data() + 64 + 56 + 8, 0x2000, 8); // Overlapping stored extents.
    assert(!ReadRunningElfProjection(View(malformed), projection));
    malformed = pristine;
    Put(malformed.data() + 64 + 56 + 40, 0x1100, 8); // RO file does not authenticate BSS.
    assert(!ReadRunningElfProjection(View(malformed), projection));
    malformed = pristine;
    Put(malformed.data() + 64 + 56 + 24, RunningKernelBase, 8); // Inconsistent ELF physical projection.
    assert(!ReadRunningElfProjection(View(malformed), projection));
    malformed = pristine;
    Put(malformed.data() + 64 + 3 * 56, 2, 4); // No dynamic loader on this path.
    assert(!ReadRunningElfProjection(View(malformed), projection));

    auto badEvidence = evidence;
    badEvidence.physicalBytes += 4096;
    assert(!RunningKernelBounds(badEvidence));
    badEvidence = evidence;
    badEvidence.physicalBase = RunningPhysicalLimit - 4096;
    assert(!RunningKernelBounds(badEvidence));
    assert(UniqueGenericRunningPair({RunningPairMatch::MatchedProjection}, {RunningPairMatch::DifferentImage}) == Slot::A);
    assert(UniqueGenericRunningPair({RunningPairMatch::DifferentImage}, {RunningPairMatch::MatchedProjection}) == Slot::B);
    assert(UniqueGenericRunningPair({RunningPairMatch::MatchedProjection}, {RunningPairMatch::MatchedProjection}) == Slot{});
    assert(UniqueGenericRunningPair({RunningPairMatch::MatchedProjection}, {RunningPairMatch::BadManifest}) == Slot{});
    assert(UniqueGenericRunningPair({RunningPairMatch::MatchedProjection}, {RunningPairMatch::BadMapping}) == Slot{});
}

std::vector<uint8_t> Read(const std::string& name)
{
    std::ifstream stream(name, std::ios::binary);
    assert(stream);
    return {std::istreambuf_iterator<char>(stream), {}};
}

void ExistingFixture(const std::string& path)
{
    const auto pinned = Read(path + "/public.key");
    assert(pinned.size() == 32);
    uint8_t key[32];
    std::copy(pinned.begin(), pinned.end(), key);
    auto manifest = Read(path + "/A/PAIR.SIG");
    const auto kernel = Read(path + "/A/KERNEL.ELF");
    auto initrd = Read(path + "/A/INITRD.IMG");
    assert(manifest == Read(path + "/B/PAIR.SIG"));
    assert(kernel == Read(path + "/B/KERNEL.ELF"));
    assert(initrd == Read(path + "/B/INITRD.IMG"));

    uint8_t identity[32];
    BrookUpdateHash(manifest.data(), manifest.size(), identity);
    VerifiedPair verified;
    assert(VerifiedPair::Read(manifest.data(), manifest.size(), Slot::A, key, verified) == ManifestError::None);
    assert(BrookUpdateEqual(identity, verified.ManifestId(), sizeof(identity)));
    assert(verified.Verify(kernel.data(), kernel.size(), initrd.data(), initrd.size()) == PayloadError::None);
    assert(verified.InitrdCompressed());
    std::vector<uint8_t> scratch(PairInitrdMax);
    RunningPairBytes raw{};
    assert(DecodeVerifiedGenericInitrd(View(initrd), true, key, scratch.data(), 511, raw) ==
           RunningPairMatch::ScratchRequired);
    assert(DecodeVerifiedGenericInitrd(View(initrd), true, key, scratch.data(), scratch.size(), raw) ==
           RunningPairMatch::MatchedProjection);

    // This earlier signed fixture has an extra writable .init_array load.
    // The current frozen-layout projection deliberately refuses to use it.
    const auto model = FixedElf();
    RunningElfProjection projection{};
    assert(ReadRunningElfProjection(View(model), projection));
    auto evidence = Evidence(projection, raw);
    const RunningPairFile candidate{Slot::A, View(manifest), View(kernel), View(initrd)};
    auto noReads = [](auto...) {
        assert(false && "must authenticate and qualify layout before live memory access");
        return RunningPageMatch::Unmapped;
    };
    auto verify = [&] {
        return VerifyRunningPairProjection(candidate, key, identity, evidence, scratch.data(), scratch.size(), noReads).match;
    };
    assert(verify() == RunningPairMatch::UnsupportedElf);
    evidence.rawInitrdSha[0] ^= 1;
    assert(verify() == RunningPairMatch::DifferentImage);
    assert(UniqueGenericRunningPair({verify()}, {RunningPairMatch::MatchedProjection}) == Slot::B);
    identity[0] ^= 1;
    assert(verify() == RunningPairMatch::WrongManifest);
    identity[0] ^= 1;
    initrd.back() ^= 1;
    assert(verify() == RunningPairMatch::BadPayload);
    assert(DecodeVerifiedGenericInitrd(View(initrd), true, key, scratch.data(), scratch.size(), raw) ==
           RunningPairMatch::BadCapsule);
    initrd.back() ^= 1;
    manifest.back() ^= 1;
    assert(verify() == RunningPairMatch::BadManifest);
    evidence.rawInitrdSha[0] ^= 1;
    manifest.back() ^= 1;
    assert(UniqueGenericRunningPair({verify()}, {RunningPairMatch::MatchedProjection}) == Slot{});
}
}

int main(int argc, char** argv)
{
    Model();
    if (argc == 2) ExistingFixture(argv[1]);
    else assert(argc == 1);
}
