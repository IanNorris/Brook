#define _GNU_SOURCE 1
#define BROOK_BRIDGE_V3_TEST 1
#define BROOK_BRIDGE_V3_PAIRING_RECEIVER 1

#include <assert.h>
#include <stdarg.h>
#include <string.h>
#include "../../../tools/bridge_v3_posix.h"
#include "../../../src/shared/brook_dell_update_protocol.h"

static int Read(BridgeV3Posix*, void*, size_t, uint64_t);
static int Write(BridgeV3Posix*, const void*, size_t, uint64_t);
static int End(BridgeV3Posix*, uint64_t);
static long Invoke(long, ...);

#define main UnusedHelperMain
#define BridgeV3PosixRead Read
#define BridgeV3PosixWrite Write
#define BridgeV3PosixReplyEnd End
#define syscall Invoke
#include "../../../tools/hardware_dell_update.c"
#undef syscall
#undef BridgeV3PosixReplyEnd
#undef BridgeV3PosixWrite
#undef BridgeV3PosixRead
#undef main

enum Ending { Clean, Cancel, NoEnd, Trailing, BadManifest, SlowTransfer, BadSizes, ReplyLost, Duplicate };
static enum Ending arm;
static unsigned next, inspections, starts, replies, consumed;
static uint64_t kernel_size, capsule_size;
static const uint64_t deadline = BROOK_DELL_UPDATE_TRANSFER_MS;
static char final[128];

static int Read(BridgeV3Posix *session, void *data, size_t size, uint64_t limit)
{
    assert(session->lease.generation == 7 && deadline == limit);
    uint8_t *bytes = data;
    switch (next++) {
    case 0:
        assert(size == 40);
        memcpy(bytes, BROOK_DELL_UPDATE_MAGIC, 8);
        memset(bytes + 8, 1, 16);
        memset(bytes + 24, 2, 16);
        return 0;
    case 1:
        assert(size == 16);
        BrookUpdatePut64(bytes, kernel_size);
        BrookUpdatePut64(bytes + 8, capsule_size);
        return 0;
    case 2:
        assert(size == BROOK_DELL_UPDATE_MANIFEST_BYTES);
        memset(bytes, 3, size);
        return 0;
    case 3:
        assert(size == kernel_size);
        if (arm == SlowTransfer) return -1;
        bytes[0] = 4;
        bytes[size - 1] = 5;
        return 0;
    case 4:
        assert(size == capsule_size);
        bytes[0] = 6;
        bytes[size - 1] = 7;
        return 0;
    case 5:
        assert(size == 8);
        if (arm == Cancel) return -2;
        memcpy(bytes, BROOK_DELL_UPDATE_ACTIVATE, size);
        return 0;
    case 6:
        assert(size == 1);
        return arm == NoEnd ? -1 : arm == Trailing ? 0 : -2;
    }
    abort();
}

static int Write(BridgeV3Posix *session, const void *data, size_t size, uint64_t limit)
{
    assert(session->lease.generation == 7 && deadline == limit);
    assert(size < sizeof(final));
    memcpy(final, data, size);
    final[size] = 0;
    ++replies;
    return arm == ReplyLost && starts ? -1 : 0;
}

static int End(BridgeV3Posix *session, uint64_t limit)
{
    assert(session->lease.generation == 7 && deadline == limit);
    return arm == ReplyLost ? -1 : 0;
}

static long Invoke(long number, ...)
{
    assert(number == BROOK_SYS_DEBUG_PAIRING_RECEIVER);
    va_list args;
    va_start(args, number);
    const int operation = va_arg(args, int);
    assert(va_arg(args, uint64_t) == 7);
    if (operation == BROOK_PAIR_RECEIVER_DELL_MANIFEST) {
        struct BrookDellUpdateManifest *manifest = va_arg(args, struct BrookDellUpdateManifest *);
        assert(manifest->kernel_bytes == kernel_size && manifest->capsule_bytes == capsule_size);
        assert(va_arg(args, size_t) == sizeof(*manifest) && manifest->pair[0] == 3);
        va_end(args);
        ++inspections;
        return arm == BadManifest ? -1 : 0;
    }
    assert(operation == BROOK_PAIR_RECEIVER_DELL_STAGE && next == 7);
    struct BrookDellUpdateStage *stage = va_arg(args, struct BrookDellUpdateStage *);
    assert(va_arg(args, size_t) == sizeof(*stage));
    va_end(args);
    const uint8_t *kernel = (const uint8_t *)(uintptr_t)stage->kernel;
    const uint8_t *capsule = (const uint8_t *)(uintptr_t)stage->capsule;
    assert(kernel[0] == 4 && kernel[kernel_size - 1] == 5);
    assert(capsule[0] == 6 && capsule[capsule_size - 1] == 7);
    if (consumed) return -1;
    ++starts;
    ++consumed;
    stage->outcome = BROOK_DELL_UPDATE_UPDATED;
    stage->slot = 'B';
    stage->trial_id = 7;
    return 0;
}

static void Run(enum Ending ending, int maximal)
{
    BridgeV3Posix session = {0};
    session.lease.generation = 7;
    uint8_t boot[16], tx[16];
    memset(boot, 1, sizeof(boot));
    memset(tx, 2, sizeof(tx));
    arm = ending;
    next = inspections = starts = replies = 0;
    consumed = ending == Duplicate;
    kernel_size = maximal ? BROOK_DELL_UPDATE_KERNEL_MAX : 4096;
    capsule_size = maximal ? BROOK_DELL_UPDATE_CAPSULE_MAX : 4096;
    if (ending == BadSizes) ++kernel_size;
    const int outcome = receive_update(&session, boot, tx, deadline);
    if (ending == Clean || ending == ReplyLost) {
        assert(!outcome && starts == 1 && inspections == 1 && replies == 4);
        assert(strstr(final, "\"state\":\"updated\""));
    } else {
        assert(outcome && !starts);
        assert(inspections == (ending != BadSizes));
        assert(strstr(final, ending == Duplicate ? "needs_inspection" : "refused"));
    }
}

int main(void)
{
    Run(Clean, 1);
    Run(ReplyLost, 0);
    Run(Cancel, 0);
    Run(NoEnd, 0);
    Run(Trailing, 0);
    Run(BadManifest, 0);
    Run(SlowTransfer, 1);
    Run(BadSizes, 1);
    Run(Duplicate, 0);
}
