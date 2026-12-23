# Debug job requests

Status: filled in by #113 (debug_job_wire.h, the pointer-table example). Cut over to Rust in #61: the decoder is the facade in src/kernel/src/rust_facade/DebugJobWire.h, and debug_job_wire.h keeps the request type.

## What it is
A structured request to start a process, uploaded over the debug bridge: which user it runs as,
its argument vector, its working directory and its environment, as raw bytes. The kernel starts
the program from these fields directly; nothing is passed through a shell.

## Why an OS cares
A remote "run this" that went through a shell would let quoting, `;` or `$()` in an argument run
something else. Sending argv, cwd and environment as separate strings keeps every byte literal
(the host test's argument is `quotes ' " ; $()` plus a newline, accepted as is). The decoder is
the boundary: it faces whatever was uploaded, so it refuses anything malformed rather than
truncating or guessing.

## Data layout or protocol
All integers are little-endian u32. A request is at most 32768 bytes.

| Offset | Field | Accepted |
|---|---|---|
| 0 | magic `BJ01` or `BJ02` | exactly those four bytes |
| 4 | uid | 0 (root) or 1000 (the desktop user) |
| 8 | argc | 1..64 |
| 12 | envc | 0..64 |
| 16 | task limit, BJ02 only | 1..1023; a BJ01 request has none (0) |

Then argc strings, the cwd, and envc strings, each terminated by a NUL inside the request. argv[0]
and the cwd start with `/`; each environment entry is `NAME=value` with NAME matching
`[A-Za-z_][A-Za-z0-9_]*`; the last NUL is the request's last byte.

## Pitfalls
- The decoder's results point into the request (argv, env and cwd are `const char*` into the
  uploaded bytes), so they are valid only while the request buffer is. The Rust port returns
  offsets and the C++ facade turns them into those pointers (rust/README.md step 1b, "Pointers
  into an input").
- Every string must end before the request does: a missing final NUL is refused, never read past.
- The original C++ wrote the header fields and some pointers before it knew the request was
  invalid; its callers stop on failure, and the port writes nothing unless the whole request is
  valid.

## References
- Brook code: src/kernel/src/debug_job_wire.h (C++ body deleted at #61, facade in rust_facade/DebugJobWire.h),
  rust/kernel/src/diagnostics/debug_bridge/DebugJobWire.rs, src/kernel/src/rust_facade/DebugJobWire.h,
  the callers in src/kernel/src/debug_jobs.cpp.
- POSIX `execve` (argv and envp as NUL-terminated string arrays), environment variable names in
  POSIX.1-2017 Base Definitions chapter 8.
