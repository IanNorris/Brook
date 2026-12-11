#define _GNU_SOURCE 1

#include <arpa/inet.h>
#include <inttypes.h>
#include "bridge_v3_posix.h"
#include "../src/shared/brook_dell_update_protocol.h"

static int reply(BridgeV3Posix *session, const char *text, uint64_t deadline)
{
    return BridgeV3PosixWrite(session, text, strlen(text), deadline);
}

static int receive_update(BridgeV3Posix *session, const uint8_t boot[16], const uint8_t tx[16],
                          uint64_t deadline)
{
    struct BrookDellUpdateStage request = {0};
    uint8_t hello[40], lengths[16], activation[8], extra;
    uint8_t *kernel = NULL, *capsule = NULL;
    const char *outcome = "refused";
    int result = 1;

    if (BridgeV3PosixRead(session, hello, sizeof(hello), deadline) ||
        memcmp(hello, BROOK_DELL_UPDATE_MAGIC, 8) || memcmp(hello + 8, boot, 16) ||
        memcmp(hello + 24, tx, 16) || reply(session, "{\"state\":\"ready\"}\n", deadline))
        goto done;
    if (BridgeV3PosixRead(session, lengths, sizeof(lengths), deadline) ||
        BridgeV3PosixRead(session, request.manifest.pair, sizeof(request.manifest.pair), deadline))
        goto done;
    request.manifest.kernel_bytes = BrookUpdateGet64(lengths);
    request.manifest.capsule_bytes = BrookUpdateGet64(lengths + 8);
    if (request.manifest.kernel_bytes < 64 || request.manifest.kernel_bytes > BROOK_DELL_UPDATE_KERNEL_MAX ||
        request.manifest.capsule_bytes <= 128 || request.manifest.capsule_bytes > BROOK_DELL_UPDATE_CAPSULE_MAX ||
        syscall(BROOK_SYS_DEBUG_PAIRING_RECEIVER, BROOK_PAIR_RECEIVER_DELL_MANIFEST,
                session->lease.generation, &request.manifest, sizeof(request.manifest), 0, 0))
        goto done;
    kernel = malloc(request.manifest.kernel_bytes);
    capsule = malloc(request.manifest.capsule_bytes);
    if (!kernel || !capsule || reply(session, "{\"state\":\"manifest_ok\"}\n", deadline)) goto done;
    if (BridgeV3PosixRead(session, kernel, request.manifest.kernel_bytes, deadline) ||
        BridgeV3PosixRead(session, capsule, request.manifest.capsule_bytes, deadline) ||
        reply(session, "{\"state\":\"staged\"}\n", deadline) ||
        BridgeV3PosixRead(session, activation, sizeof(activation), deadline) ||
        memcmp(activation, BROOK_DELL_UPDATE_ACTIVATE, sizeof(activation)) ||
        BridgeV3PosixRead(session, &extra, 1, deadline) != -2)
        goto done;

    request.kernel = (uintptr_t)kernel;
    request.capsule = (uintptr_t)capsule;
    if (syscall(BROOK_SYS_DEBUG_PAIRING_RECEIVER, BROOK_PAIR_RECEIVER_DELL_STAGE,
                session->lease.generation, &request, sizeof(request), 0, 0)) {
        outcome = "needs_inspection";
    } else if (request.outcome == BROOK_DELL_UPDATE_UPDATED &&
               (request.slot == 'A' || request.slot == 'B') && request.trial_id) {
        outcome = "updated";
        result = 0;
        printf("HWDELLUP_UPDATED slot=%c trial_id=%" PRIu64 "\n", request.slot, request.trial_id);
        fflush(stdout);
    } else if (request.outcome == BROOK_DELL_UPDATE_NEEDS_INSPECTION) {
        outcome = "needs_inspection";
    }
done:
    free(kernel);
    free(capsule);
    char slot[] = {request.slot == 'A' || request.slot == 'B' ? (char)request.slot : 0, 0};
    char line[128];
    snprintf(line, sizeof(line), "{\"state\":\"%s\",\"slot\":\"%s\",\"trial_id\":%" PRIu64 "}\n",
             outcome, slot[0] ? slot : "none", request.trial_id);
    (void)reply(session, line, deadline);
    (void)BridgeV3PosixReplyEnd(session, deadline);
    return result;
}

int main(int argc, char **argv)
{
    uint8_t boot[16], tx[16];
    if (argc != 3 || !BridgeV3PosixHex(argv[1], boot, sizeof(boot)) ||
        !BridgeV3PosixHex(argv[2], tx, sizeof(tx)) || geteuid()) return 2;
    BridgeV3Posix session = {0};
    if (BridgeV3PosixClaim(&session, BrookBridgeV3Update) ||
        !(session.lease.flags & BROOK_PAIR_RECEIVER_TYPED_DELL)) return 3;
    const uint64_t deadline = BridgeV3PosixDeadline(BROOK_DELL_UPDATE_TRANSFER_MS);
    const int listener = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (listener < 0) return 4;
    const int reuse = 1;
    struct sockaddr_in address = {.sin_family = AF_INET, .sin_port = htons(1235), .sin_addr = {htonl(INADDR_ANY)}};
    int client = -1, result = 4;
    if (setsockopt(listener, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse)) ||
        bind(listener, (struct sockaddr *)&address, sizeof(address)) || listen(listener, 1)) goto done;
    puts("HWDELLUP_LISTENING port=1235");
    fflush(stdout);
    client = BridgeV3PosixAwaitConnection(&session, listener, BridgeV3PosixDeadline(60000));
    if (client < 0 || BridgeV3PosixAccept(&session, client, BrookBridgeV3Update, 1u << 3, argv[1], argv[2]))
        goto done;
    result = receive_update(&session, boot, tx, deadline);
done:
    BridgeV3PosixClear(&session);
    if (client >= 0) close(client);
    close(listener);
    return result;
}
