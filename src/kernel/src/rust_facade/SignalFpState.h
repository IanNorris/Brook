#pragma once
#include "brook_rust.h"
#include "signal_fp_state.h"

// Snapshot-only facade. Every input byte must already be initialized, and the output is exclusive.
// A raw architecture entry image may contain uninitialized padding; a future caller adapter must
// establish a valid initialized snapshot before borrowing it here. No live callers use this facade.
namespace brook::rust_facade {

static_assert(sizeof(SignalFpImage) == BrookRustSignalFpImageBytes);
static_assert(alignof(SignalFpImage) == BrookRustSignalFpImageAlignment);

inline size_t SignalFpStateSize(uint64_t features) {
    return brook_rust_processes_signal_fp_state_size(features);
}
inline uint64_t SignalFpUserAddress(uint64_t frame,size_t bytes) {
    return brook_rust_processes_signal_fp_user_address(frame,bytes);
}
inline bool SignalFpReset(SignalFpImage& output) {
    return brook_rust_processes_signal_fp_reset({output.data,sizeof(output.data)});
}
inline bool SignalFpExtendedMetadata(const SignalFpImage& initialized,uint64_t features,size_t& size) {
    const auto metadata = brook_rust_processes_signal_fp_extended_metadata(
        {initialized.data,sizeof(initialized.data)},features);
    size = metadata.state_size;
    return metadata.extended;
}
inline bool SignalFpExport(SignalFpImage& output,const SignalFpImage& initialized,
                           uint64_t features,uint32_t mxcsrMask) {
    return brook_rust_processes_signal_fp_export(
        {output.data,sizeof(output.data)},{initialized.data,sizeof(initialized.data)},features,mxcsrMask);
}
inline bool SignalFpImport(SignalFpImage& output,const SignalFpImage& initialized,size_t bytes,
                           uint64_t features,uint32_t mxcsrMask) {
    return brook_rust_processes_signal_fp_import(
        {output.data,sizeof(output.data)},{initialized.data,sizeof(initialized.data)},bytes,features,mxcsrMask);
}

} // namespace brook::rust_facade
