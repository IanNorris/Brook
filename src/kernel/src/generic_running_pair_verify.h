#pragma once

#include "../../shared/update/stick_slots.h"
#include "generic_running_pair.h"
#include "../../bootloader/src/boot_compression.h"

extern "C" int LZ4_decompress_safe(const char*, char*, int, int);

namespace brook::install_boot {

inline constexpr uint64_t RunningKernelBase = 0xffffffff80000000ull;
inline constexpr uint64_t RunningKernelSpanMax = 256u * 1024u * 1024u;
inline constexpr uint64_t RunningPageBytes = 4096;
inline constexpr uint64_t RunningPageMask = RunningPageBytes - 1;
inline constexpr uint64_t RunningPhysicalLimit = 1ull << 52;

inline bool RunningKernelBounds(const RunningPairEvidence& evidence)
{
    const auto& l = evidence.kernel;
    return l.textStart == RunningKernelBase && l.textEnd > l.textStart &&
           l.readOnlyStart >= l.textEnd && l.readOnlyEnd > l.readOnlyStart &&
           l.writableStart >= l.readOnlyEnd && l.imageEnd > l.writableStart &&
           l.imageEnd - l.textStart <= RunningKernelSpanMax &&
           !((l.readOnlyStart | l.writableStart | l.imageEnd) & RunningPageMask) &&
           l.entry >= l.textStart && l.entry < l.textEnd &&
           evidence.physicalBytes == l.imageEnd - l.textStart &&
           evidence.physicalBase && !(evidence.physicalBase & RunningPageMask) &&
           evidence.physicalBase < RunningPhysicalLimit &&
           evidence.physicalBytes <= RunningPhysicalLimit - evidence.physicalBase;
}

struct RunningElfLoad {
    uint64_t offset, start, stored, memory;
};

struct RunningElfProjection {
    RunningElfLoad text{}, ro{}, rw{};
    uint64_t entry = 0;
};

// Match the frozen Dell linker/loader profile, rather than accepting an
// arbitrary signed executable which only claims a subset of the live image.
inline bool ReadRunningElfProjection(RunningPairBytes file, RunningElfProjection& out)
{
    if (!file.data || !BrookUpdateExecutable(file.data, file.size)) return false;
    const auto* e = file.data;
    const size_t count = e[56] | (unsigned(e[57]) << 8);
    const size_t stride = e[54] | (unsigned(e[55]) << 8);
    const uint64_t offset = BrookUpdateGet64(e + 32);
    if (e[16] != 2 || count > 16 || stride != 56 || offset < 64) return false; // Fixed ET_EXEC, no relocation.
    out = {};
    out.entry = BrookUpdateGet64(e + 24);
    bool stackSeen = false;
    for (size_t i = 0; i < count; ++i) {
        const auto* p = e + offset + i * stride;
        const uint32_t type = BrookUpdateGet32(p), flags = BrookUpdateGet32(p + 4);
        const RunningElfLoad load{BrookUpdateGet64(p + 8), BrookUpdateGet64(p + 16),
                                  BrookUpdateGet64(p + 32), BrookUpdateGet64(p + 40)};
        if (type == 0x6474e551u) { // GNU_STACK is metadata, never loaded.
            if (stackSeen || load.stored || load.memory) return false;
            stackSeen = true;
            continue;
        }
        if (type != 1 || !load.stored || !load.memory || load.stored > load.memory ||
            load.offset < offset + count * stride || load.offset > file.size ||
            load.stored > file.size - load.offset || load.start < RunningKernelBase ||
            load.start - RunningKernelBase >= RunningKernelSpanMax ||
            load.memory > RunningKernelSpanMax - (load.start - RunningKernelBase) ||
            ((load.offset | load.start) & RunningPageMask) ||
            BrookUpdateGet64(p + 24) != load.start || BrookUpdateGet64(p + 48) != RunningPageBytes)
            return false;
        auto* destination = flags == 5 ? &out.text : flags == 4 ? &out.ro : flags == 6 ? &out.rw : nullptr;
        if (!destination || destination->memory || (flags != 6 && load.stored != load.memory)) return false;
        *destination = load;
    }
    const auto& text = out.text;
    const auto& ro = out.ro;
    const auto& rw = out.rw;
    return text.start == RunningKernelBase && ro.memory && rw.memory &&
           text.start + text.memory <= ro.start && ro.start + ro.memory <= rw.start &&
           text.offset + text.stored <= ro.offset && ro.offset + ro.stored <= rw.offset &&
           out.entry >= text.start && out.entry < text.start + text.stored;
}

inline bool SameRunningLayout(const RunningElfProjection& p, const RunningKernelLayout& l)
{
    return p.entry == l.entry && p.text.start == l.textStart && p.text.stored == l.textEnd - l.textStart &&
           p.ro.start == l.readOnlyStart && p.ro.stored == l.readOnlyEnd - l.readOnlyStart &&
           p.rw.start == l.writableStart && ((p.rw.start + p.rw.memory + RunningPageMask) & ~RunningPageMask) == l.imageEnd;
}

inline bool SeparateRunningBuffers(const uint8_t* a, size_t aBytes, const uint8_t* b, size_t bBytes)
{
    const auto first = reinterpret_cast<uintptr_t>(a), second = reinterpret_cast<uintptr_t>(b);
    return first <= second ? aBytes <= second - first : bBytes <= first - second;
}

// The capsule signs the stored LZ4 body digest and expanded length. It
// carries no raw digest. Decode within the signed bounds to compare the
// pre-mount measurement, using exactly the frozen capsule parser and domain.
inline RunningPairMatch DecodeVerifiedGenericInitrd(RunningPairBytes stored, bool compressed,
                                                   const uint8_t (&key)[32],
                                                   uint8_t* scratch, size_t scratchBytes,
                                                   RunningPairBytes& decoded)
{
    using namespace bootloader;
    decoded = {};
    if (!stored.data) return RunningPairMatch::BadCapsule;
    const auto* image = stored.data;
    size_t bytes = stored.size;
    if (compressed) {
        bytes = BootExpandedSize(image, stored.size, BootPayloadKind::Initrd, PairInitrdMax);
        if (!bytes) return RunningPairMatch::BadCapsule;
        uint8_t message[sizeof(BootCompressionSignDomain) + BootCompressedHeaderBytes];
        __builtin_memcpy(message, BootCompressionSignDomain, sizeof(BootCompressionSignDomain));
        __builtin_memcpy(message + sizeof(BootCompressionSignDomain), image, BootCompressedHeaderBytes);
        if (crypto_ed25519_check_strict(image + BootCompressedHeaderBytes, key, message, sizeof(message)))
            return RunningPairMatch::BadCapsule;
        const uint8_t* body = image + BootCompressedPrefixBytes;
        const size_t bodyBytes = stored.size - BootCompressedPrefixBytes;
        uint8_t hash[32];
        BrookUpdateHash(body, bodyBytes, hash);
        if (!BrookUpdateEqual(hash, image + 32, sizeof(hash))) return RunningPairMatch::BadCapsule;
        if (!scratch || scratchBytes < bytes || !SeparateRunningBuffers(scratch, bytes, image, stored.size))
            return RunningPairMatch::ScratchRequired;
        if (LZ4_decompress_safe(reinterpret_cast<const char*>(body), reinterpret_cast<char*>(scratch),
                                static_cast<int>(bodyBytes), static_cast<int>(bytes)) != static_cast<int>(bytes))
            return RunningPairMatch::BadCapsule;
        image = scratch;
    }
    if (!PairInitrdRawImage(image, bytes)) return RunningPairMatch::BadCapsule;
    decoded = {image, bytes};
    return RunningPairMatch::MatchedProjection;
}

inline RunningPairMatch CompareRunningInitrd(RunningPairBytes decoded, const RunningPairEvidence& evidence)
{
    if (decoded.size != evidence.rawInitrdBytes) return RunningPairMatch::DifferentImage;
    uint8_t hash[32];
    BrookUpdateHash(decoded.data, decoded.size, hash);
    return BrookUpdateEqual(hash, evidence.rawInitrdSha, sizeof(hash))
        ? RunningPairMatch::MatchedProjection : RunningPairMatch::DifferentImage;
}

template<class MatchPage>
RunningPairMatch MatchRunningElfProjection(RunningPairBytes file, const RunningElfProjection& projection,
                                          const RunningPairEvidence& evidence, MatchPage comparePage)
{
    if (!SameRunningLayout(projection, evidence.kernel)) return RunningPairMatch::DifferentImage;
    const RunningElfLoad* readonly[] = {&projection.text, &projection.ro};
    for (const auto* segment : readonly) {
        for (size_t offset = 0; offset < segment->stored;) {
            const uint64_t address = segment->start + offset;
            const size_t remaining = segment->stored - offset;
            const size_t bytes = remaining < RunningPageBytes ? remaining : RunningPageBytes;
            const uint64_t physical = evidence.physicalBase + (address - RunningKernelBase);
            switch (comparePage(address, physical, file.data + segment->offset + offset, bytes)) {
            case RunningPageMatch::Unmapped: return RunningPairMatch::BadMapping;
            case RunningPageMatch::Different: return RunningPairMatch::DifferentImage;
            case RunningPageMatch::Equal: break;
            }
            offset += bytes;
        }
    }
    return RunningPairMatch::MatchedProjection;
}

template<class MatchPage>
RunningPairVerdict VerifyRunningPairProjection(const RunningPairFile& file, const uint8_t (&key)[32],
                                             const uint8_t (&expectedManifest)[32],
                                             const RunningPairEvidence& evidence, uint8_t* scratch,
                                             size_t scratchBytes, MatchPage comparePage)
{
    if ((file.slot != Slot::A && file.slot != Slot::B) ||
        file.manifest.size != PairManifestBytes || !file.manifest.data)
        return {RunningPairMatch::BadManifest};
    if (!RunningKernelBounds(evidence) || evidence.rawInitrdBytes < PairInitrdRawMin ||
        evidence.rawInitrdBytes > PairInitrdMax || !BrookStickDigestPresent(evidence.rawInitrdSha))
        return {RunningPairMatch::Unavailable};
    VerifiedPair verified;
    if (VerifiedPair::Read(file.manifest.data, file.manifest.size, file.slot, key, verified) != ManifestError::None)
        return {RunningPairMatch::BadManifest};
    if (!BrookUpdateEqual(verified.ManifestId(), expectedManifest, sizeof(expectedManifest)))
        return {RunningPairMatch::WrongManifest};
    if (verified.Verify(file.kernel.data, file.kernel.size, file.initrd.data, file.initrd.size) != PayloadError::None)
        return {RunningPairMatch::BadPayload};
    if (scratch && verified.InitrdCompressed() &&
        (!SeparateRunningBuffers(scratch, scratchBytes, file.kernel.data, file.kernel.size) ||
         !SeparateRunningBuffers(scratch, scratchBytes, file.manifest.data, file.manifest.size)))
        return {RunningPairMatch::ScratchRequired};
    // Both payloads were authenticated before disturbing scratch or accessing
    // a running kernel page. Authenticate the capsule before reporting a
    // meaningful difference, including for an older alternate kernel. An
    // equal INITRD still requires a supported immutable ELF projection.
    RunningPairBytes decoded{};
    const auto decode = DecodeVerifiedGenericInitrd(file.initrd, verified.InitrdCompressed(),
                                                   key, scratch, scratchBytes, decoded);
    if (decode != RunningPairMatch::MatchedProjection) return {decode};
    const auto initrd = CompareRunningInitrd(decoded, evidence);
    if (initrd != RunningPairMatch::MatchedProjection) return {initrd};
    RunningElfProjection projection{};
    if (!ReadRunningElfProjection(file.kernel, projection)) return {RunningPairMatch::UnsupportedElf};
    RunningPairVerdict result{MatchRunningElfProjection(file.kernel, projection, evidence, comparePage)};
    if (result.match == RunningPairMatch::MatchedProjection)
        __builtin_memcpy(result.manifestId, verified.ManifestId(), sizeof(result.manifestId));
    return result;
}

} // namespace brook::install_boot
