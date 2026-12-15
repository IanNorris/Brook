# UEFI applications

Status: outline. Filled in by port task(s): #42 (brook_loader staticlib), #59 (UEFI skeleton review).

## What it is
To write: what a UEFI firmware environment provides to a boot application and its constraints.

## Why an OS cares
To write.

## Data layout or protocol
To cover: PE32+ image format; boot services versus runtime services; the memory map and ExitBootServices; why Rust in the loader needs special care (PCR4 measurement).

## Pitfalls
To write.

## References
- Brook code that implements it: to be linked when the port task lands.
- Specification: to be added by the filling task.
