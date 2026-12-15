# ACPI machine language and sleep states

Status: outline. Filled in by port task(s): #46 (acpi_s5_aml.h), #61 (cutover).

## What it is
To write: how firmware describes the soft-off (S5) sleep state in AML so the OS can power the machine down.

## Why an OS cares
To write.

## Data layout or protocol
To cover: AML bytecode structure; locating the static _S5 package in the DSDT; PM1 control register SLP_TYP and SLP_EN bits; why Brook reads _S5 statically instead of running an AML interpreter.

## Pitfalls
To write.

## References
- Brook code that implements it: to be linked when the port task lands.
- Specification: to be added by the filling task.
