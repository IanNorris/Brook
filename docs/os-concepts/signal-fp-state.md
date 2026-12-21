# Signal floating-point state images

A signal frame can include the interrupted thread's floating-point state. The legacy FXSAVE area contains x87 and SSE register storage and MXCSR. An extended XSAVE image can also contain AVX upper halves. Brook records the supported features and the available format size so the receiving context can be checked against its capabilities.

Normalization validates an initialized snapshot before filling the destination. Only architecturally defined fields are copied. The destination is cleared, so reserved bytes, register-slot padding and unused tail storage remain zero. The extended header, metadata and logical frame length retain the existing C++ interpretation. Only a successful normalization allows the caller to use the output.

The Rust port takes complete, initialized caller-owned snapshots and lends the output exclusively for one call through the existing output-only boundary. The live assembly entry image may contain uninitialized padding. Its eventual adapter must establish an initialized snapshot without reading or copying those bytes, and its cutover needs independent review. Signal delivery, user-memory copying, capability detection and live context commit remain with the existing C++ callers.
