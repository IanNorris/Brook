// Exercise the ordinary value-state contracts through the generated interface and facade.
#include <cstdio>
#include "rust_facade/PosixMqueueOrder.h"

#define CHECK(condition) do { if (!(condition)) { std::fprintf(stderr,"check failed: %s\n",#condition); return 1; } } while (false)

int main() {
    BrookRustMqueueOrder empty{};
    const auto noMessage = brook_rust_processes_mqueue_order_pop(empty);
    CHECK(!noMessage.succeeded && noMessage.order.count == 0);
    auto invalid = empty;
    invalid.count = BrookRustMqueueMaximumMessages + 1;
    CHECK(!brook_rust_processes_mqueue_order_push(invalid, 1, 1).succeeded);
    CHECK(!brook_rust_processes_mqueue_order_pop(invalid).succeeded);
    CHECK(!brook_rust_processes_mqueue_order_bytes(invalid).succeeded);
    auto first = brook_rust_processes_mqueue_order_push(empty, 1, 10);
    CHECK(first.succeeded && first.order.count == 1);
    auto second = brook_rust_processes_mqueue_order_push(first.order, 2, 9);
    CHECK(second.succeeded && second.order.count == 2);
    auto duplicate = second.order;
    duplicate.messages[1].slot = duplicate.messages[0].slot;
    const auto refused = brook_rust_processes_mqueue_order_push(duplicate, 1, 1);
    CHECK(!refused.succeeded && refused.order.count == duplicate.count);
    CHECK(refused.order.messages[1].slot == duplicate.messages[1].slot);

    brook::rust_facade::MqueueOrder order;
    CHECK(order.Push(2, 10) == 0);
    CHECK(order.count == 1 && order.Bytes() == 2);
    CHECK(order.Push(3, 10) == 1);
    CHECK(order.count == 2 && order.Bytes() == 5);
    CHECK(order.Pop().slot == 0);
    CHECK(order.count == 1 && order.Bytes() == 3);
    CHECK(order.Pop().slot == 1);
    CHECK(order.count == 0 && order.Bytes() == 0);
    std::puts("test_mqueue_order_boundary: ok");
    return 0;
}
