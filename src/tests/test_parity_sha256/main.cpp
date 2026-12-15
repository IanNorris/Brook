// Sha256.h against the FIPS 180-4 / NIST example vectors, including the padding
// boundaries (55, 56 and 64 bytes) where the length field spills to a second block.
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "Sha256.h"

using brook::parity::Sha256Hex;

static int failures = 0;

static void Expect(const std::string& message, const std::string& expected) {
    const std::string got = Sha256Hex(reinterpret_cast<const uint8_t*>(message.data()), message.size());
    if (got != expected) {
        std::fprintf(stderr, "sha256 of %zu bytes: expected %s, got %s\n", message.size(), expected.c_str(), got.c_str());
        failures++;
    }
}

int main() {
    Expect("", "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855");
    Expect("abc", "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
    Expect("abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq",
           "248d6a61d20638b8e5c026930c3e6039a33ce45964ff2167f6ecedd419db06c1");
    // 55 bytes: padding and length fit in one block; 56 and 64 need a second.
    Expect(std::string(55, 'a'), "9f4390f8d30c2dd92ec9f095b65e2b9ae9b0a925a5258e241c9f1e910f734318");
    Expect(std::string(56, 'a'), "b35439a4ac6f0948b6d6f9e3c6af0f5f590ce20f1bde7090ef7970686ec6738a");
    Expect(std::string(64, 'a'), "ffe054fe7ae0cb6dc65c3af9b61d5209f439851db43d0ba5997337df154668eb");
    Expect(std::string(1000000, 'a'), "cdc76e5c9914fb9281a1c7e284d73e67f1809a48a497200e046d39ccc7112cd0");
    if (failures == 0) std::puts("sha256: OK");
    return failures == 0 ? 0 : 1;
}
