# ATA TRIM and discard

Status: outline. Filled in by port task(s): #48 (ssd_trim_plan.h, ext2_trim_plan.h), #60 (cutover).

## What it is
To write: telling an SSD which blocks are free so it can reclaim them.

## Why an OS cares
To write.

## Data layout or protocol
To cover: DATA SET MANAGEMENT command format; LBA range entries and their limits; which ext2 blocks are safe to trim; device capability reporting from IDENTIFY.

## Pitfalls
To write.

## References
- Brook code that implements it: to be linked when the port task lands.
- Specification: to be added by the filling task.
