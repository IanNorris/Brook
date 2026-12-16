# ACPI machine language and sleep states

Status: filled by port task #46 (acpi_s5_aml.h, the static _S5 reader); the acpi.cpp cutover is #61 (M2).

## What it is
ACPI describes the machine to the OS in tables the firmware supplies. The big one, the DSDT, is written in AML (ACPI Machine Language), a compact bytecode for a tree of named objects: devices, scopes, methods, fields and constants. Shutting a PC down means writing a "sleep type" into a power-management register. The sleep types for the soft-off state (S5) are published by the firmware as an object named `_S5` at the root of that tree: a package of (at least) two small integers, one for each of the two PM1 control registers.

## Why an OS cares
Without the `_S5` values the OS cannot power the machine off, only halt it. A full OS runs an AML interpreter to evaluate whatever the firmware wrote. Brook deliberately does not: an interpreter is a large amount of code that executes untrusted bytecode with access to hardware. Instead Brook reads the table statically and answers only one question, "is there a literal `_S5` package at the root, and what are its two numbers?". Anything it cannot answer by reading (a method that might define `_S5`, an opcode it does not know that could create objects) makes it refuse and fall back to a safe shutdown path.

## Data layout or protocol
- AML is a stream of terms. A name term is `Name (NAME, value)`: opcode 0x08, a name path, then a data object. Names are four characters (`_S5_`), possibly with a root prefix (`\`), parent prefixes (`^`) and a dual or multi-segment form.
- Containers (Scope, Device, Processor, PowerResource, ThermalZone) start with a package length (one to four bytes, with the byte count in the top two bits) and a name, and hold more terms.
- The `_S5` object must be a Package of at least two integers between 0 and 7, optionally followed by reserved integer slots. Firmware that declares it inside a Device or under a parent prefix is not the root `_S5`, and a second definition is refused.
- Operation regions and fields can name registers by expression (`Add(ECFG, 0x4000, )`). A bare name in such an expression could in principle invoke a method, so the reader notes each name and walks the table a second time: every mentioned name must be declared as a field and must not be a method, an external or an alias target.
- Limits: tables over 1 MiB, nesting deeper than 24 scopes, expression recursion beyond 8 levels and more than 16 distinct region names are refused.

## Pitfalls
- All input is untrusted firmware bytes: every read is bounds-checked, and a short or damaged table must fail closed rather than read past its end.
- A failure reports the offset of the term being read, so a bad table can be diagnosed from the log.
- The original C++ kept a raw pointer into the table for that offset; the Rust version tracks an offset instead.
- The parity test mutates well-formed tables (bit flips, cuts, inserted and swapped bytes) a million times and requires the C++ and Rust readers to agree on the result, both sleep types, the failure offset and whether the region-reference pass was used.

## References
- Brook code that implements it: src/kernel/src/acpi_s5_aml.h (C++), rust/kernel/src/firmware/acpi_machine_language/AcpiS5Aml.rs, rust/kernel/src/exports/AcpiS5AmlExports.rs and src/kernel/src/rust_facade/AcpiS5Aml.h (the pointer boundary). Consumer: src/kernel/src/acpi.cpp (the Dell shutdown path).
- Specification: ACPI Specification, "ACPI Machine Language (AML) Specification" and the `_S5` object under "System \_Sx states".
