#include "xsmp-shutdown.h"

#include <assert.h>
#include <stdio.h>

static void expect(struct xsmp_shutdown *shutdown, enum xsmp_message action, uint64_t peer)
{
    uint64_t target = 0;
    assert(xsmp_next(shutdown, &target) == action);
    assert(target == peer);
}

int main(void)
{
    struct xsmp_shutdown shutdown = {0};
    const uint64_t peers[] = {101, 202};
    assert(!xsmp_begin(&shutdown, 0, peers, 2));
    assert(xsmp_begin(&shutdown, 1, peers, 2));
    assert(!xsmp_save_done(&shutdown, 101, true));
    expect(&shutdown, XSMP_SAVE_YOURSELF, 101);
    expect(&shutdown, XSMP_SAVE_YOURSELF, 202);
    assert(xsmp_interact_request(&shutdown, 101));
    assert(xsmp_interact_request(&shutdown, 202));
    expect(&shutdown, XSMP_INTERACT, 101);
    expect(&shutdown, XSMP_NO_MESSAGE, 0);
    assert(!xsmp_interact_done(&shutdown, 202, true));
    assert(xsmp_interact_done(&shutdown, 101, false));
    expect(&shutdown, XSMP_INTERACT, 202);
    assert(xsmp_interact_done(&shutdown, 202, true));
    assert(shutdown.state == XSMP_CANCEL_REQUIRED);
    assert(!xsmp_finish(&shutdown, 1, true));
    assert(!xsmp_finish(&shutdown, 2, false));
    assert(xsmp_finish(&shutdown, 1, false));
    assert(!xsmp_begin(&shutdown, 2, peers, 2));
    expect(&shutdown, XSMP_SHUTDOWN_CANCELLED, 101);
    expect(&shutdown, XSMP_SHUTDOWN_CANCELLED, 202);
    assert(!xsmp_begin(&shutdown, 2, peers, 2));
    assert(xsmp_save_done(&shutdown, 101, false));
    assert(!xsmp_save_done(&shutdown, 101, true));
    assert(xsmp_save_done(&shutdown, 202, true));
    assert(xsmp_begin(&shutdown, 2, peers, 2));
    expect(&shutdown, XSMP_SAVE_YOURSELF, 101);
    expect(&shutdown, XSMP_SAVE_YOURSELF, 202);
    assert(xsmp_phase2_request(&shutdown, 101));
    expect(&shutdown, XSMP_NO_MESSAGE, 0);
    assert(xsmp_phase2_request(&shutdown, 202));
    expect(&shutdown, XSMP_SAVE_PHASE2, 101);
    expect(&shutdown, XSMP_SAVE_PHASE2, 202);
    assert(!xsmp_phase2_request(&shutdown, 101));
    assert(xsmp_save_done(&shutdown, 101, true));
    expect(&shutdown, XSMP_NO_MESSAGE, 0);
    assert(!xsmp_finish(&shutdown, 2, true));
    assert(xsmp_disconnect(&shutdown, 202));
    assert(!xsmp_save_done(&shutdown, 202, true));
    assert(shutdown.state == XSMP_READY);
    assert(!xsmp_finish(&shutdown, 1, false));
    assert(xsmp_finish(&shutdown, 2, true));
    assert(!xsmp_finish(&shutdown, 2, false));
    expect(&shutdown, XSMP_DIE, 101);
    expect(&shutdown, XSMP_NO_MESSAGE, 0);
    assert(xsmp_begin(&shutdown, 3, peers, 2));
    expect(&shutdown, XSMP_SAVE_YOURSELF, 101);
    assert(xsmp_finish(&shutdown, 3, false));
    expect(&shutdown, XSMP_SHUTDOWN_CANCELLED, 101);
    expect(&shutdown, XSMP_NO_MESSAGE, 0);
    assert(!xsmp_begin(&shutdown, 4, NULL, 0));
    assert(xsmp_disconnect(&shutdown, 101));
    assert(xsmp_begin(&shutdown, 4, NULL, 0));
    assert(shutdown.state == XSMP_READY);
    puts("XSMP transaction controls passed");
    return 0;
}
