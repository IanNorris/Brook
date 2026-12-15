# AHCI command lists

Status: outline. Filled in by port task(s): #47 (ahci_read_plan.h, ahci_write_plan.h, ahci_completion.h), #63 (cutover).

## What it is
To write: how the OS submits ATA commands to a SATA controller through per-port command lists and tables.

## Why an OS cares
To write.

## Data layout or protocol
To cover: Command header and command table layout; PRDT entries; command issue and completion bits; error and timeout handling; the Dell boot path's dependence on this code.

## Pitfalls
To write.

## References
- Brook code that implements it: to be linked when the port task lands.
- Specification: to be added by the filling task.
