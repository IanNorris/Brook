#include "debug_pairing_crypto.h"
#include "debug_pairing_session.h"
#include <cassert>
#include <cstring>
#include <fstream>
#include <iterator>
#include <string>

using namespace brook::debug_pairing;
using namespace brook::debug_pairing::wire;

static unsigned Hex(char c)
{
    assert((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'));
    return c <= '9' ? unsigned(c - '0') : unsigned(c - 'a' + 10);
}

template <size_t N>
static void Read(const std::string& fixture, const char* key, uint8_t (&bytes)[N])
{
    const std::string prefix = std::string("\"") + key + "\": \"";
    const size_t start = fixture.find(prefix);
    assert(start != std::string::npos);
    const size_t first = start + prefix.size();
    assert(fixture.at(first + 2 * N) == '"');
    for (unsigned i = 0; i < N; ++i)
        bytes[i] = uint8_t(Hex(fixture.at(first + 2 * i)) * 16 + Hex(fixture.at(first + 2 * i + 1)));
}

struct SessionFixture {
    uint64_t now = 100;
    unsigned commits = 0;
    bool allowWrite = false;
    uint8_t key[32]{};

    static uint64_t Clock(void* opaque) { return static_cast<SessionFixture*>(opaque)->now; }
    static bool Commit(const uint8_t* key, const uint8_t* origin, size_t size, void* opaque)
    {
        auto& fixture = *static_cast<SessionFixture*>(opaque);
        ++fixture.commits;
        assert(ValidOrigin(origin, size));
        assert(!std::memcmp(key, fixture.key, sizeof(fixture.key)));
        return fixture.allowWrite;
    }
};

static void TestSession(uint8_t (&client)[C1Bytes], const uint8_t (&serverTemplate)[S1Bytes],
                        const uint8_t (&seed)[32], const uint8_t (&operatorSeed)[32],
                        const uint8_t (&code)[CodeBytes])
{
    SessionFixture fixture;
    Window window;
    PairingEndpoint endpoint{serverTemplate[S1Kind], {}, {}, {}};
    std::memcpy(endpoint.boot, serverTemplate + BootOffset, sizeof(endpoint.boot));
    std::memcpy(endpoint.address, serverTemplate + S1Address, sizeof(endpoint.address));
    std::memcpy(endpoint.bridgePort, serverTemplate + S1Port, sizeof(endpoint.bridgePort));
    std::memcpy(fixture.key, client + PublicOffset, sizeof(fixture.key));

    for (unsigned arm = 0; arm < 4; ++arm) {
        assert(window.Open(fixture.now));
        PakeExchange clientPake;
        PairingSecrets secrets;
        uint8_t server[S1Bytes], shared[64], confirm[C2Bytes], result[S2Bytes];
        assert(clientPake.Begin(PakeRole::Client, code, client + SpakeOffset));
        PairingSession guest(window, SessionFixture::Clock, &fixture);
        assert(guest.Begin(client, code, seed, endpoint, server));
        assert(clientPake.Finish(server + SpakeOffset, shared));
        assert(VerifyPairingDevice(client, server, shared, secrets));
        assert(ProvePairingOperator(client, confirm, operatorSeed, secrets));

        fixture.commits = 0;
        fixture.allowWrite = arm == 3;
        if (arm == 0) confirm[C2Proof] ^= 1;
        if (arm == 1) fixture.now += AttemptLifetimeMs;
        assert(guest.Complete(confirm, result, SessionFixture::Commit, &fixture) == (arm == 3));
        assert(fixture.commits == unsigned(arm >= 2));
        if (arm < 3) assert(!Nonzero(result, sizeof(result)));
        else assert(VerifyPairingCommitted(confirm, result, secrets));
        if (arm >= 2) assert(window.State() == CodeState::Absent);
        assert(!guest.Complete(confirm, result, SessionFixture::Commit, &fixture));
        assert(fixture.commits == unsigned(arm >= 2));
    }

    assert(window.Open(fixture.now));
    uint8_t server[S1Bytes];
    for (unsigned n = 0; n < MaxAttempts; ++n) {
        {
            PakeExchange abandoned;
            assert(abandoned.Begin(PakeRole::Client, code, client + SpakeOffset));
            PairingSession guest(window, SessionFixture::Clock, &fixture);
            assert(guest.Begin(client, code, seed, endpoint, server));
        }
        PairingSession early(window, SessionFixture::Clock, &fixture);
        assert(!early.Begin(client, code, seed, endpoint, server));
        fixture.now += FailedAttemptDelayMs;
    }
    assert(window.State() == CodeState::Absent);
}

int main(int argc, char** argv)
{
    assert(argc == 2);
    std::ifstream input(argv[1]);
    assert(input.good());
    const std::string fixture{std::istreambuf_iterator<char>(input), {}};
    uint8_t client[C1Bytes], server[S1Bytes], expectServer[S1Bytes], confirm[C2Bytes], expectConfirm[C2Bytes];
    uint8_t result[S2Bytes], expectResult[S2Bytes], seed[32], operatorSeed[32], code[CodeBytes], fixtureKey[64];
    Read(fixture, "c1", client);
    Read(fixture, "s1", expectServer);
    Read(fixture, "c2", expectConfirm);
    Read(fixture, "s2", expectResult);
    Read(fixture, "device_seed", seed);
    Read(fixture, "operator_seed", operatorSeed);
    Read(fixture, "password", code);
    Read(fixture, "spake_result", fixtureKey);
    std::memcpy(server, expectServer, S1Proof);

    PairingSecrets guest, mc, denied;
    assert(ProvePairingDevice(client, server, seed, fixtureKey, guest));
    assert(!std::memcmp(server, expectServer, sizeof(server)));
    assert(VerifyPairingDevice(client, server, fixtureKey, mc));
    assert(ProvePairingOperator(client, confirm, operatorSeed, mc));
    assert(!std::memcmp(confirm, expectConfirm, sizeof(confirm)));
    assert(VerifyPairingOperator(client, confirm, guest));
    assert(EncodePairingCommitted(confirm, result, guest));
    assert(!std::memcmp(result, expectResult, sizeof(result)));
    assert(VerifyPairingCommitted(confirm, result, mc));

    client[C1Pin] ^= 1;
    assert(!VerifyPairingDevice(client, server, fixtureKey, denied));
    assert(!ProvePairingDevice(client, server, seed, fixtureKey, denied));
    client[C1Pin] ^= 1;
    client[BootOffset] ^= 1;
    assert(!VerifyPairingDevice(client, server, fixtureKey, denied));
    client[BootOffset] ^= 1;
    server[S1Proof] ^= 1;
    assert(!VerifyPairingDevice(client, server, fixtureKey, denied));
    server[S1Proof] ^= 1;
    server[S1Confirm] ^= 1;
    assert(!VerifyPairingDevice(client, server, fixtureKey, denied));
    assert(!ProvePairingOperator(client, confirm, operatorSeed, denied));
    server[S1Confirm] ^= 1;
    confirm[C2Proof] ^= 1;
    assert(!VerifyPairingOperator(client, confirm, guest));
    confirm[C2Proof] ^= 1;
    result[S2Confirm] ^= 1;
    assert(!VerifyPairingCommitted(confirm, result, mc));
    result[S2Confirm] ^= 1;

    // A real pinned SPAKE2 exchange using the same exact production labels.
    PakeExchange alice, bob;
    assert(alice.Begin(PakeRole::Client, code, client + SpakeOffset));
    assert(!alice.Begin(PakeRole::Client, code, client + SpakeOffset));
    assert(bob.Begin(PakeRole::Device, code, server + SpakeOffset));
    uint8_t a[64], b[64];
    assert(alice.Finish(server + SpakeOffset, a) && bob.Finish(client + SpakeOffset, b));
    assert(!std::memcmp(a, b, sizeof(a)));
    assert(ProvePairingDevice(client, server, seed, b, guest));
    assert(VerifyPairingDevice(client, server, a, mc));
    assert(ProvePairingOperator(client, confirm, operatorSeed, mc) &&
           VerifyPairingOperator(client, confirm, guest));

    TestSession(client, expectServer, seed, operatorSeed, code);

    PakeExchange wrongAlice, correctBob;
    assert(correctBob.Begin(PakeRole::Device, code, server + SpakeOffset));
    code[8] ^= 1;
    assert(wrongAlice.Begin(PakeRole::Client, code, client + SpakeOffset));
    assert(wrongAlice.Finish(server + SpakeOffset, a) && correctBob.Finish(client + SpakeOffset, b));
    assert(std::memcmp(a, b, sizeof(a)));
    assert(ProvePairingDevice(client, server, seed, b, guest));
    assert(!VerifyPairingDevice(client, server, a, mc));
    assert(!ProvePairingOperator(client, confirm, operatorSeed, mc));
}
