#define _GNU_SOURCE 1
#define BROOK_BRIDGE_V3_TEST 1
#define BROOK_BRIDGE_V3_PAIRING_RECEIVER 1

#include <assert.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include <sys/types.h>
#include "../../../src/shared/brook_debug_pairing_receiver.h"
#include "../../../src/third_party/monocypher/monocypher-ed25519.h"

#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>
static long MockSyscall(long number, ...);
static int MockPoll(struct pollfd *fds, nfds_t count, int timeout);
static int MockAccept(int fd, struct sockaddr *address, socklen_t *size);
static ssize_t MockRecv(int fd, void *output, size_t size, int flags);
static ssize_t MockSend(int fd, const void *input, size_t size, int flags);
#define syscall MockSyscall
#define poll MockPoll
#define accept MockAccept
#define recv MockRecv
#define send MockSend
#include "../../../tools/bridge_v3_posix.h"
#undef send
#undef recv
#undef accept
#undef poll
#undef syscall

static int live = 1, claimed = 0, role = BrookBridgeV3Update;
static int typed, proof_admitted, refuse_proof;
static size_t answer_length;
static uint8_t input[BrookBridgeV3ClientBytes + BrookBridgeV3ProofBytes];
static uint8_t output[BrookBridgeV3DeviceServerBytes + BrookBridgeV3HeaderBytes + BrookBridgeV3TagBytes];
static uint8_t device_seed[32], fingerprint[32], operator_secret[64], operator_public[32], client_secret[32];
static size_t input_at, output_at, input_length;
static BrookBridgeV3Stream incoming, outgoing;

static long MockSyscall(long number, ...)
{
    va_list args;
    va_start(args, number);
    if (number == SYS_getrandom) {
        uint8_t *buffer = va_arg(args, uint8_t *);
        const size_t size = va_arg(args, size_t);
        const unsigned long flags = va_arg(args, unsigned long);
        assert(!flags && size == 64);
        memset(buffer, 3, size);
        va_end(args);
        return (long)size;
    }
    assert(number == BROOK_SYS_DEBUG_PAIRING_RECEIVER);
    const int operation = va_arg(args, int);
    const uint64_t value = va_arg(args, uint64_t);
    int result = -1;
    if (live && operation == BROOK_PAIR_RECEIVER_CLAIM && value == (uint64_t)role && !claimed) {
        struct BrookPairedReceiverLease *out = va_arg(args, struct BrookPairedReceiverLease *);
        assert(va_arg(args, size_t) == sizeof(*out));
        out->generation = 7;
        out->protocol = role;
        out->suite = typed ? BrookBridgeV3OperatorSuite : BrookBridgeV3DeviceIdentitySuite;
        out->flags = typed ? BROOK_PAIR_RECEIVER_TYPED_DELL : 0;
        claimed = 1;
        result = 0;
    }
    if (live && claimed && value == 7) {
        if (operation == BROOK_PAIR_RECEIVER_CURRENT) result = 0;
        if (operation == BROOK_PAIR_RECEIVER_CHALLENGE) {
            struct BrookPairedReceiverChallenge *request = va_arg(args, struct BrookPairedReceiverChallenge *);
            assert(va_arg(args, size_t) == sizeof(*request));
            BrookBridgeV3ClientHello client;
            const int valid = typed ? BrookBridgeV3DecodeClient(&client, request->client)
                                    : BrookBridgeV3DecodePairedClient(&client, request->client);
            assert(valid && client.protocol == role);
            BrookBridgeV3ServerHello hello;
            memcpy(hello.boot_id, request->boot, sizeof(hello.boot_id));
            memcpy(hello.nonce, request->nonce, sizeof(hello.nonce));
            memcpy(hello.ephemeral, request->ephemeral, sizeof(hello.ephemeral));
            memcpy(request->operator_key, operator_public, sizeof(request->operator_key));
            if (typed) {
                memset(hello.nonce, 9, sizeof(hello.nonce));
                BrookBridgeV3EncodeServer(request->server, &hello);
            } else {
                assert(BrookBridgeV3ProveDevice(request->server, &hello, request->client, device_seed));
            }
            result = 0;
        }
        if (operation == BROOK_PAIR_RECEIVER_PROVE) {
            const uint8_t *proof = va_arg(args, const uint8_t *);
            assert(typed && !proof_admitted && va_arg(args, size_t) == BrookBridgeV3ProofBytes);
            assert(BrookBridgeV3Verify(proof, operator_public, input, output));
            proof_admitted++;
            result = refuse_proof ? -1 : 0;
        }
    }
    va_end(args);
    return result;
}

static int MockPoll(struct pollfd *fds, nfds_t count, int timeout)
{
    assert(count == 1 && timeout > 0 && timeout <= 250);
    fds->revents = fds->events;
    return 1;
}

static int MockAccept(int fd, struct sockaddr *address, socklen_t *size)
{
    assert(fd == 5 && !address && !size && live);
    return 6;
}

static ssize_t MockRecv(int fd, void *out, size_t size, int flags)
{
    assert(fd == 6 && flags == MSG_DONTWAIT);
    if (size > 17) size = 17;
    if (size > input_length - input_at) size = input_length - input_at;
    memcpy(out, input + input_at, size);
    input_at += size;
    return size;
}

static ssize_t MockSend(int fd, const void *bytes, size_t size, int flags)
{
    assert(fd == 6 && flags == (MSG_NOSIGNAL | MSG_DONTWAIT));
    if (size > 19) size = 19;
    assert(size <= sizeof(output) - output_at);
    memcpy(output + output_at, bytes, size);
    output_at += size;
    if (output_at == answer_length) {
        BrookBridgeV3ServerHello hello;
        uint8_t *proof = input + BrookBridgeV3ClientBytes;
        if (typed) {
            BrookBridgeV3DecodeServer(&hello, output);
            BrookBridgeV3Sign(proof, operator_secret, input, output);
            assert(BrookBridgeV3Start(&outgoing, &incoming, client_secret, hello.ephemeral, input, output, proof));
        } else {
            assert(BrookBridgeV3VerifyDevice(&hello, input, output, fingerprint));
            BrookBridgeV3SignPaired(proof, operator_secret, input, output);
            assert(BrookBridgeV3StartPaired(&outgoing, &incoming, client_secret, hello.ephemeral, input, output, proof));
        }
        input_length = sizeof(input);
    }
    return size;
}

static void Run(unsigned protocol)
{
    BridgeV3Posix session = {0};
    const char *boot = "01010101010101010101010101010101";
    const char *tx = "02020202020202020202020202020202";
    role = (int)protocol;
    input_at = output_at = claimed = proof_admitted = 0;
    answer_length = typed ? BrookBridgeV3ServerBytes : BrookBridgeV3DeviceServerBytes;
    input_length = BrookBridgeV3ClientBytes;
    BrookBridgeV3ClientHello client;
    memset(&client, 0, sizeof(client));
    client.protocol = protocol;
    client.operation = 1;
    memset(client.boot_id, 1, sizeof(client.boot_id));
    memset(client.transaction_id, 2, sizeof(client.transaction_id));
    memset(client.nonce, 4, sizeof(client.nonce));
    BrookBridgeV3OperatorId(client.operator_id, operator_public);
    crypto_x25519_public_key(client.ephemeral, client_secret);
    if (typed) BrookBridgeV3EncodeClient(input, &client);
    else BrookBridgeV3EncodePairedClient(input, &client);
    live = 0;
    assert(BridgeV3PosixClaim(&session, protocol) < 0);
    live = 1;
    assert(!BridgeV3PosixClaim(&session, protocol));
    int fd = BridgeV3PosixAwaitConnection(&session, 5, BridgeV3PosixDeadline(4000));
    assert(fd == 6);
    const int accepted = BridgeV3PosixAccept(&session, fd, protocol, 1u << 1, boot, tx);
    assert(proof_admitted == typed);
    if (refuse_proof) {
        assert(accepted < 0 && output_at == answer_length && !session.ready);
        BridgeV3PosixClear(&session);
        return;
    }
    assert(!accepted);
    const uint8_t *ready = output + answer_length;
    assert(ready[0] == BrookBridgeV3Ready);
    assert(BrookBridgeV3Open(&incoming, NULL, ready, NULL, 0, ready + BrookBridgeV3HeaderBytes));
    live = 0;
    assert(BridgeV3PosixWrite(&session, "denied", 6, BridgeV3PosixDeadline(4000)) < 0);
    assert(BridgeV3PosixAwaitConnection(&session, 5, BridgeV3PosixDeadline(4000)) < 0);
    BridgeV3PosixClear(&session);
}

int main(void)
{
    uint8_t d[32], o[32], public[32], discard[64];
    memset(d, 1, sizeof(d));
    memcpy(device_seed, d, sizeof(d));
    memset(o, 2, sizeof(o));
    memset(client_secret, 5, sizeof(client_secret));
    crypto_ed25519_key_pair(discard, public, d);
    BrookUpdateHash(public, sizeof(public), fingerprint);
    crypto_ed25519_key_pair(operator_secret, operator_public, o);
    Run(BrookBridgeV3Update);
    Run(BrookBridgeV3Bulk);
    Run(BrookBridgeV3Store);
    typed = 1;
    Run(BrookBridgeV3Update);
    Run(BrookBridgeV3Bulk);
    refuse_proof = 1;
    Run(BrookBridgeV3Update);
}
