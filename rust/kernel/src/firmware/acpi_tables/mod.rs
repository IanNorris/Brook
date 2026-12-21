//! Pure ACPI system description table readers (docs/os-concepts/acpi-tables.md).
#![forbid(unsafe_code)]
#[allow(non_snake_case)]
pub mod AcpiBytes;
#[allow(non_snake_case)]
pub mod AcpiFadt;
#[allow(non_snake_case)]
pub mod AcpiTableReader;

#[cfg(test)]
mod tests {
    // Initialized synthetic memory for pure step-machine tests. No physical mapping or callbacks.
    use super::{AcpiBytes::*, AcpiFadt as Fadt, AcpiTableReader as Reader};
    use alloc::vec;

    const Rsdp: usize = 64;
    const Root: usize = 128;
    const FadtAt: usize = 256;
    const MadtAt: usize = 640;
    const DsdtAt: usize = 768;

    fn put(data: &mut [u8], offset: usize, value: u64, count: usize) {
        data[offset..offset + count].copy_from_slice(&value.to_le_bytes()[..count]);
    }
    fn checksum(data: &mut [u8], offset: usize) {
        data[offset] = 0;
        data[offset] = 0u8.wrapping_sub(data.iter().fold(0u8, |sum, byte| sum.wrapping_add(*byte)));
    }
    fn header(data: &mut [u8], signature: &[u8; 4]) {
        data[..4].copy_from_slice(signature);
        let length = data.len() as u64;
        put(data, 4, length, 4);
        data[8] = 6;
    }
    fn fixture(extended: bool) -> alloc::vec::Vec<u8> {
        let mut bytes = vec![0u8; 1024];
        let rsdp = &mut bytes[Rsdp..Rsdp + 36];
        rsdp[..8].copy_from_slice(b"RSD PTR ");
        put(rsdp, 16, Root as u64, 4);
        if extended {
            rsdp[15] = 2;
            put(rsdp, 20, 36, 4);
            put(rsdp, 24, Root as u64, 8);
        }
        checksum(&mut rsdp[..20], 8);
        checksum(rsdp, 32);
        let root_length = if extended { 52 } else { 44 };
        let root = &mut bytes[Root..Root + root_length];
        header(root, if extended { b"XSDT" } else { b"RSDT" });
        let width = if extended { 8 } else { 4 };
        put(root, 36, FadtAt as u64, width);
        put(root, 36 + width, MadtAt as u64, width);
        checksum(root, 9);
        let fadt = &mut bytes[FadtAt..FadtAt + 276];
        header(fadt, b"FACP");
        put(fadt, 36, 512, 4);
        put(fadt, 40, DsdtAt as u64, 4);
        put(fadt, 46, 9, 2);
        put(fadt, 48, 0xb2, 4);
        fadt[52] = 0xd1;
        put(fadt, 64, 0x404, 4);
        put(fadt, 68, 0x504, 4);
        put(fadt, 76, 0x408, 4);
        fadt[89] = 2;
        fadt[91] = 4;
        put(fadt, 112, (1 << 10) | (1 << 8), 4);
        fadt[116] = 1;
        fadt[117] = 8;
        fadt[119] = 1;
        put(fadt, 120, 0xcf9, 8);
        fadt[128] = 6;
        put(fadt, 132, 512, 8);
        put(fadt, 140, DsdtAt as u64, 8);
        for (offset, port, width, access) in [
            (172, 0x404, 16, 2),
            (184, 0x504, 16, 2),
            (208, 0x408, 32, 3),
        ] {
            fadt[offset] = 1;
            fadt[offset + 1] = width;
            fadt[offset + 3] = access;
            put(fadt, offset + 4, port, 8);
        }
        checksum(fadt, 9);
        let madt = &mut bytes[MadtAt..MadtAt + 50];
        header(madt, b"APIC");
        madt[44..50].copy_from_slice(&[4, 6, 0, 3, 4, 5]);
        checksum(madt, 9);
        let dsdt = &mut bytes[DsdtAt..DsdtAt + 36];
        header(dsdt, b"DSDT");
        checksum(dsdt, 9);
        bytes
    }
    fn read(memory: &[u8], address: u64, length: u32) -> Option<&[u8]> {
        let offset: usize = address.try_into().ok()?;
        memory.get(offset..)?.get(..length as usize)
    }
    fn drive(
        memory: &[u8],
        mut step: Reader::AcpiReaderStep,
        fail_at: u32,
    ) -> Reader::AcpiReaderStep {
        let mut calls = 0;
        while step.read == 1 {
            calls += 1;
            assert!(calls < 100 && step.length <= AcpiChecksumChunkBytes);
            let answer = if calls == fail_at {
                None
            } else {
                read(memory, step.physical, step.length)
            };
            step = Reader::advance(step.cursor, answer.is_some(), answer.unwrap_or(&[]));
        }
        step
    }
    fn drive_fadt(
        memory: &[u8],
        mut step: Fadt::AcpiFadtStep,
        fail_at: u32,
    ) -> Fadt::AcpiFadtOutcome {
        let mut calls = 0;
        while step.read == 1 {
            calls += 1;
            assert!(calls < 20 && step.length <= AcpiChecksumChunkBytes);
            let answer = if calls == fail_at {
                None
            } else {
                read(memory, step.physical, step.length)
            };
            step = Fadt::advance(step.cursor, answer.is_some(), answer.unwrap_or(&[]));
        }
        step.outcome
    }
    #[test]
    fn root_and_table_steps() {
        for extended in [false, true] {
            let memory = fixture(extended);
            let initialization = drive(&memory, Reader::begin_initialize(Rsdp as u64), 0);
            assert_eq!(initialization.succeeded, 1);
            let state = initialization.cursor.state;
            assert!(state.initialized());
            assert_eq!(
                drive(&memory, Reader::begin_dsdt(DsdtAt as u64), 0).succeeded,
                1
            );
            assert_eq!(
                drive(&memory, Reader::begin_dsdt(FadtAt as u64), 0).succeeded,
                0
            );
            assert_eq!(state.root_entry_count(), 2);
            let step = drive(
                &memory,
                Reader::begin_lookup(state, Reader::AcpiReaderOperation::Find, 0, *b"APIC"),
                0,
            );
            assert_eq!(step.succeeded, 1);
            assert_eq!(step.cursor.address, MadtAt as u64);
            assert_eq!(step.cursor.header.get(..4), Some(&b"APIC"[..]));
            let first = drive(
                &memory,
                Reader::begin_lookup(state, Reader::AcpiReaderOperation::RootEntry, 0, [0; 4]),
                0,
            );
            assert_eq!(first.cursor.address, FadtAt as u64);
            assert_eq!(first.succeeded, 1);
            let missing = drive(
                &memory,
                Reader::begin_lookup(state, Reader::AcpiReaderOperation::Find, 0, *b"SSDT"),
                0,
            );
            assert_eq!(missing.succeeded, 0);
            assert_eq!(
                drive(&memory, Reader::begin_checksum(FadtAt as u64, 276), 0).succeeded,
                1
            );
            assert_eq!(
                drive(&memory, Reader::begin_checksum(FadtAt as u64, 276), 2).succeeded,
                0
            );
            assert_eq!(
                drive(&memory, Reader::begin_initialize(Rsdp as u64), 1).succeeded,
                0
            );
        }
    }
    #[test]
    fn fadt_fixed_fields_and_refusals() {
        use Fadt::AcpiFadtOperation::*;
        let memory = fixture(true);
        let begin = |op| Fadt::begin(op, FadtAt as u64, 276, 6);
        let reset = drive_fadt(&memory, begin(Reset), 0);
        assert_eq!((reset.available, reset.port, reset.value), (1, 0xcf9, 6));
        let timer = drive_fadt(&memory, begin(Timer), 0);
        assert_eq!((timer.available, timer.port, timer.wide), (1, 0x408, 1));
        let sleep = drive_fadt(&memory, begin(Sleep), 0);
        assert_eq!((sleep.pm1a, sleep.pm1b), (0x404, 0x504));
        let legacy = drive_fadt(&memory, begin(Legacy), 0);
        assert_eq!(
            (legacy.address, legacy.sci, legacy.pm1a, legacy.pm1b),
            (512, 9, 0x404, 0x504)
        );
        assert_eq!((legacy.smi_command, legacy.acpi_enable), (0xb2, 0xd1));
        assert_eq!(drive_fadt(&memory, begin(Dsdt), 0).address, DsdtAt as u64);
        assert_eq!(
            drive_fadt(&memory, begin(Reset), 1).reason,
            Fadt::AcpiFadtReason::ResetUnreadable as u32
        );
        assert_eq!(
            drive_fadt(&memory, begin(Sleep), 1).reason,
            Fadt::AcpiFadtReason::SleepUnreadable as u32
        );
        assert_eq!(drive_fadt(&memory, begin(Legacy), 1).address, 0);
        assert_eq!(
            Fadt::begin(Sleep, FadtAt as u64, 36, 6).outcome.reason,
            Fadt::AcpiFadtReason::SleepShort as u32
        );
    }
    #[test]
    fn bytes_and_cursor_bounds() {
        assert!(copy_allowed(1, 1));
        assert!(!copy_allowed(0, 1));
        assert!(!copy_allowed(u64::MAX, 1));
        assert!(header_length_valid(AcpiHeaderBytes));
        assert!(!header_length_valid(AcpiMaximumTableBytes + 1));
        assert_eq!(table_copy_address(64, 100, 20, 80), Some(84));
        assert_eq!(table_copy_address(64, 100, 20, 81), None);
        assert!(s5_available(1));
        assert!(!s5_available(0));
        let mut memory = fixture(true);
        assert!(normalize_madt(&mut memory[MadtAt..MadtAt + 50]));
        assert_eq!(&memory[MadtAt + 47..MadtAt + 50], &[0, 0, 0]);
        assert!(!normalize_madt(&mut memory[MadtAt..MadtAt + 43]));
        let mut cursor = Reader::begin_initialize(Rsdp as u64).cursor;
        cursor.phase = u32::MAX;
        assert_eq!(Reader::advance(cursor, true, &[0; 20]).read, 0);
        let mut fadt = Fadt::begin(Fadt::AcpiFadtOperation::Sleep, FadtAt as u64, 276, 6).cursor;
        fadt.phase = u32::MAX;
        assert_eq!(Fadt::advance(fadt, true, &[0; 4]).read, 0);
        assert!(Reader::AcpiReaderOperation::try_from(u32::MAX).is_err());
        assert!(Fadt::AcpiFadtOperation::try_from(u32::MAX).is_err());
    }
}
