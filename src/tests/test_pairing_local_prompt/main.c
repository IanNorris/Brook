#define _GNU_SOURCE 1
#include <assert.h>
#include <stdint.h>
#include <stdarg.h>
#include <sys/syscall.h>
#include <unistd.h>
#include "brook_debug_pairing_ui.h"

static unsigned queries, prompts;
static int fail_query, fail_open;
static long MockSyscall(long number, ...) {
    assert(number == BROOK_SYS_DEBUG_PAIRING_UI);
    va_list arguments;
    va_start(arguments, number);
    const int operation = va_arg(arguments, int);
    const int result = operation == BROOK_DEBUG_PAIRING_QUERY ? fail_query : fail_open;
    if (operation == BROOK_DEBUG_PAIRING_QUERY) {
        ++queries;
        struct BrookDebugPairingUiStatus *status = va_arg(arguments, struct BrookDebugPairingUiStatus *);
        assert(va_arg(arguments, size_t) == sizeof(*status));
        status->version = BROOK_DEBUG_PAIRING_UI_VERSION;
        status->state = BROOK_DEBUG_PAIRING_OFF;
        status->generation = 17;
    } else {
        assert(operation == BROOK_DEBUG_PAIRING_OPEN);
        ++prompts;
        const struct BrookDebugPairingUiRequest *request = va_arg(arguments, struct BrookDebugPairingUiRequest *);
        assert(va_arg(arguments, size_t) == sizeof(*request));
        assert(request->version == BROOK_DEBUG_PAIRING_UI_VERSION);
        assert(request->action == BROOK_DEBUG_PAIRING_ENABLE_OR_PAIR && request->generation == 17);
    }
    va_end(arguments);
    return result;
}

#define syscall MockSyscall
#include "../../../tools/debug_pairing_local_prompt.h"
#undef syscall

int main(void) {
    fail_query = 1;
    assert(BrookRequestLocalPairingPrompt() < 0 && queries == 1 && !prompts);
    fail_query = 0;
    fail_open = -1;
    assert(BrookRequestLocalPairingPrompt() < 0 && queries == 2 && prompts == 1);
    fail_open = 0;
    assert(!BrookRequestLocalPairingPrompt() && queries == 3 && prompts == 2);
}
