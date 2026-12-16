# TPM command format

Status: filled by port tasks #55 (the readers in tpm_wire.h) and #109 (the four command writers). Cutover is deferred to M2.

## What it is
A TPM 2.0 chip is driven by sending it a command buffer and reading back a response buffer. Both are plain byte strings with every number in big-endian order (the opposite of x86). The OS never calls a function on the chip; it marshals bytes, hands them over through a register interface (CRB or FIFO), and checks what comes back.

## Why an OS cares
A TPM guards its secrets with a dictionary-attack counter: too many failed authorisations lock it out for a while, and some mistakes count towards that limit. A kernel that builds commands from loose parameters could, through one bug, send something the chip counts against it. Brook therefore only ever sends two commands, builds them from fixed layouts, and refuses to send any other buffer. It also refuses to trust a response that is not exactly the shape it asked for.

## Data layout or protocol
- Every command and response starts with a 10-byte header: a 2-byte tag, a 4-byte total size and a 4-byte code. Brook uses the "no sessions" tag 0x8001 (no authorisation area at all). In a command the code is the command code; in a response it is the response code, where 0 means success.
- The two commands Brook sends:
  - GetCapability for TPM properties (22 bytes): header with code 0x17a, the capability TPM_CAP_TPM_PROPERTIES (6), the property number, and a count of 1. Only a short list of properties is allowed (manufacturer, firmware versions, permanent and startup flags, and the lockout counter, limits and timers).
  - Shutdown (12 bytes): header with code 0x145 and a shutdown type of 0.
- A response is accepted only if its tag is 0x8001, its advertised size equals the number of bytes received, and that size is between a bare header (10) and a one-property reply (27). A non-zero response code is a device error only when the response is a bare header; any other non-zero reply is treated as malformed. A Shutdown reply must be a bare header. A property reply must repeat the capability, a count of 1 and the property that was asked for, and carries the value in its last four bytes.
- The ACPI TPM2 table tells the kernel how the TPM is started: a start method (6 for the FIFO interface, 7 for CRB) and a control area address. Brook accepts the PC Client fixed locality-0 aperture (0xfed40000, with the CRB control area at +0x40) as proof the chip is the standard one; other descriptors are reported but not trusted.

## Pitfalls
- All numbers are big-endian in the TPM buffers but little-endian in the ACPI table prefix.
- The advertised size field is attacker-influenced by a misbehaving device: it is compared with the received length before anything else is read.
- The original C++ took bare pointers and read only as much as the checks allowed. The Rust version takes slices of an exact length, so the facade lends only the bytes the original read (nothing for an undersized response) and the parity test fills each buffer's tail with a guard byte.
- The response parser also needs the command that asked, because a Shutdown reply and a property reply have different shapes. The Rust version requires that command to be the whole 12 or 22 bytes; the C++ trusted the caller.
- The writers build a command in two steps. A plan computes every byte of the command (the Rust types `CommandPlan` and `CommandOutput`); only then are the planned bytes copied into the caller's buffer, which must be exactly the command's size. A wrong size or a null buffer is refused before the first byte is written, so a refused call never leaves a half-built command that could reach the chip. The caller's buffer may be uninitialized memory; the writers only write it.

## References
- Brook code that implements it: src/kernel/src/tpm_wire.h (C++), rust/kernel/src/security/trusted_platform_module/TpmWire.rs, rust/kernel/src/exports/TpmWireExports.rs and src/kernel/src/rust_facade/TpmWire.h (the pointer boundary). Consumers: tpm_crb.h, tpm_fifo.h and tpm.cpp.
- Specification: TCG TPM 2.0 Library, Part 1 (Architecture) and Part 3 (Commands: TPM2_GetCapability, TPM2_Shutdown); TCG ACPI Specification for the TPM2 table.
