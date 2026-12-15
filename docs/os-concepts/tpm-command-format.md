# TPM command format

Status: outline. Filled in by port task(s): #55 (tpm_wire.h); cutover deferred to M2.

## What it is
To write: how the OS talks to a TPM 2.0 through marshalled command and response buffers.

## Why an OS cares
To write.

## Data layout or protocol
To cover: Command and response headers; big-endian marshalling; sessions and authorisation areas; response codes; why a bad command can count towards the dictionary-attack lockout.

## Pitfalls
To write.

## References
- Brook code that implements it: to be linked when the port task lands.
- Specification: to be added by the filling task.
