#pragma once
#include "brook_rust.h"
#include "sysv_sem_ops.h"

// Array traversal and scratch ownership stay in C++; each scalar policy decision comes from Rust.
namespace brook::rust_facade {

inline uint64_t SysvSemWakeTick(uint64_t deadline, uint64_t now, uint64_t tick) {
    return brook_rust_processes_sysv_sem_wake_tick(deadline, now, tick);
}

inline SysvSemOpResult SysvSemPreview(const uint16_t* values, unsigned count,
    const int32_t* undo, const SysvSemOp* ops, unsigned operations,
    uint16_t* proposed, int32_t* proposedUndo) {
    if (!values || !count || !ops || !operations || !proposed || !proposedUndo ||
        values == proposed || (undo && undo == proposedUndo))
        return {SysvSemOpState::Error, BrookRustSysvSemError_InvalidArgument};

    // Finish the full index pass before touching either scratch array.
    for (unsigned i = 0; i < operations; ++i)
        if (ops[i].number >= count)
            return {SysvSemOpState::Error, BrookRustSysvSemError_FileTooLarge};

    for (unsigned i = 0; i < count; ++i) {
        const auto error = brook_rust_processes_sysv_sem_validate_value(values[i]);
        if (error != BrookRustSysvSemError_Success)
            return {SysvSemOpState::Error, error};
        proposed[i] = values[i];
        proposedUndo[i] = undo ? undo[i] : 0;
    }
    for (unsigned i = 0; i < operations; ++i) {
        const auto& op = ops[i];
        const auto result = brook_rust_processes_sysv_sem_preview_operation(
            proposed[op.number], proposedUndo[op.number], op.delta, op.flags);
        if (result.state == BrookRustSysvSemPreviewState_Error)
            return {SysvSemOpState::Error, result.error};
        if (result.state == BrookRustSysvSemPreviewState_Wait)
            return {SysvSemOpState::Wait, 0, op.number, result.wait_zero};
        if (op.flags & SysvSemUndo)
            proposedUndo[op.number] = result.adjustment;
        proposed[op.number] = result.value;
    }
    return {SysvSemOpState::Ready};
}

} // namespace brook::rust_facade
