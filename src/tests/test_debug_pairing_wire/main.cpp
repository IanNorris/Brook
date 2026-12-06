#include "update/debug_pairing_wire.h"

#include <cassert>
#include <cstring>

using namespace brook::debug_pairing::wire;

int main()
{
    const uint16_t words[WordCount]{0, 1, 2, 3, 4, 2047};
    uint8_t code[CodeBytes]{};
    const uint8_t expected[CodeBytes]{0x00, 0x00, 0x00, 0x10, 0x04, 0x00, 0xc0, 0x27, 0xff};
    assert(EncodeWords(code, words) && !std::memcmp(code, expected, sizeof(code)));
    uint16_t decoded[WordCount]{};
    assert(DecodeWords(decoded, code) && !std::memcmp(decoded, words, sizeof(words)));
    code[0] = 4;
    assert(!DecodeWords(decoded, code));
    const uint16_t invalid[WordCount]{2048};
    assert(!EncodeWords(code, invalid));

    uint8_t qr[QrBytes]{1, 1, 192, 0, 2, 17, 4, 210};
    qr[8] = qr[24] = 1;
    assert(ValidQr(qr, sizeof(qr)));
    qr[56] = 4;
    assert(!ValidQr(qr, sizeof(qr)));
    qr[56] = 0;
    static_assert(1234 + PairingPortOffset == 1238 && MaxBridgePort == 65531);
    qr[6] = 0xff;
    qr[7] = 0xfb;
    assert(ValidQr(qr, sizeof(qr)));
    qr[7] = 0xfc;
    assert(!ValidQr(qr, sizeof(qr)));

    uint8_t c1[C1Bytes]{};
    std::memcpy(c1, C1Magic, 8);
    c1[NonceOffset] = c1[PublicOffset] = 1;
    assert(ValidC1(c1, sizeof(c1)));
    c1[BootOffset] = 1;
    assert(!ValidC1(c1, sizeof(c1)));
    c1[C1Pin] = 1;
    const char origin[] = "HTTPS://192.0.2.17:9150";
    c1[C1OriginLength] = sizeof(origin) - 1;
    std::memcpy(c1 + C1Origin, origin, sizeof(origin));
    assert(ValidC1(c1, sizeof(c1)));
    c1[C1Origin + sizeof(origin)] = 1;
    assert(!ValidC1(c1, sizeof(c1)));

    const auto validOrigin = [](const char* text) {
        return ValidOrigin(reinterpret_cast<const uint8_t*>(text), std::strlen(text));
    };
    assert(validOrigin("HTTPS://BOARD.EXAMPLE:9150") && validOrigin("HTTPS://LOCALHOST:9151"));
    assert(!validOrigin("HTTPS://BOARD.EXAMPLE:9150/HOME"));
    assert(!validOrigin("HTTPS://BOARD..EXAMPLE:9150"));
    assert(!validOrigin("HTTPS://BOARD.EXAMPLE:099") && !validOrigin("HTTPS://BOARD.EXAMPLE:65536"));
    assert(!validOrigin("HTTPS://192.0.2.257:9150") && !validOrigin("HTTPS://192.00.2.1:9150"));
    assert(!validOrigin("HTTPS://USER@BOARD.EXAMPLE:9150"));

    uint8_t s1[S1Bytes]{};
    std::memcpy(s1, S1Magic, 8);
    s1[NonceOffset] = s1[PublicOffset] = s1[BootOffset] = s1[S1Kind] = 1;
    s1[S1Address] = 192;
    s1[S1Port] = 4;
    s1[S1Port + 1] = 210;
    assert(ValidS1(s1, sizeof(s1)) && !ValidS1(s1, sizeof(s1) - 1));
    uint8_t c2[C2Bytes]{};
    std::memcpy(c2, C2Magic, 8);
    assert(ValidC2(c2, sizeof(c2)) && !ValidC2(c2, sizeof(c2) - 1));
    uint8_t s2[S2Bytes]{};
    std::memcpy(s2, S2Magic, 8);
    assert(!ValidS2(s2, sizeof(s2)));
    s2[S2Status] = 1;
    assert(ValidS2(s2, sizeof(s2)));
}
