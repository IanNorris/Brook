# AHCI command lists

Status: partly written by port task #47 (command plans, write admission, interrupt health, MSI registers). The command list and table layout, command issue and the wait loop are filled in by #63 (cutover) and #106.

## What it is
AHCI (Advanced Host Controller Interface) is how an OS talks to a SATA controller. The OS never pokes the disk directly. For each port it keeps a **command list** of up to 32 **command headers** in memory. Each header points at a **command table** that holds the command itself, a **FIS** (Frame Information Structure: the bytes sent to the disk), and a **PRDT** (Physical Region Descriptor Table: where in memory the data goes). The OS sets a bit in the port's command-issue register, the controller fetches the table by DMA, runs the command, and signals completion (a bit clearing, and optionally an interrupt).

## Why an OS cares
Everything on the Dell's SATA disk, including boot, goes through this path. A wrong LBA, a transfer that crosses its buffer, or a write outside the area the caller owns turns into a corrupted disk, so Brook builds each command as a plain value first (a "plan") and checks the plan before anything is submitted.

## Data layout or protocol
**Register host-to-device FIS** (20 bytes, the only kind Brook sends): byte 0 is 0x27, byte 1 has bit 7 set ("this is a command"), byte 2 the ATA command, bytes 4 to 6 and 8 to 10 the 48-bit LBA (low and high halves), byte 7 the device register (0x40 selects LBA mode), bytes 12 and 13 the sector count. Brook uses the 48-bit commands: IDENTIFY DEVICE (0xEC), READ DMA EXT (0x25), WRITE DMA EXT (0x35) and FLUSH CACHE EXT (0xEA).

**Command header flags**: the low five bits are the FIS length in 32-bit words (5 for a 20-byte FIS); bit 6 means the data moves from memory to disk (a write).

**PRDT entry**: a 64-bit data address and a byte count stored as "count minus one". Brook uses one entry per command, so a transfer is at most 64 KiB, which is 128 sectors of 512 bytes. Addresses and lengths must be even. Without 64-bit DMA support in the controller, the whole buffer must lie below 4 GiB.

**Planning rules** (`AhciCommandPlan.rs`): a read or write needs 1 to 128 sectors, a start LBA inside the 48-bit space, and the whole range inside the disk. A flush is planned only if the disk advertises FLUSH CACHE EXT.

**Flush capability** (`AtaFlushCapability.rs`): the IDENTIFY DEVICE answer is 256 little-endian 16-bit words in a 512-byte sector. Word 83 lists the supported command sets: bit 15 clear and bit 14 set mean the word is valid, and bit 13 means FLUSH CACHE EXT is supported. Brook requires all three (the top three bits equal 011) before it admits durable writes. A missing buffer or one shorter than 512 bytes counts as not capable. Any failed plan is all zero, so it cannot be submitted by mistake.

**Write admission** (`AhciWriteAdmission.rs`): a private write may only touch an extent that is whole sectors, not empty and does not wrap the address space. The planned WRITE DMA EXT must carry exactly the requested byte count, start at or after the extent start, and end inside it. This is what stops a caller that was given one partition from writing outside it.

**Completion waiting** (`AhciCompletionWait.rs`): the runtime waiter spins for a bounded nanosecond interval before selecting the current interrupt-sleep, yield or pause mode. Without a clock at entry it uses a bounded pause count. The tick deadline and poll limit remain active even when interrupts or clocks stall. A pure Rust step returns a request for the next clock read, command-issue read or wait action. The C++ facade performs exactly that operation after Rust returns, preserving lazy device reads and keeping scheduling and device access on the caller's side of the boundary.

**Interrupt health** (`AhciInterruptHealth.rs`): interrupts can silently stop working on some machines. A wait that timed out after a safety tick but whose command had already completed counts as a miss; eight misses in a row switch the controller to polling for good, and any real interrupt resets the count. A timeout while the command is still busy (a long flush) is not a miss.

**MSI** (`PciMessageSignalledInterrupts.rs`): the message-signalled interrupt capability sits in PCI config space after the 64-byte header. Its data register is at offset 8 from the capability start, or 12 when the device supports 64-bit message addresses (an upper-address register then takes offset 8); an optional mask register follows the data. Brook enables one message only, so the multiple-message-enable bits (4 to 6) of the message control register are cleared and the enable bit (0) set. See also pci-configuration-space.md.

## Pitfalls
- A plan that fits the PRDT can still run past the disk; the extent check, not the PRDT, protects the end of the disk.
- Compare addresses without adding first: `address + length` can wrap, so the checks subtract instead.
- A failed plan must not leave half a plan in the caller's variable. The reference C++ was inconsistent here (the DMA helper left the caller's plan alone on failure, the others zeroed it); the Rust exports return the plan together with a success flag so the facade copies exactly what the C++ did.
- The enabled message-control value keeps bits the device reported (64-bit, masking); clearing them would change the layout it uses.

## References
- Brook code that implements it: `rust/kernel/src/storage/ahci_commands/` (exports in `rust/kernel/src/exports/AhciCommandPlansExports.rs` and `AtaFlushCapabilityExports.rs`). The wait loop (#114) uses `AhciCompletionWaitExports.rs` and `rust_facade/AhciCompletion.h`; the original C++ remains active until cutover.
- Specification: Serial ATA AHCI 1.3.1 Specification (Intel), sections 4 (host memory structures) and 5 (HBA registers); ATA8-ACS for the commands.
