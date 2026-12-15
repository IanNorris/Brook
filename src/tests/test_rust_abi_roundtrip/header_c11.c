/* Compiles the generated Rust interface header as C11 and calls through it, so a construct that
 * only C++ accepts (or a header that is not self-contained) fails the host build. */
#include "brook_rust.h"

_Static_assert(sizeof(BrookRustAbiProofRecord) == BrookRustAbiProofRecordBytes,
               "BrookRustAbiProofRecord size no longer matches its constant");
_Static_assert(_Alignof(BrookRustAbiProofRecord) == BrookRustAbiProofRecordAlignment,
               "BrookRustAbiProofRecord alignment no longer matches its constant");

static int32_t stop_immediately(void* context, uint32_t value) {
    (void)context;
    (void)value;
    return BrookRustCallbackStop;
}

uint32_t brook_c11_abi_version(void) {
    return brook_rust_runtime_abi_version();
}

int32_t brook_c11_callback_status(void) {
    BrookRustAbiProofCallback callback = stop_immediately;
    return callback(0, 0);
}
