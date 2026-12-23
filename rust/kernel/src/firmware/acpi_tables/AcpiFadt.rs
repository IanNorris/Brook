//! Fixed ACPI register and DSDT discovery from an already validated FADT.
//! All reads are emitted as requests to the C++ owner of the physical reader.
#![forbid(unsafe_code)]
use super::AcpiBytes::*;
use brook_shared::utilities::byte_order::ByteOrder::{read_u16_le, read_u32_le, read_u64_le};

const FadtLegacyDsdt: u32 = 40;
const FadtExtendedDsdt: u32 = 140;
const FadtLegacyFacs: u32 = 36;
const FadtExtendedFacs: u32 = 132;
const FadtSci: u32 = 46;
const FadtSmi: u32 = 48;
const FadtEnable: u32 = 52;
const FadtLegacyControlA: u32 = 64;
const FadtLegacyControlB: u32 = 68;
const FadtLegacyTimer: u32 = 76;
const FadtControlLength: u32 = 89;
const FadtTimerLength: u32 = 91;
const FadtFlags: u32 = 112;
const FadtControlGasA: u32 = 172;
const FadtControlGasB: u32 = 184;
const FadtTimerGas: u32 = 208;
const GasBytes: u32 = 12;
const DwordBytes: u32 = 4;
const QwordBytes: u32 = 8;
const ByteBitWidth: u8 = 8;
const WordBitWidth: u8 = 16;
const TimerShortBitWidth: u8 = 24;
const TimerWideBitWidth: u8 = 32;
const DwordAccess: u8 = 3;
const GasSpaceOffset: usize = 0;
const GasWidthOffset: usize = 1;
const GasBitOffset: usize = 2;
const GasAccessOffset: usize = 3;
const GasAddressOffset: usize = 4;
const ResetGasOffset: usize = 4;
const ResetValueOffset: usize = 16;
const FadtCursorStampSeed: u64 = 0x00ac_edfa_d701;
const ResetFieldsBytes: u32 = 17;
const MinimumFixedFields: u32 = FadtFlags + DwordBytes;
const ResetSupported: u32 = 1 << 10;
const TimerWide: u32 = 1 << 8;
const HardwareReduced: u32 = 1 << 20;
const SystemIo: u8 = 1;
const WordBytes: u32 = 2;
const Pm1ControlBytes: u8 = 2;
const WordPortAlignment: u16 = 2;
const MinimumResetRevision: u8 = 2;
const UnspecifiedAccess: u8 = 0;
const ByteAccess: u8 = 1;
const WordAccess: u8 = 2;
const TimerMaximumPort: u64 = 65532;
const WordMaximumPort: u64 = 65534;
const ByteMaximumPort: u64 = 65535;
const FacsAlignment: u64 = 64;

#[repr(u32)]
#[derive(Clone, Copy, PartialEq, Eq)]
pub enum AcpiFadtOperation {
    Dsdt,
    Reset,
    Timer,
    Sleep,
    Legacy,
}
use AcpiFadtOperation::*;
impl TryFrom<u32> for AcpiFadtOperation {
    type Error = ();
    fn try_from(value: u32) -> Result<Self, ()> {
        [Dsdt, Reset, Timer, Sleep, Legacy]
            .get(value as usize)
            .copied()
            .ok_or(())
    }
}
#[repr(u32)]
#[derive(Clone, Copy, PartialEq, Eq)]
pub enum AcpiFadtReason {
    NoReason,
    ResetMissing,
    ResetUnavailable,
    ResetUnreadable,
    ResetUnsupported,
    ResetGas,
    ResetReady,
    SleepMissing,
    SleepShort,
    SleepUnreadable,
    SleepReduced,
    SleepLength,
    SleepControlA,
    SleepControlB,
}
use AcpiFadtReason::*;
#[repr(u32)]
#[derive(Clone, Copy, PartialEq, Eq)]
enum Phase {
    DsdtLegacy,
    DsdtExtended,
    ResetFields,
    TimerLegacy,
    TimerLength,
    TimerFlags,
    TimerGas,
    SleepFlags,
    SleepA,
    SleepB,
    SleepLengthField,
    LegacyFlags,
    LegacyFacs,
    LegacySci,
    LegacySmi,
    LegacyEnable,
    LegacyA,
    LegacyB,
    LegacyLength,
    LegacyExtended,
    ControlA,
    ControlB,
}
use Phase::*;
impl TryFrom<u32> for Phase {
    type Error = ();
    fn try_from(value: u32) -> Result<Self, ()> {
        [
            DsdtLegacy,
            DsdtExtended,
            ResetFields,
            TimerLegacy,
            TimerLength,
            TimerFlags,
            TimerGas,
            SleepFlags,
            SleepA,
            SleepB,
            SleepLengthField,
            LegacyFlags,
            LegacyFacs,
            LegacySci,
            LegacySmi,
            LegacyEnable,
            LegacyA,
            LegacyB,
            LegacyLength,
            LegacyExtended,
            ControlA,
            ControlB,
        ]
        .get(value as usize)
        .copied()
        .ok_or(())
    }
}
impl Phase {
    fn field(self) -> (u32, u32) {
        match self {
            DsdtLegacy => (FadtLegacyDsdt, DwordBytes),
            DsdtExtended => (FadtExtendedDsdt, QwordBytes),
            ResetFields => (FadtFlags, ResetFieldsBytes),
            TimerLegacy => (FadtLegacyTimer, DwordBytes),
            TimerLength => (FadtTimerLength, 1),
            TimerFlags | SleepFlags | LegacyFlags => (FadtFlags, DwordBytes),
            TimerGas => (FadtTimerGas, GasBytes),
            SleepA | LegacyA => (FadtLegacyControlA, DwordBytes),
            SleepB | LegacyB => (FadtLegacyControlB, DwordBytes),
            SleepLengthField | LegacyLength => (FadtControlLength, 1),
            LegacyFacs => (FadtLegacyFacs, DwordBytes),
            LegacySci => (FadtSci, WordBytes),
            LegacySmi => (FadtSmi, DwordBytes),
            LegacyEnable => (FadtEnable, 1),
            LegacyExtended => (FadtExtendedFacs, QwordBytes),
            ControlA => (FadtControlGasA, GasBytes),
            ControlB => (FadtControlGasB, GasBytes),
        }
    }
    fn belongs_to(self, operation: AcpiFadtOperation) -> bool {
        match operation {
            Dsdt => matches!(self, DsdtLegacy | DsdtExtended),
            Reset => self == ResetFields,
            Timer => matches!(self, TimerLegacy | TimerLength | TimerFlags | TimerGas),
            Sleep => matches!(
                self,
                SleepFlags | SleepA | SleepB | SleepLengthField | ControlA | ControlB
            ),
            Legacy => matches!(
                self,
                LegacyFlags
                    | LegacyFacs
                    | LegacySci
                    | LegacySmi
                    | LegacyEnable
                    | LegacyA
                    | LegacyB
                    | LegacyLength
                    | LegacyExtended
                    | ControlA
                    | ControlB
            ),
        }
    }
}
#[repr(C)]
#[derive(Clone, Copy, Debug, Default)]
pub struct AcpiFadtCursor {
    pub address: u64,
    pub value: u64,
    pub seal: u64,
    pub length: u32,
    pub operation: u32,
    pub phase: u32,
    pub flags: u32,
    pub legacy_a: u32,
    pub legacy_b: u32,
    pub smi: u32,
    pub sci: u16,
    pub port_a: u16,
    pub port_b: u16,
    pub control_length: u8,
    pub enable: u8,
}
const _: () = assert!(core::mem::size_of::<AcpiFadtCursor>() <= MaximumCursorBytes);
impl AcpiFadtCursor {
    fn stamp(self) -> u64 {
        let mut value = FadtCursorStampSeed;
        for field in [
            self.address,
            self.value,
            u64::from(self.length),
            u64::from(self.operation),
            u64::from(self.phase),
            u64::from(self.flags),
            u64::from(self.legacy_a),
            u64::from(self.legacy_b),
            u64::from(self.smi),
            u64::from(self.sci),
            u64::from(self.port_a),
            u64::from(self.port_b),
            u64::from(self.control_length),
            u64::from(self.enable),
        ] {
            value = stamp(value, field);
        }
        value
    }
    fn valid(self) -> bool {
        if self.seal != self.stamp() || self.address == 0 || !header_length_valid(self.length) {
            return false;
        }
        let (Ok(operation), Ok(phase)) = (
            AcpiFadtOperation::try_from(self.operation),
            Phase::try_from(self.phase),
        ) else {
            return false;
        };
        let (offset, length) = phase.field();
        let Some(physical) = checked_address(self.address, u64::from(offset)) else {
            return false;
        };
        if !phase.belongs_to(operation)
            || offset + length > self.length
            || !copy_allowed(physical, length)
        {
            return false;
        }
        if matches!(operation, Timer | Sleep | Legacy) && self.length < MinimumFixedFields {
            return false;
        }
        if operation == Legacy && phase != LegacyFlags && self.flags & HardwareReduced != 0 {
            return false;
        }
        if matches!(phase, ControlA | ControlB) {
            if self.control_length != Pm1ControlBytes || self.flags & HardwareReduced != 0 {
                return false;
            }
            if phase == ControlB
                && (self.port_a == 0
                    || !self.port_a.is_multiple_of(WordPortAlignment)
                    || u64::from(self.port_a) > WordMaximumPort)
            {
                return false;
            }
            if operation == Legacy
                && (self.sci == 0 || self.value == 0 || !self.value.is_multiple_of(FacsAlignment))
            {
                return false;
            }
        }
        if matches!(
            phase,
            LegacySmi | LegacyEnable | LegacyA | LegacyB | LegacyLength | LegacyExtended
        ) && self.sci == 0
        {
            return false;
        }
        if phase == LegacyExtended && self.control_length != Pm1ControlBytes {
            return false;
        }
        if phase == TimerGas && u32::from(self.control_length) != DwordBytes {
            return false;
        }
        if matches!(
            phase,
            DsdtExtended
                | TimerLength
                | TimerFlags
                | TimerGas
                | LegacySci
                | LegacySmi
                | LegacyEnable
                | LegacyA
                | LegacyB
                | LegacyLength
                | LegacyExtended
        ) && self.value > u64::from(u32::MAX)
        {
            return false;
        }
        true
    }
}
#[repr(C)]
#[derive(Clone, Copy, Debug, Default)]
pub struct AcpiFadtOutcome {
    pub address: u64,
    pub reason: u32,
    pub smi_command: u32,
    pub sci: u16,
    pub port: u16,
    pub pm1a: u16,
    pub pm1b: u16,
    pub acpi_enable: u8,
    pub value: u8,
    pub available: u8,
    pub wide: u8,
}
#[repr(C)]
#[derive(Clone, Copy, Debug, Default)]
pub struct AcpiFadtStep {
    pub cursor: AcpiFadtCursor,
    pub physical: u64,
    pub length: u32,
    pub read: u8,
    pub outcome: AcpiFadtOutcome,
}
fn done(outcome: AcpiFadtOutcome) -> AcpiFadtStep {
    AcpiFadtStep {
        outcome,
        ..Default::default()
    }
}
fn refusal(reason: AcpiFadtReason) -> AcpiFadtStep {
    done(AcpiFadtOutcome {
        reason: reason as u32,
        ..Default::default()
    })
}
pub fn invalid() -> AcpiFadtStep {
    refusal(AcpiFadtReason::NoReason)
}
fn read_failure(cursor: AcpiFadtCursor, phase: Phase) -> AcpiFadtStep {
    if cursor.operation == Reset as u32 {
        return refusal(ResetUnreadable);
    }
    if cursor.operation == Sleep as u32 {
        return refusal(match phase {
            ControlA => SleepControlA,
            ControlB => SleepControlB,
            _ => SleepUnreadable,
        });
    }
    invalid()
}
fn request(mut cursor: AcpiFadtCursor, phase: Phase) -> AcpiFadtStep {
    let (offset, length) = phase.field();
    if offset + length > cursor.length {
        return read_failure(cursor, phase);
    }
    let Some(physical) = checked_address(cursor.address, u64::from(offset)) else {
        return read_failure(cursor, phase);
    };
    if !copy_allowed(physical, length) {
        return read_failure(cursor, phase);
    }
    cursor.phase = phase as u32;
    cursor.seal = cursor.stamp();
    AcpiFadtStep {
        cursor,
        physical,
        length,
        read: 1,
        outcome: Default::default(),
    }
}
pub fn begin(
    operation: AcpiFadtOperation,
    address: u64,
    length: u32,
    revision: u8,
) -> AcpiFadtStep {
    if address == 0 || !header_length_valid(length) {
        return refusal(match operation {
            Reset => ResetMissing,
            Sleep => SleepMissing,
            _ => AcpiFadtReason::NoReason,
        });
    }
    let cursor = AcpiFadtCursor {
        address,
        length,
        operation: operation as u32,
        ..Default::default()
    };
    match operation {
        Dsdt if length >= FadtLegacyDsdt + DwordBytes => request(cursor, DsdtLegacy),
        Reset if revision >= MinimumResetRevision && length >= FadtFlags + ResetFieldsBytes => {
            request(cursor, ResetFields)
        }
        Reset => refusal(ResetUnavailable),
        Sleep if length < MinimumFixedFields => refusal(SleepShort),
        Sleep => request(cursor, SleepFlags),
        Timer if length >= MinimumFixedFields => request(cursor, TimerLegacy),
        Legacy if length >= MinimumFixedFields => request(cursor, LegacyFlags),
        _ => invalid(),
    }
}
fn control_port(legacy: u32, gas: Option<&[u8]>) -> Option<u16> {
    let mut port = u64::from(legacy);
    if let Some(gas) = gas {
        let address = read_u64_le(gas, GasAddressOffset)?;
        if address != 0 {
            if read_u8(gas, GasSpaceOffset)? != SystemIo
                || read_u8(gas, GasWidthOffset)? != WordBitWidth
                || read_u8(gas, GasBitOffset)? != 0
                || !matches!(
                    read_u8(gas, GasAccessOffset)?,
                    UnspecifiedAccess | WordAccess
                )
                || (legacy != 0 && port != address)
            {
                return Option::None;
            }
            port = address;
        }
    }
    if port > WordMaximumPort || port % u64::from(WordPortAlignment) != 0 {
        return Option::None;
    }
    Some(port as u16)
}
fn finish_ports(cursor: AcpiFadtCursor) -> AcpiFadtStep {
    if cursor.operation == Sleep as u32 {
        return done(AcpiFadtOutcome {
            pm1a: cursor.port_a,
            pm1b: cursor.port_b,
            ..Default::default()
        });
    }
    done(AcpiFadtOutcome {
        address: cursor.value,
        sci: cursor.sci,
        pm1a: cursor.port_a,
        pm1b: cursor.port_b,
        smi_command: cursor.smi,
        acpi_enable: cursor.enable,
        ..Default::default()
    })
}
fn control_answer(mut cursor: AcpiFadtCursor, phase: Phase, gas: Option<&[u8]>) -> AcpiFadtStep {
    let legacy = if phase == ControlA {
        cursor.legacy_a
    } else {
        cursor.legacy_b
    };
    let Some(port) = control_port(legacy, gas) else {
        return read_failure(cursor, phase);
    };
    if phase == ControlA {
        if port == 0 {
            return read_failure(cursor, phase);
        }
        cursor.port_a = port;
        return control_request(cursor, ControlB);
    }
    if port == cursor.port_a {
        return read_failure(cursor, phase);
    }
    cursor.port_b = port;
    finish_ports(cursor)
}
fn control_request(cursor: AcpiFadtCursor, phase: Phase) -> AcpiFadtStep {
    let (offset, length) = phase.field();
    if cursor.length >= offset + length {
        request(cursor, phase)
    } else {
        control_answer(cursor, phase, Option::None)
    }
}
fn legacy_controls(mut cursor: AcpiFadtCursor, extended: u64) -> AcpiFadtStep {
    if extended != 0 && cursor.value != 0 && extended != cursor.value {
        return invalid();
    }
    if extended != 0 {
        cursor.value = extended
    }
    if cursor.value == 0 || !cursor.value.is_multiple_of(FacsAlignment) {
        return invalid();
    }
    control_request(cursor, ControlA)
}
fn finish_timer(port: u64, flags: u32) -> AcpiFadtStep {
    if port == 0 || port > TimerMaximumPort {
        return invalid();
    }
    done(AcpiFadtOutcome {
        port: port as u16,
        available: 1,
        wide: u8::from(flags & TimerWide != 0),
        ..Default::default()
    })
}
fn finish_dsdt(address: u64) -> AcpiFadtStep {
    done(AcpiFadtOutcome {
        address,
        ..Default::default()
    })
}
fn reset_answer(bytes: &[u8]) -> AcpiFadtStep {
    let Some(flags) = read_u32_le(bytes, 0) else {
        return invalid();
    };
    if flags & ResetSupported == 0 {
        return refusal(ResetUnsupported);
    }
    let Some(port) = read_u64_le(bytes, ResetGasOffset + GasAddressOffset) else {
        return invalid();
    };
    if read_u8(bytes, ResetGasOffset + GasSpaceOffset) != Some(SystemIo)
        || read_u8(bytes, ResetGasOffset + GasWidthOffset) != Some(ByteBitWidth)
        || read_u8(bytes, ResetGasOffset + GasBitOffset) != Some(0)
        || !matches!(
            read_u8(bytes, ResetGasOffset + GasAccessOffset),
            Some(UnspecifiedAccess | ByteAccess)
        )
        || port == 0
        || port > ByteMaximumPort
    {
        return refusal(ResetGas);
    }
    let Some(value) = read_u8(bytes, ResetValueOffset) else {
        return invalid();
    };
    done(AcpiFadtOutcome {
        port: port as u16,
        value,
        available: 1,
        reason: ResetReady as u32,
        ..Default::default()
    })
}
fn timer_gas(cursor: AcpiFadtCursor, bytes: &[u8]) -> AcpiFadtStep {
    let Some(extended) = read_u64_le(bytes, GasAddressOffset) else {
        return invalid();
    };
    let mut port = cursor.value;
    if extended != 0
        && read_u8(bytes, GasSpaceOffset) == Some(SystemIo)
        && matches!(
            read_u8(bytes, GasWidthOffset),
            Some(TimerShortBitWidth | TimerWideBitWidth)
        )
        && read_u8(bytes, GasBitOffset) == Some(0)
        && matches!(
            read_u8(bytes, GasAccessOffset),
            Some(UnspecifiedAccess | DwordAccess)
        )
        && extended <= TimerMaximumPort
    {
        port = extended
    }
    finish_timer(port, cursor.flags)
}
pub fn advance(mut cursor: AcpiFadtCursor, succeeded: bool, bytes: &[u8]) -> AcpiFadtStep {
    if !cursor.valid() {
        return invalid();
    }
    let Ok(phase) = Phase::try_from(cursor.phase) else {
        return invalid();
    };
    let (_, length) = phase.field();
    if !succeeded {
        return if bytes.is_empty() {
            read_failure(cursor, phase)
        } else {
            invalid()
        };
    }
    if bytes.len() != length as usize {
        return invalid();
    }
    // Each fixed-field read is exactly sized by its phase; value decoding never
    // trusts the table length or a forged cursor to index the lent buffer.
    let value = match length {
        1 => read_u8(bytes, 0).map(u64::from),
        WordBytes => read_u16_le(bytes, 0).map(u64::from),
        DwordBytes => read_u32_le(bytes, 0).map(u64::from),
        QwordBytes => read_u64_le(bytes, 0),
        _ => Some(0),
    };
    let Some(value) = value else { return invalid() };
    match phase {
        DsdtLegacy => {
            cursor.value = value;
            if cursor.length >= FadtExtendedDsdt + QwordBytes {
                request(cursor, DsdtExtended)
            } else {
                finish_dsdt(value)
            }
        }
        DsdtExtended => finish_dsdt(if value != 0 { value } else { cursor.value }),
        ResetFields => reset_answer(bytes),
        TimerLegacy => {
            cursor.value = value;
            request(cursor, TimerLength)
        }
        TimerLength => {
            cursor.control_length = value as u8;
            request(cursor, TimerFlags)
        }
        TimerFlags => {
            if u32::from(cursor.control_length) != DwordBytes {
                return invalid();
            }
            cursor.flags = value as u32;
            if cursor.length >= FadtTimerGas + GasBytes {
                request(cursor, TimerGas)
            } else {
                finish_timer(cursor.value, cursor.flags)
            }
        }
        TimerGas => timer_gas(cursor, bytes),
        SleepFlags => {
            cursor.flags = value as u32;
            request(cursor, SleepA)
        }
        SleepA => {
            cursor.legacy_a = value as u32;
            request(cursor, SleepB)
        }
        SleepB => {
            cursor.legacy_b = value as u32;
            request(cursor, SleepLengthField)
        }
        SleepLengthField => {
            if cursor.flags & HardwareReduced != 0 {
                return refusal(SleepReduced);
            }
            if value != u64::from(Pm1ControlBytes) {
                return refusal(SleepLength);
            }
            cursor.control_length = value as u8;
            control_request(cursor, ControlA)
        }
        LegacyFlags => {
            if value & u64::from(HardwareReduced) != 0 {
                return invalid();
            }
            cursor.flags = value as u32;
            request(cursor, LegacyFacs)
        }
        LegacyFacs => {
            cursor.value = value;
            request(cursor, LegacySci)
        }
        LegacySci => {
            if value == 0 {
                return invalid();
            }
            cursor.sci = value as u16;
            request(cursor, LegacySmi)
        }
        LegacySmi => {
            cursor.smi = value as u32;
            request(cursor, LegacyEnable)
        }
        LegacyEnable => {
            cursor.enable = value as u8;
            request(cursor, LegacyA)
        }
        LegacyA => {
            cursor.legacy_a = value as u32;
            request(cursor, LegacyB)
        }
        LegacyB => {
            cursor.legacy_b = value as u32;
            request(cursor, LegacyLength)
        }
        LegacyLength => {
            if value != u64::from(Pm1ControlBytes) {
                return invalid();
            }
            cursor.control_length = value as u8;
            if cursor.length >= FadtExtendedFacs + QwordBytes {
                request(cursor, LegacyExtended)
            } else {
                legacy_controls(cursor, 0)
            }
        }
        LegacyExtended => legacy_controls(cursor, value),
        ControlA | ControlB => control_answer(cursor, phase, Some(bytes)),
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    fn assert_refused(mut cursor: AcpiFadtCursor, bytes: &[u8]) {
        cursor.seal = cursor.stamp();
        let step = advance(cursor, true, bytes);
        assert_eq!(step.read, 0);
        assert_eq!(
            (
                step.outcome.address,
                step.outcome.pm1a,
                step.outcome.available
            ),
            (0, 0, 0)
        );
    }
    #[test]
    fn structurally_inconsistent_fadt_cursor_is_refused_even_when_resealed() {
        let first = begin(Sleep, 256, 276, 6).cursor;
        let mut cursor = first;
        cursor.phase = ControlB as u32;
        cursor.control_length = 2;
        assert_refused(cursor, &[0; 12]);
        cursor = first;
        cursor.phase = ControlA as u32;
        cursor.control_length = 1;
        assert_refused(cursor, &[0; 12]);
        cursor = first;
        cursor.operation = Legacy as u32;
        assert_refused(cursor, &[0; 4]);
        cursor = begin(Legacy, 256, 276, 6).cursor;
        cursor.phase = LegacyExtended as u32;
        cursor.control_length = 2;
        assert_refused(cursor, &[0; 8]);
        cursor = begin(Timer, 256, 276, 6).cursor;
        cursor.phase = TimerGas as u32;
        cursor.control_length = 1;
        assert_refused(cursor, &[0; 12]);
    }
}
