#pragma once
// Corpus and record layout for the last-log record format (src/kernel/src/lastlog_format.h),
// shared by the golden capture (src/tests/goldens/capture/lastlog_format.cpp) and the parity test
// (main.cpp), so a parity case and a golden record are the same bytes. The corpus runs whichever
// implementation it is handed (the C++ original or the Rust facade) through the Run* functions.
//
// Three case kinds, each record starting with its kind byte:
//   Encode: the inputs, whether the encoder reported success (the C++ original always does),
//           the SHA-256 of the whole output buffer (file plus guard bytes, sentinel-filled
//           before the call) and, for four chosen cases, the file itself;
//   Decode: the lent buffer (a stored prefix, zeros after it) and the decoded record;
//   Select: two slot summaries and LastLogNewest, LastLogNextSequence and LastLogSlotFor.
#include <cstdint>
#include <cstring>
#include <memory>
#include <string>
#include <vector>

#include "GoldenWriter.h"
#include "Sha256.h"
#include "lastlog_format.h"

namespace brook::lastlog_format_parity {

constexpr uint64_t CorpusSeed = 0x6c6173746c6f6731ULL;  // "lastlog1"
// Random cases of each kind in the golden; parity runs BROOK_PARITY_CASES instead.
constexpr uint64_t GoldenRandomCases = 2000;
// An encode case writes and hashes a whole 64 KiB file, so it gets this fraction of the cases.
constexpr uint64_t EncodeCaseDivisor = 50;

// Output buffers are the file plus these guard bytes, all pre-filled with the sentinel, so a
// write past the file or a byte left unwritten changes the digest.
constexpr uint32_t OutputGuardBytes = 16;
constexpr uint8_t OutputSentinel = 0xa5;
// The byte just past every lent input. A reader that runs past the lent length reads it.
constexpr uint8_t InputGuard = 0x5a;

// Byte positions of the header fields (lastlog_format.h "Layout").
constexpr uint32_t VersionOffset = 8;
constexpr uint32_t PayloadBytesOffset = 12;
constexpr uint32_t SequenceOffset = 16;
constexpr uint32_t BootIdOffset = 24;
constexpr uint32_t PayloadCrcOffset = 56;
constexpr uint32_t HeaderCrcOffset = 60;

enum class CaseKind : uint8_t { Encode = 1, Decode = 2, Select = 3 };

struct EncodeInputs {
    uint64_t sequence;
    bool bootIdPresent;
    std::string bootId;  // lent NUL-terminated
    bool payloadPresent;  // false only with payloadBytes == 0
    uint32_t payloadBytes;  // as passed; the lent buffer holds min(payloadBytes, LastLogPayloadMax)
    uint64_t payloadSeed;  // the payload bytes are drawn from SplitMix64(payloadSeed)
    bool recordWholeFile;
};

struct DecodeInputs {
    bool filePresent;
    uint32_t bytes;  // the lent length
    std::vector<uint8_t> prefix;  // the first bytes of the lent buffer; the rest up to `bytes` is zero
};

struct SelectInputs {
    bool firstValid;
    uint64_t firstSequence;
    bool secondValid;
    uint64_t secondSequence;
};

// The C++ original's CRC-32 (panic_journal.h), written out again so the corpus can reseal a
// mutated header without the code under test.
inline uint32_t CorpusCrc(const uint8_t* data, uint32_t size) {
    constexpr uint32_t Polynomial = 0xedb88320u;
    uint32_t crc = ~uint32_t(0);
    for (uint32_t index = 0; index < size; index++) {
        crc ^= data[index];
        for (unsigned bit = 0; bit < 8; bit++) crc = (crc >> 1) ^ (Polynomial & (0u - (crc & 1u)));
    }
    return ~crc;
}

inline void Put32(std::vector<uint8_t>& file, uint32_t offset, uint32_t value) {
    for (unsigned index = 0; index < 4; index++) file[offset + index] = uint8_t(value >> (8 * index));
}

inline void Put64(std::vector<uint8_t>& file, uint32_t offset, uint64_t value) {
    for (unsigned index = 0; index < 8; index++) file[offset + index] = uint8_t(value >> (8 * index));
}

// Recomputes the header CRC so a mutated field reaches the checks after the CRC check.
inline void ResealHeader(std::vector<uint8_t>& file) { Put32(file, HeaderCrcOffset, CorpusCrc(file.data(), 60)); }

inline uint32_t LentPayloadBytes(const EncodeInputs& inputs) {
    return inputs.payloadBytes < LastLogPayloadMax ? inputs.payloadBytes : LastLogPayloadMax;
}

// Record = kind, sequence, boot id (present, length, bytes), payload (present, bytes, seed),
// whole-file flag.
inline golden::Record EncodeInputsRecord(const EncodeInputs& inputs) {
    golden::Record record;
    record.U8(uint8_t(CaseKind::Encode)).U64(inputs.sequence).Bool(inputs.bootIdPresent);
    record.U32(static_cast<uint32_t>(inputs.bootId.size()));
    for (char byte : inputs.bootId) record.U8(static_cast<uint8_t>(byte));
    return record.Bool(inputs.payloadPresent).U32(inputs.payloadBytes).U64(inputs.payloadSeed)
        .Bool(inputs.recordWholeFile);
}

// Record = kind, present, lent length, prefix length, prefix bytes.
inline golden::Record DecodeInputsRecord(const DecodeInputs& inputs) {
    golden::Record record;
    record.U8(uint8_t(CaseKind::Decode)).Bool(inputs.filePresent).U32(inputs.bytes);
    record.U32(static_cast<uint32_t>(inputs.prefix.size()));
    for (uint8_t byte : inputs.prefix) record.U8(byte);
    return record;
}

inline golden::Record SelectInputsRecord(const SelectInputs& inputs) {
    golden::Record record;
    return record.U8(uint8_t(CaseKind::Select)).Bool(inputs.firstValid).U64(inputs.firstSequence)
        .Bool(inputs.secondValid).U64(inputs.secondSequence);
}

// Encode is any callable (uint8_t* file, uint64_t sequence, const char* bootId,
// const uint8_t* payload, uint32_t payloadBytes) -> bool. Every input is its own allocation of
// exactly the bytes the C++ reads, then a guard; the output is sentinel-filled with guard bytes.
template <class Encode>
golden::Record RunEncode(const EncodeInputs& inputs, Encode encode) {
    std::vector<uint8_t> file(LastLogFileBytes + OutputGuardBytes, OutputSentinel);
    const uint32_t lent = LentPayloadBytes(inputs);
    std::unique_ptr<uint8_t[]> payload(new uint8_t[lent + 1]);
    golden::SplitMix64 random(inputs.payloadSeed);
    for (uint32_t index = 0; index < lent; index++) payload[index] = static_cast<uint8_t>(random.Next());
    payload[lent] = InputGuard;
    std::unique_ptr<char[]> bootId(new char[inputs.bootId.size() + 1]);
    std::memcpy(bootId.get(), inputs.bootId.data(), inputs.bootId.size());
    bootId[inputs.bootId.size()] = '\0';
    const bool encoded = encode(file.data(), inputs.sequence, inputs.bootIdPresent ? bootId.get() : nullptr,
                                inputs.payloadPresent ? payload.get() : nullptr, inputs.payloadBytes);
    golden::Record record = EncodeInputsRecord(inputs);
    record.Bool(encoded);
    for (char digit : parity::Sha256Hex(file.data(), file.size())) record.U8(static_cast<uint8_t>(digit));
    if (inputs.recordWholeFile) {
        for (uint32_t index = 0; index < LastLogFileBytes; index++) record.U8(file[index]);
    }
    return record;
}

// Decode is any callable (const uint8_t* file, uint32_t bytes) -> LastLogRecord. The lent buffer
// is exactly `bytes` long, then a guard.
template <class Decode>
golden::Record RunDecode(const DecodeInputs& inputs, Decode decode) {
    std::vector<uint8_t> buffer(size_t{inputs.bytes} + 1, 0);
    std::memcpy(buffer.data(), inputs.prefix.data(), inputs.prefix.size());
    buffer[inputs.bytes] = InputGuard;
    const LastLogRecord decoded = decode(inputs.filePresent ? buffer.data() : nullptr, inputs.bytes);
    golden::Record record = DecodeInputsRecord(inputs);
    record.Bool(decoded.valid).U64(decoded.sequence).U32(decoded.payloadBytes).U32(decoded.payloadCrc);
    for (char byte : decoded.bootId) record.U8(static_cast<uint8_t>(byte));
    return record;
}

// Select bundles the three slot functions: newest(a, b), next(a, b), slot(sequence).
template <class Newest, class Next, class Slot>
golden::Record RunSelect(const SelectInputs& inputs, Newest newest, Next next, Slot slot) {
    LastLogRecord first{};
    first.valid = inputs.firstValid;
    first.sequence = inputs.firstSequence;
    LastLogRecord second{};
    second.valid = inputs.secondValid;
    second.sequence = inputs.secondSequence;
    golden::Record record = SelectInputsRecord(inputs);
    return record.U32(static_cast<uint32_t>(newest(first, second))).U64(next(first, second))
        .U32(slot(inputs.firstSequence)).U32(slot(inputs.secondSequence));
}

inline const std::vector<std::string>& EdgeBootIds() {
    static const std::vector<std::string> ids = {
        "", "a", "0123456789abcdef0123456789abcde", "0123456789abcdef0123456789abcdef",
        "0123456789abcdef0123456789abcdef-past-the-limit", std::string("\x01\x7f\x80 ~\xff", 6)};
    return ids;
}

// Around the clamp, the header size and the file size.
constexpr uint32_t EdgePayloadBytes[] = {
    0, 1, 63, 64, 1000, LastLogPayloadMax - 1, LastLogPayloadMax, LastLogPayloadMax + 1,
    2 * LastLogFileBytes, 0xffffffffu};
constexpr uint64_t EdgeSequences[] = {0, 1, 7, 0x0123456789abcdefULL, ~uint64_t(0)};

// The four cases recorded whole, so a post-cutover mismatch can be diagnosed byte by byte:
// empty payload, maximum payload, null boot id, clamped payload.
inline std::vector<EncodeInputs> WholeFileCases() {
    const std::string boot = "0123456789abcdef0123456789abcdef";
    return {{3, true, boot, true, 0, 1, true},
            {4, true, boot, true, LastLogPayloadMax, 2, true},
            {5, false, "", true, 18, 3, true},
            {6, true, "boot", true, 2 * LastLogFileBytes, 4, true}};
}

inline std::string RandomBootId(golden::SplitMix64& random) {
    constexpr uint64_t LengthBound = 41;
    const uint64_t length = random.NextBelow(LengthBound);
    std::string text;
    for (uint64_t index = 0; index < length; index++) {
        // Mostly printable, sometimes any non-zero byte (a zero would end the C string early).
        const uint64_t kind = random.NextBelow(8);
        const uint64_t byte = kind == 0 ? 1 + random.NextBelow(255) : 0x20 + random.NextBelow(0x5f);
        text.push_back(static_cast<char>(byte));
    }
    return text;
}

template <class Visit>
void ForEachEncodeCase(uint64_t randomCases, Visit visit) {
    for (const EncodeInputs& inputs : WholeFileCases()) visit(inputs);
    uint64_t seed = 100;
    for (uint64_t sequence : EdgeSequences) {
        visit(EncodeInputs{sequence, false, "", true, 18, seed++, false});
        for (const std::string& bootId : EdgeBootIds()) {
            for (uint32_t payloadBytes : EdgePayloadBytes) {
                visit(EncodeInputs{sequence, true, bootId, true, payloadBytes, seed++, false});
            }
        }
    }
    visit(EncodeInputs{9, true, "null payload", false, 0, 0, false});
    golden::SplitMix64 random(CorpusSeed);
    for (uint64_t index = 0; index < randomCases / EncodeCaseDivisor; index++) {
        EncodeInputs inputs{};
        inputs.sequence = random.Next();
        inputs.bootIdPresent = random.NextBelow(8) != 0;
        inputs.bootId = RandomBootId(random);
        inputs.payloadPresent = true;
        const uint64_t sizeKind = random.NextBelow(4);
        inputs.payloadBytes = sizeKind == 0 ? random.NextU32() : uint32_t(random.NextBelow(sizeKind == 1 ? 256 : 65536));
        inputs.payloadSeed = random.Next();
        inputs.recordWholeFile = false;
        visit(inputs);
    }
}

// A file as the C++ original encodes it, for the decode corpus to mutate. Built with the corpus's
// own encoder call so the decode cases do not depend on the implementation under test.
template <class Encode>
std::vector<uint8_t> SourceFile(Encode encode, uint64_t sequence, const std::string& bootId,
                                const std::vector<uint8_t>& payload) {
    std::vector<uint8_t> file(LastLogFileBytes, 0);
    encode(file.data(), sequence, bootId.c_str(), payload.data(), static_cast<uint32_t>(payload.size()));
    return file;
}

// The first `prefix` bytes of `file`, lent as `bytes`; past the prefix the lent buffer is zero,
// which the file also is past its payload.
inline DecodeInputs Lend(const std::vector<uint8_t>& file, uint32_t prefix, uint32_t bytes, bool present = true) {
    const uint32_t stored = prefix < bytes ? prefix : bytes;
    return DecodeInputs{present, bytes, std::vector<uint8_t>(file.begin(), file.begin() + stored)};
}

// Visits decode cases built from `encode`, which must be the C++ original during capture and
// compare. Replay never calls this: it reads the stored prefix.
template <class Encode, class Visit>
void ForEachDecodeCase(uint64_t randomCases, Encode encode, Visit visit) {
    const std::string bootA = "0123456789abcdef0123456789abcdef";
    const std::string text = "line one\nline two\n";
    const std::vector<uint8_t> payload(text.begin(), text.end());
    const std::vector<uint8_t> intact = SourceFile(encode, 7, bootA, payload);
    const uint32_t used = LastLogHeaderBytes + static_cast<uint32_t>(payload.size());
    const uint32_t prefix = used + 8;
    // Intact, at every interesting lent length.
    for (uint32_t bytes : {LastLogFileBytes, used + 1, used, used - 1, LastLogHeaderBytes, LastLogHeaderBytes - 1,
                           32u, 0u, LastLogFileBytes + 4464}) {
        visit(Lend(intact, prefix, bytes));
    }
    visit(Lend(intact, prefix, LastLogFileBytes, false));
    visit(Lend(intact, prefix, 0, false));
    // One bit flipped anywhere in the header, and in the payload.
    for (uint32_t position = 0; position < used + 2; position++) {
        std::vector<uint8_t> file = intact;
        file[position] ^= 0x01;
        visit(Lend(file, prefix, LastLogFileBytes));
    }
    // Field changes resealed, so each reaches the check after the header CRC.
    auto resealed = [&](auto change, uint32_t bytes = LastLogFileBytes) {
        std::vector<uint8_t> file = intact;
        change(file);
        ResealHeader(file);
        visit(Lend(file, prefix, bytes));
    };
    resealed([](std::vector<uint8_t>& file) { Put32(file, VersionOffset, 2); });
    resealed([](std::vector<uint8_t>& file) { Put32(file, VersionOffset, 0); });
    resealed([](std::vector<uint8_t>& file) { Put64(file, SequenceOffset, 0); });
    resealed([](std::vector<uint8_t>& file) { Put64(file, SequenceOffset, ~uint64_t(0)); });
    resealed([](std::vector<uint8_t>& file) { Put32(file, PayloadBytesOffset, LastLogPayloadMax + 1); });
    resealed([](std::vector<uint8_t>& file) { Put32(file, PayloadBytesOffset, 19); });
    resealed([](std::vector<uint8_t>& file) { Put32(file, PayloadBytesOffset, 0); });
    // The lent length shorter than the claimed payload, by one and by more.
    resealed([](std::vector<uint8_t>&) {}, used - 1);
    resealed([](std::vector<uint8_t>&) {}, used);
    // A maximum-length payload of zeros with its correct CRC: valid, and read to the last byte.
    resealed([](std::vector<uint8_t>& file) {
        const std::vector<uint8_t> zeros(LastLogPayloadMax, 0);
        Put32(file, PayloadBytesOffset, LastLogPayloadMax);
        for (uint32_t index = LastLogHeaderBytes; index < LastLogFileBytes; index++) file[index] = 0;
        Put32(file, PayloadCrcOffset, CorpusCrc(zeros.data(), LastLogPayloadMax));
    });
    // Boot id bytes at the printable bounds, an embedded zero, and no zero at all.
    for (uint8_t byte : {uint8_t(0x01), uint8_t(0x1f), uint8_t(0x20), uint8_t(0x7e), uint8_t(0x7f), uint8_t(0x80),
                         uint8_t(0xff), uint8_t(0x00)}) {
        resealed([byte](std::vector<uint8_t>& file) { file[BootIdOffset + 5] = byte; });
    }
    resealed([](std::vector<uint8_t>& file) {
        for (uint32_t index = 0; index < LastLogBootIdBytes; index++) file[BootIdOffset + index] = 'z';
    });
    resealed([](std::vector<uint8_t>& file) {
        for (uint32_t index = 0; index < LastLogBootIdBytes; index++) file[BootIdOffset + index] = 0;
    });

    golden::SplitMix64 random(CorpusSeed ^ 0xdec0deULL);
    constexpr uint64_t PayloadBound = 65;
    for (uint64_t index = 0; index < randomCases; index++) {
        const uint64_t sequence = random.Next();
        const std::string bootId = RandomBootId(random);
        const uint64_t length = random.NextBelow(PayloadBound);
        std::vector<uint8_t> body;
        for (uint64_t position = 0; position < length; position++) body.push_back(static_cast<uint8_t>(random.Next()));
        std::vector<uint8_t> file = SourceFile(encode, sequence, bootId, body);
        const uint32_t fileUsed = LastLogHeaderBytes + static_cast<uint32_t>(length);
        const uint64_t mutation = random.NextBelow(4);
        if (mutation != 0) {
            const uint64_t position = random.NextBelow(fileUsed + 4);
            const uint64_t flip = 1 + random.NextBelow(255);
            file[position] ^= static_cast<uint8_t>(flip);
            if (mutation == 2) ResealHeader(file);
        }
        const uint64_t lengthKind = random.NextBelow(4);
        const uint64_t shorter = random.NextBelow(fileUsed + 1);
        const uint32_t bytes = lengthKind == 0 ? static_cast<uint32_t>(shorter)
                               : lengthKind == 1 ? fileUsed
                                                 : LastLogFileBytes;
        visit(Lend(file, fileUsed + 8, bytes));
    }
}

template <class Visit>
void ForEachSelectCase(uint64_t randomCases, Visit visit) {
    constexpr uint64_t Sequences[] = {0, 1, 2, 5, 6, ~uint64_t(0) - 1, ~uint64_t(0)};
    for (bool firstValid : {false, true}) {
        for (bool secondValid : {false, true}) {
            for (uint64_t first : Sequences) {
                for (uint64_t second : Sequences) visit(SelectInputs{firstValid, first, secondValid, second});
            }
        }
    }
    golden::SplitMix64 random(CorpusSeed ^ 0x5e1ec7ULL);
    for (uint64_t index = 0; index < randomCases; index++) {
        SelectInputs inputs{};
        inputs.firstValid = random.NextBelow(2) != 0;
        // Small sequences collide often enough to exercise the ambiguous case.
        inputs.firstSequence = random.NextBelow(2) == 0 ? random.NextBelow(8) : random.Next();
        inputs.secondValid = random.NextBelow(2) != 0;
        inputs.secondSequence = random.NextBelow(2) == 0 ? random.NextBelow(8) : random.Next();
        visit(inputs);
    }
}

}  // namespace brook::lastlog_format_parity
