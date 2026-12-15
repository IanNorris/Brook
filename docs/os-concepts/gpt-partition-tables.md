# GPT partition tables

Status: outline. Filled in by port task(s): #54 (strict_gpt_inventory.h).

## What it is
To write: how a disk records its partitions and how the bootloader and kernel validate them.

## Why an OS cares
To write.

## Data layout or protocol
To cover: Protective MBR; GPT header and entry array with CRC32 checks; primary and backup copies; partition type GUIDs; Brook's strict validation rules.

## Pitfalls
To write.

## References
- Brook code that implements it: to be linked when the port task lands.
- Specification: to be added by the filling task.
