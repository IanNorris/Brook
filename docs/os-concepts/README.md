# OS concepts

General operating-system background that Brook code relies on. Brook-specific concepts live in [../brook/](../brook/). Rust port code links here instead of repeating explanations in comments (see CODE-RULES section 7).

## Page template

Every page uses these sections, in this order:

1. **What it is**: one or two sentences.
2. **Why an OS cares**: what goes wrong, or what is enabled, depending on it.
3. **Data layout or protocol**: field tables, sizes, byte order, sequences.
4. **Pitfalls**: edge cases and mistakes seen in Brook or elsewhere.
5. **References**: Brook source files, then the specification.

A page opens with a `Status:` line (`outline` until filled in) naming the port task that fills it.

## Pages

| Page | Filled in by |
|---|---|
| [ext2 on-disk layout](ext2-on-disk-layout.md) | #43 (ext2_options.h), #44 (large_ext2_geometry.h), #45 (brkvol_ext2_format.h), #60 (cutover) |
| [ACPI machine language and sleep states](acpi-machine-language-and-sleep-states.md) | #46 (acpi_s5_aml.h), #61 (cutover) |
| [AHCI command lists](ahci-command-lists.md) | #47 (ahci_read_plan.h, ahci_write_plan.h, ahci_completion.h), #63 (cutover) |
| [Crash-surviving records](crash-surviving-records.md) | #53 (lastlog_format.h, CRC-32 from panic_journal.h) |
| [ATA TRIM and discard](ata-trim.md) | #48 (ssd_trim_plan.h, ext2_trim_plan.h), #60 (cutover) |
| [GPT partition tables](gpt-partition-tables.md) | #54 (strict_gpt_inventory.h) |
| [Netlink route messages](netlink-route.md) | #50 (netlink_route.h), #62 (cutover) |
| [Address resolution protocol (ARP)](address-resolution-protocol.md) | #51 (arp_neighbor.h), #62 (cutover) |
| [TPM command format](tpm-command-format.md) | #55 (tpm_wire.h); cutover deferred to M2 |
| [PCI configuration space](pci-configuration-space.md) | #11 (split of HwFormatPciFunction), #52 (hw_inventory_format.h) |
| [Input injection](input-injection.md) | #49 (inject_parse.h, with #103) |
| [Debug job requests](debug-job-requests.md) | #113 (debug_job_wire.h) |
| [UEFI applications](uefi-applications.md) | #42 (brook_loader staticlib), #59 (UEFI skeleton review) |
| [SMBIOS structure tables](smbios-structure-tables.md) | #145 (smbios_dmi.h) |
