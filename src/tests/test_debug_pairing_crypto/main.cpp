#include "debug_pairing_crypto.h"
#include "debug_pairing_transport.h"
#include "debug_pairing_controller.h"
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

struct ControllerFixture {
    uint64_t now = 1;
    unsigned revocations = 0;
    unsigned writes = 0;
    uint8_t nextRandom = 1;
    bool failWrite = false, failRandom = false;
    StoreState saved{};

    static ControllerFixture& Get(void* self) { return *static_cast<ControllerFixture*>(self); }
    static uint64_t Clock(void* self) { return Get(self).now; }
    static bool Random(uint8_t* out, size_t size, void* self)
    {
        auto& fixture = Get(self);
        std::memset(out, fixture.nextRandom++, size);
        return !fixture.failRandom;
    }
    static bool Write(const StoreState& next, void* self)
    {
        auto& fixture = Get(self);
        ++fixture.writes;
        if (fixture.failWrite) return false;
        fixture.saved = next;
        return true;
    }
    static bool Revoke(void* self) { ++Get(self).revocations; return true; }
};

struct FragmentIo {
    const uint8_t* input = nullptr;
    size_t length = 0;
    uint8_t sent[S1Bytes + S2Bytes]{};
    size_t written = 0;

    static int Receive(uint8_t* out, size_t max, void* arg)
    {
        auto& io = *static_cast<FragmentIo*>(arg);
        size_t size = max < io.length ? max : io.length;
        if (size > 13) size = 13;
        if (!size) return 0;
        std::memcpy(out, io.input, size);
        io.input += size;
        io.length -= size;
        return int(size);
    }

    static int Send(const uint8_t* data, size_t length, void* arg)
    {
        auto& io = *static_cast<FragmentIo*>(arg);
        if (length > 11) length = 11;
        assert(length <= sizeof(io.sent) - io.written);
        std::memcpy(io.sent + io.written, data, length);
        io.written += length;
        return int(length);
    }
};

static void TestController(const uint8_t (&clientTemplate)[C1Bytes], const uint8_t (&operatorSeed)[32])
{
    using Action = PairingController::Action;
    ControllerFixture fixture;
    const PairingController::Backend backend{ControllerFixture::Clock, ControllerFixture::Random,
        ControllerFixture::Write, ControllerFixture::Revoke, &fixture};
    PairingEndpoint endpoint{1, {192, 168, 1, 2}, {4, 210}, {7}};
    PairingController readonly(backend, false, PolicyRead::Missing, false, {});
    assert(!readonly.SetEndpoint(endpoint) && !readonly.ApplyLocal(Action::ShowCode, 1));

    PairingController guest(backend, true, PolicyRead::Missing, false, {});
    assert(guest.Available() && !guest.Enabled() && guest.Policy() == InstallPolicy::Fresh);
    assert(!guest.ApplyLocal(Action::ShowCode, 1) && fixture.writes == 0);
    assert(guest.SetEndpoint(endpoint));
    fixture.failRandom = true;
    assert(!guest.ApplyLocal(Action::ShowCode, guest.Generation()) && fixture.writes == 0);
    fixture.failRandom = false;
    const uint64_t localGeneration = guest.Generation();
    assert(guest.ApplyLocal(Action::ShowCode, localGeneration) && guest.Enabled() && fixture.writes == 1);
    assert(!guest.ApplyLocal(Action::Disable, localGeneration));
    uint64_t expires = 0;
    uint8_t first[CodeBytes], code[CodeBytes], client[C1Bytes], server[S1Bytes];
    assert(guest.ReadLocalCode(first, expires) && expires == fixture.now + CodeLifetimeMs);
    assert(guest.ApplyLocal(Action::NewCode, guest.Generation()));
    assert(guest.ReadLocalCode(code, expires) && std::memcmp(first, code, sizeof(code)));

    std::memcpy(client, clientTemplate, sizeof(client));
    std::memset(client + BootOffset, 0, 16 + 32);
    PakeExchange clientPake;
    PairingSecrets secrets;
    uint8_t shared[64], confirm[C2Bytes], result[S2Bytes];
    assert(clientPake.Begin(PakeRole::Client, code, client + SpakeOffset));
    using Status = PairingTransport::Status;
    FragmentIo io{client, sizeof(client) - 1};
    PairingTransport connection(guest, ControllerFixture::Clock, &fixture,
                                FragmentIo::Receive, FragmentIo::Send, &io);
    for (unsigned i = 0; i < 40; ++i) assert(connection.Step() == Status::Waiting);
    assert(io.written == 0 && fixture.writes == 1);
    io.length = 1;
    for (unsigned i = 0; i < 40; ++i) assert(connection.Step() == Status::Waiting);
    assert(io.written == sizeof(server));
    std::memcpy(server, io.sent, sizeof(server));
    assert(clientPake.Finish(server + SpakeOffset, shared));
    assert(VerifyPairingDevice(client, server, shared, secrets));
    assert(ProvePairingOperator(client, confirm, operatorSeed, secrets));
    io.input = confirm;
    io.length = sizeof(confirm) - 1;
    for (unsigned i = 0; i < 20; ++i) assert(connection.Step() == Status::Waiting);
    assert(io.written == sizeof(server) && fixture.writes == 1);
    io.length = 1;
    Status status = Status::Waiting;
    for (unsigned i = 0; i < 20 && status == Status::Waiting; ++i) status = connection.Step();
    assert(status == Status::Committed && io.written == sizeof(io.sent));
    std::memcpy(result, io.sent + sizeof(server), sizeof(result));
    assert(VerifyPairingCommitted(confirm, result, secrets));
    assert(guest.OperatorCount() == 1 && fixture.saved.count == 1);
    assert(!guest.ReadLocalCode(code, expires) && !Nonzero(code, sizeof(code)));

    PairingController reboot(backend, true, PolicyRead::Valid, false, fixture.saved);
    assert(reboot.Enabled() && reboot.OperatorCount() == 1 && reboot.SetEndpoint(endpoint));
    assert(reboot.ApplyLocal(Action::ShowCode, reboot.Generation()));
    FragmentIo delayed{client, sizeof(client)};
    PairingTransport stale(reboot, ControllerFixture::Clock, &fixture,
                           FragmentIo::Receive, FragmentIo::Send, &delayed);
    for (unsigned i = 0; i < 20; ++i) assert(stale.Step() == Status::Waiting);
    ++endpoint.address[3];
    assert(reboot.SetEndpoint(endpoint) && !reboot.ReadLocalCode(code, expires));
    const size_t sentBefore = delayed.written;
    assert(stale.Step() == Status::Close && delayed.written == sentBefore);
    assert(reboot.ApplyLocal(Action::Remove, reboot.Generation()));
    assert(fixture.revocations == 1 && reboot.OperatorCount() == 0 && !fixture.saved.originBytes);
    fixture.failWrite = true;
    assert(!reboot.ApplyLocal(Action::Disable, reboot.Generation()) && !reboot.Enabled());
    assert(fixture.revocations >= 2 && !reboot.ApplyLocal(Action::ShowCode, reboot.Generation()));
    fixture.failWrite = false;
    assert(reboot.ApplyLocal(Action::Disable, reboot.Generation()) && !reboot.Enabled());
    assert(!fixture.saved.enabled && ValidStoreState(fixture.saved));
}

static void TestCheckedEnrollment(const uint8_t (&clientTemplate)[C1Bytes],
                                  const uint8_t (&operatorSeed)[32])
{
    using Gate=PairingController::CandidateGate;
    using Action=PairingController::Action;
    struct Checked : ControllerFixture {
        bool dispatch=true, admit=false, accepted=false;
        unsigned attempts=0;
        static bool Write(const StoreState& next,void* ptr) {
            auto& fixture=*static_cast<Checked*>(ptr);
            assert(fixture.accepted && fixture.attempts==1);
            return ControllerFixture::Write(next,&fixture);
        }
        static bool Authorize(Gate gate,uint64_t generation,void* ptr) {
            auto& fixture=*static_cast<Checked*>(ptr);
            assert(generation==1);
            if(gate==Gate::Dispatch)return fixture.dispatch && !fixture.accepted;
            if(gate==Gate::Enroll){
                ++fixture.attempts;
                fixture.accepted=fixture.admit;
                return fixture.accepted;
            }
            return false;
        }
    };
    for(unsigned control=0;control<4;++control) {
        Checked fixture;
        fixture.admit=control>=2;
        fixture.failWrite=control==2;
        PairingController guest({Checked::Clock,Checked::Random,Checked::Write,Checked::Revoke,
                                 &fixture,Checked::Authorize},true,PolicyRead::Missing,false,{});
        assert(guest.SetEndpoint({1,{192,168,1,2},{4,210},{7}}));
        assert(guest.ApplyLocal(Action::ShowCode,guest.Generation()) && !fixture.writes);
        uint64_t expires=0;
        uint8_t code[CodeBytes],client[C1Bytes],server[S1Bytes],shared[64],confirm[C2Bytes],result[S2Bytes];
        assert(guest.ReadLocalCode(code,expires));
        std::memcpy(client,clientTemplate,sizeof(client));
        std::memset(client+BootOffset,0,16+32);
        PakeExchange pake;
        PairingSecrets secrets;
        assert(pake.Begin(PakeRole::Client,code,client+SpakeOffset));
        assert(guest.Begin(client,server) && !fixture.writes && !fixture.attempts);
        assert(pake.Finish(server+SpakeOffset,shared) && VerifyPairingDevice(client,server,shared,secrets));
        assert(ProvePairingOperator(client,confirm,operatorSeed,secrets));
        if(control==0)fixture.dispatch=false; // lease fenced after S1
        assert(guest.Complete(confirm,result)==(control==3));
        assert(fixture.attempts==(control ? 1u : 0u));
        assert(fixture.writes==(control>=2 ? 1u : 0u));
        assert(Nonzero(result,sizeof(result))==(control==3));
        if(control==3)assert(VerifyPairingCommitted(confirm,result,secrets));
        assert(!guest.Complete(confirm,result) && !Nonzero(result,sizeof(result)));
    }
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
    TestController(client, operatorSeed);
    TestCheckedEnrollment(client,operatorSeed);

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
