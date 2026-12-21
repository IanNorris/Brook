# ACPI system description tables

The Root System Description Pointer (RSDP) points to an RSDT (32-bit
addresses) or XSDT (64-bit addresses). Each root entry points to a table
with a 36-byte common header. The header length and byte sum are the
validation boundary for a table. An RSDT/XSDT is additionally limited to
64 KiB and its payload length must be an exact multiple of the entry
width. Ordinary tables are limited to 1 MiB. The reader streams checksums
in chunks of at most 256 bytes.

The FADT describes fixed ACPI registers and references the DSDT and FACS.
Brook reads only the fields needed by its existing fixed-register support.
The legacy and extended PM1 GAS fields must agree if both are present.
Only the advertised System I/O layouts supported by the original code
are accepted. This reader discovers the addresses and metadata. C++ owns
the physical-memory callback and all subsequent device access.

The Rust port under firmware/acpi_tables uses by-value reader and cursor
structures and two pure read-step machines. No Rust reference is retained
between calls. The C++ facade satisfies each bounded read request using its
callback, then lends exactly the successful read's initialized bytes (or
an empty slice to represent failure). Every cursor has a fixed, checked
layout and an accidental-corruption check word. The check word is not an
authentication mechanism; the callback continues to reject unreadable
physical spans. Copy and header helpers preserve the callback's original
direct-output behavior, including partial output on a failed read.
