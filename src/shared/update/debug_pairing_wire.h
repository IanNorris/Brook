#pragma once

#include <stddef.h>
#include <stdint.h>

namespace brook::debug_pairing::wire {

inline constexpr char QrPrefix[] = "BRKPAIR1:";
inline constexpr unsigned PairingPortOffset = 4, MaxBridgePort = 65535 - PairingPortOffset;
inline constexpr size_t QrBytes = 65, CodeBytes = 9, WordCount = 6, OriginBytes = 96;
inline constexpr size_t QrTextBytes = sizeof(QrPrefix) - 1 + QrBytes / 2 * 3 + QrBytes % 2 * 2;

inline constexpr char C1Magic[] = "BRKPC001", S1Magic[] = "BRKPS001";
inline constexpr char C2Magic[] = "BRKPC002", S2Magic[] = "BRKPS002";
inline constexpr size_t C1Bytes = 249, S1Bytes = 223, C2Bytes = 104, S2Bytes = 41;
inline constexpr size_t SpakeOffset = 8, NonceOffset = 40, PublicOffset = 72, BootOffset = 104;
inline constexpr size_t C1Pin = 120, C1OriginLength = 152, C1Origin = 153;
inline constexpr size_t S1Kind = 120, S1Address = 121, S1Port = 125, S1Proof = 127, S1Confirm = 191;
inline constexpr size_t C2Proof = 8, C2Confirm = 72, S2Status = 8, S2Confirm = 9;

inline constexpr char Alice[] = "Brook MC pair v1", Bob[] = "Brook device pair v1";
inline constexpr char DeviceProof[] = "BRKPAIR1 device proof", OperatorProof[] = "BRKPAIR1 operator proof";
inline constexpr char Transcript[] = "BRKPAIR1 transcript", Keys[] = "BRKPAIR1 keys";
inline constexpr char ServerConfirm[] = "BRKPAIR1 server confirm", ClientConfirm[] = "BRKPAIR1 client confirm";
inline constexpr char Committed[] = "BRKPAIR1 committed";

inline bool Nonzero(const uint8_t* bytes, size_t size)
{
    unsigned combined = 0;
    for (size_t i = 0; i < size; ++i) combined |= bytes[i];
    return combined != 0;
}

inline bool EqualAscii(const uint8_t* bytes, const char* text, size_t length)
{
    for (size_t i = 0; i < length; ++i)
        if (bytes[i] != static_cast<uint8_t>(text[i])) return false;
    return true;
}

inline bool ValidCode(const uint8_t* code) { return (code[0] & 0xfc) == 0; }

inline bool EncodeWords(uint8_t (&code)[CodeBytes], const uint16_t (&words)[WordCount])
{
    for (uint16_t word : words) if (word >= 2048) return false;
    for (auto& byte : code) byte = 0;
    for (unsigned i = 0; i < WordCount; ++i) {
        for (unsigned j = 0; j < 11; ++j) {
            const unsigned bit = 6 + i * 11 + j;
            code[bit / 8] |= uint8_t(((words[i] >> (10 - j)) & 1) << (7 - bit % 8));
        }
    }
    return true;
}

inline bool DecodeWords(uint16_t (&words)[WordCount], const uint8_t (&code)[CodeBytes])
{
    if (!ValidCode(code)) return false;
    for (unsigned i = 0; i < WordCount; ++i) {
        unsigned word = 0;
        for (unsigned j = 0; j < 11; ++j) {
            const unsigned bit = 6 + i * 11 + j;
            word = (word << 1) | ((code[bit / 8] >> (7 - bit % 8)) & 1);
        }
        words[i] = uint16_t(word);
    }
    return true;
}

inline bool ValidEndpoint(uint8_t kind, const uint8_t* address, const uint8_t* port)
{
    const unsigned number = unsigned(port[0]) << 8 | port[1];
    return (kind == 1 || kind == 2) && address[0] && address[0] < 224 &&
        number && number <= MaxBridgePort;
}

inline bool ValidQr(const uint8_t* bytes, size_t size)
{
    return size == QrBytes && bytes[0] == 1 && ValidEndpoint(bytes[1], bytes + 2, bytes + 6) &&
        Nonzero(bytes + 8, 16) && Nonzero(bytes + 24, 32) && ValidCode(bytes + 56);
}

inline bool ValidOrigin(const uint8_t* origin, size_t size)
{
    if (!size) return true;
    constexpr char prefix[] = "HTTPS://";
    constexpr size_t begin = sizeof(prefix) - 1;
    if (size > OriginBytes || size <= begin || !EqualAscii(origin, prefix, begin)) return false;
    size_t at = begin;
    unsigned labels = 0;
    bool numericHost = true, numericRange = true;
    for (;;) {
        const size_t first = at;
        while (at < size && origin[at] != '.' && origin[at] != ':') {
            const uint8_t c = origin[at++];
            const bool digit = c >= '0' && c <= '9';
            if (!digit && !(c >= 'A' && c <= 'Z') && c != '-') return false;
            numericHost &= digit;
        }
        const size_t length = at - first;
        if (!length || length > 63 || at == size || origin[first] == '-' || origin[at - 1] == '-') return false;
        ++labels;
        if (numericHost) {
            if (length > 3 || (length > 1 && origin[first] == '0')) numericRange = false;
            else {
                unsigned number = 0;
                for (size_t i = first; i < at; ++i) number = number * 10 + unsigned(origin[i] - '0');
                numericRange &= number <= 255;
            }
        }
        if (origin[at++] == ':') break;
    }
    if (numericHost && (!numericRange || labels != 4)) return false;
    if (at == size || origin[at] < '1' || origin[at] > '9') return false;
    unsigned port = 0;
    while (at < size) {
        const uint8_t c = origin[at++];
        if (c < '0' || c > '9') return false;
        port = port * 10 + unsigned(c - '0');
        if (port > 65535) return false;
    }
    return true;
}

inline bool ValidC1(const uint8_t* bytes, size_t size)
{
    if (size != C1Bytes || !EqualAscii(bytes, C1Magic, 8) ||
        !Nonzero(bytes + NonceOffset, 32) || !Nonzero(bytes + PublicOffset, 32) ||
        (Nonzero(bytes + BootOffset, 16) && !Nonzero(bytes + C1Pin, 32))) return false;
    const size_t originLength = bytes[C1OriginLength];
    return ValidOrigin(bytes + C1Origin, originLength) &&
        !Nonzero(bytes + C1Origin + originLength, OriginBytes - originLength);
}

inline bool ValidS1(const uint8_t* bytes, size_t size)
{
    return size == S1Bytes && EqualAscii(bytes, S1Magic, 8) &&
        Nonzero(bytes + NonceOffset, 32) && Nonzero(bytes + PublicOffset, 32) &&
        Nonzero(bytes + BootOffset, 16) &&
        ValidEndpoint(bytes[S1Kind], bytes + S1Address, bytes + S1Port);
}

inline bool ValidC2(const uint8_t* bytes, size_t size)
{ return size == C2Bytes && EqualAscii(bytes, C2Magic, 8); }

inline bool ValidS2(const uint8_t* bytes, size_t size)
{ return size == S2Bytes && EqualAscii(bytes, S2Magic, 8) && bytes[S2Status] == 1; }

} // namespace brook::debug_pairing::wire
