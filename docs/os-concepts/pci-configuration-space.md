# PCI configuration space

Status: cut over in #61. The text writer, the name tables, the ACPI MCFG and DMAR readers and the per-function PCI formatter (task #121) run in Rust through src/kernel/src/rust_facade/HwInventoryFormat.h; hw_inventory_format.h re-exports them and its C++ bodies are deleted. The PCI, PCI-resume and tables goldens are replayed through the facade (parity_hw_inventory_pci, parity_hw_inventory_pci_resume, parity_hw_inventory_tables, GOLDEN_ONLY). A refused text sets its overflow flag (ruling N1758); a refused formatter makes hw_inventory.cpp write its "unavailable" line.

## What it is
Every PCI and PCI Express device exposes a small block of registers, its configuration space, that describes it and lets the OS set it up before any driver runs. A function is named by bus, device and function numbers (`2a:1f.7`). The first 256 bytes are the classic space; PCI Express extends it to 4 KiB. Brook reads these registers to print a hardware inventory: one line per function, plus lines for its base address registers, bridge windows and capabilities.

## Why an OS cares
Nothing can be driven until it is found. Configuration space says who made the device (vendor and device ids), what kind it is (class code), where its registers live (the base address registers) and which optional features it has (the capability lists). Reading is safe; writing is not: sizing a BAR means writing all ones to it, which can briefly make a device answer at the wrong address. So the inventory only decodes values the firmware already assigned, and says "unassigned" when a BAR is zero.

## Data layout or protocol
- A 64-byte header: vendor and device ids at 0x00, command and status at 0x04, revision and class code at 0x08, header type at 0x0e (type 0 endpoint, 1 bridge, 2 CardBus; bit 7 marks a multi-function device), and for an endpoint six BARs at 0x10 and the subsystem ids at 0x2c.
- Capabilities are a linked list starting at the pointer at 0x34 when the status register says one exists; each entry is an id, a pointer to the next entry and its own registers (power management, MSI, MSI-X, PCI Express). PCI Express extended capabilities start at 0x100 with a 4-byte header: id, version and next pointer.
- Where the ACPI tables come in: the MCFG table lists the physical ranges where each segment's whole 4 KiB-per-function space is memory mapped (the enhanced configuration access mechanism), as 16-byte entries of base, segment and bus range after a 44-byte header. The DMAR table describes the Intel IOMMU: remapping hardware units, reserved memory regions and the device scopes each covers, as typed structures after a 48-byte header.
- Brook's inventory text goes through a small bounded writer: it never overruns its buffer, always ends in a NUL, and sets an overflow flag when something did not fit instead of failing. Names for classes and capabilities are short fixed strings ("nvme", "msix", "aer").

## Pitfalls
- A BAR whose low bits say "64-bit memory" owns the next BAR slot as its upper half; decoding it as two separate BARs prints nonsense.
- Reads of an absent function return all ones, which is also a plausible register value: a walk of the extended capability list stops on all ones or zero.
- ACPI tables come from firmware and can be truncated or inconsistent. The MCFG parser skips entries whose end bus is below the start bus; the DMAR formatter stops at the first structure whose length is wrong and says where, rather than reading past it.
- The text writer's capacity counts the terminator, so a buffer of N bytes holds at most N-1 characters.

## Transcript replay at the inventory cutover

The sans-I/O formatter repeats its bounded transcript on each requested register, preserving the C++ read order. Across up to 1600 requests the cumulative replay is quadratic, around 1.28 million replayed reads for a worst-case function. Measured in the review of #61 on the build PC with opt-level 2 (the kernel's level): the whole golden replay takes 0.055 s, the worst-case function 53 ms, and a typical graphics card function 39 us.

## References
- Brook code that implements it: src/kernel/src/hw_inventory_format.h (facade shell), rust/kernel/src/diagnostics/hardware_inventory/ (HwText.rs, HwInventoryNames.rs, HwAcpiTables.rs), rust/kernel/src/exports/HwInventoryExports.rs and src/kernel/src/rust_facade/HwInventoryFormat.h (the pointer boundary).
- Specification: PCI Local Bus Specification 3.0 and PCI Express Base Specification (configuration space, capabilities); ACPI Specification (MCFG); Intel VT-d Architecture Specification (the DMAR table).
