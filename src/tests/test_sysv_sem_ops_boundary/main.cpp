// Check the scalar ABI and the facade's preservation of scratch and original arrays.
#include <cstdio>
#include "rust_facade/SysvSemOps.h"

#define CHECK(condition) do { if (!(condition)) { std::fprintf(stderr,"check failed: %s\n",#condition); return 1; } } while (false)

int main() {
    using namespace brook;
    CHECK(brook_rust_processes_sysv_sem_validate_value(32768) == BrookRustSysvSemError_InvalidArgument);
    const auto invalid = brook_rust_processes_sysv_sem_preview_operation(32768, 7, 1, 0);
    CHECK(invalid.state == BrookRustSysvSemPreviewState_Error);
    CHECK(invalid.error == BrookRustSysvSemError_InvalidArgument && invalid.value == 32768 && invalid.adjustment == 7);
    const auto waited = brook_rust_processes_sysv_sem_preview_operation(1, 7, 0, 0);
    CHECK(waited.state == BrookRustSysvSemPreviewState_Wait && waited.wait_zero);
    CHECK(waited.value == 1 && waited.adjustment == 7);
    CHECK(brook::rust_facade::SysvSemWakeTick(1000001, 0, 10) == 12);

    const uint16_t start[] = {2, 0, 1};
    const int32_t undo[] = {0, 5, -1};
    uint16_t proposed[3];  // The facade initializes caller scratch before any operation reads it.
    int32_t adjustments[3];
    const SysvSemOp ready[] = {{0, -2, SysvSemUndo}, {2, 1, 0}};
    auto result = brook::rust_facade::SysvSemPreview(start, 3, undo, ready, 2, proposed, adjustments);
    CHECK(result.state == SysvSemOpState::Ready);
    CHECK(proposed[0] == 0 && proposed[1] == 0 && proposed[2] == 2);
    CHECK(adjustments[0] == 2 && adjustments[1] == 5 && adjustments[2] == -1);

    const SysvSemOp laterBadIndex[] = {{1, -1, SysvSemNowait}, {3, 1, 0}};
    proposed[0] = proposed[1] = proposed[2] = 99;
    adjustments[0] = adjustments[1] = adjustments[2] = 99;
    result = brook::rust_facade::SysvSemPreview(start, 3, undo, laterBadIndex, 2, proposed, adjustments);
    CHECK(result.state == SysvSemOpState::Error && result.error == 27);
    CHECK(proposed[0] == 99 && proposed[1] == 99 && proposed[2] == 99);
    CHECK(adjustments[0] == 99 && adjustments[1] == 99 && adjustments[2] == 99);

    const uint16_t invalidValues[] = {2, 32768, 1};
    result = brook::rust_facade::SysvSemPreview(invalidValues, 3, undo, ready, 2, proposed, adjustments);
    CHECK(result.state == SysvSemOpState::Error && result.error == 22);
    CHECK(proposed[0] == 2 && proposed[1] == 99 && proposed[2] == 99);
    CHECK(adjustments[0] == 0 && adjustments[1] == 99 && adjustments[2] == 99);

    const SysvSemOp blocked[] = {{0, -1, SysvSemUndo}, {1, -1, 0}};
    result = brook::rust_facade::SysvSemPreview(start, 3, nullptr, blocked, 2, proposed, adjustments);
    CHECK(result.state == SysvSemOpState::Wait && result.waitSemaphore == 1 && !result.waitZero);
    CHECK(proposed[0] == 1 && proposed[1] == 0 && proposed[2] == 1);
    CHECK(adjustments[0] == 1 && adjustments[1] == 0 && adjustments[2] == 0);

    const int32_t extreme[] = {32767, 0, 0};
    result = brook::rust_facade::SysvSemPreview(start, 3, extreme, blocked, 2, proposed, adjustments);
    CHECK(result.state == SysvSemOpState::Error && result.error == 34);
    CHECK(proposed[0] == 2 && adjustments[0] == 32767);
    CHECK(start[0] == 2 && start[1] == 0 && start[2] == 1);
    CHECK(undo[0] == 0 && undo[1] == 5 && undo[2] == -1 && extreme[0] == 32767);
    std::puts("test_sysv_sem_ops_boundary: ok");
    return 0;
}
