//! Exports of the hardware inventory formatters, for the C++ facade
//! src/kernel/src/rust_facade/HwInventoryFormat.h (task #52). The text writer's buffer is lent as
//! `ForeignBytesMut` (it may be uninitialized) and converted with `ForeignBoundary::output_bytes`; the
//! writer's state (length and overflow) travels in and out by value, so C++ keeps the object and Rust
//! never holds one between calls. A refused call (a buffer the boundary refuses, an input that overlaps
//! the output, a state that does not fit the buffer) writes nothing and returns `succeeded: false`.
//! The name lookups return the name by value, zero padded to a fixed array. The PCI function formatter
//! (task #121) is driven by its facade: each call replays it over the reads so far.
#![deny(unsafe_code)]

use core::mem::MaybeUninit;

use crate::diagnostics::hardware_inventory::HwAcpiTables::{
    McfgOutput, format_dmar, hw_le, parse_mcfg,
};
use crate::diagnostics::hardware_inventory::HwInventoryNames::{
    NameBytes, cap_name, ext_cap_name, memory_type_name, pci_class_name, pcie_type_name,
};
use crate::diagnostics::hardware_inventory::HwPciFunction::PciFunctionAddress;
use crate::diagnostics::hardware_inventory::HwPciRegisters::PciConfigOffset;
use crate::diagnostics::hardware_inventory::HwPciTranscript::{PciFormatStep, replay_pci_function};
use crate::diagnostics::hardware_inventory::HwText::{HwText, HwTextState};
use crate::runtime::ForeignBoundary::{ForeignBoundary, ForeignBytes, ForeignBytesMut};

/// A text writer's state going in. `overflow` is a byte, never a bool, because C++ writes it.
#[repr(C)]
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct HwTextStateIn {
    pub length: u32,
    pub overflow: u8,
}

/// A text writer's state coming out; unchanged from the input when `succeeded` is false.
#[repr(C)]
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct HwTextOutcome {
    pub length: u32,
    pub overflow: bool,
    pub succeeded: bool,
}

/// What a refused call returns: the state it was given, untouched.
fn refused(state: HwTextStateIn) -> HwTextOutcome {
    HwTextOutcome {
        length: state.length,
        overflow: state.overflow != 0,
        succeeded: false,
    }
}

/// Runs `append` on a writer that continues `state` over `bytes`; refuses a state outside the buffer.
fn append_to(
    bytes: &mut [MaybeUninit<u8>],
    state: HwTextStateIn,
    append: impl FnOnce(&mut HwText<'_>),
) -> HwTextOutcome {
    let resumed = HwText::resume(
        bytes,
        HwTextState {
            length: state.length,
            overflow: state.overflow != 0,
        },
    );
    let Ok(mut text) = resumed else {
        return refused(state);
    };
    append(&mut text);
    let after = text.state();
    HwTextOutcome {
        length: after.length,
        overflow: after.overflow,
        succeeded: true,
    }
}

/// The MCFG allocation entries written, and whether the call wrote anything at all.
#[repr(C)]
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct HwMcfgOutcome {
    pub count: u32,
    pub succeeded: bool,
}

fn refused_mcfg() -> HwMcfgOutcome {
    HwMcfgOutcome {
        count: 0,
        succeeded: false,
    }
}

/// A name as the fixed array C++ prints: its characters then zeros, so NUL terminated.
#[repr(C)]
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct HwName {
    pub bytes: [u8; NameBytes],
}

/// Starts a text writer over `output`: empty text, NUL terminated when the buffer is not empty (the C++ constructor). The buffer's length is its capacity.
///
/// # Safety
/// `output` satisfies the `ForeignBytesMut` contract of `ForeignBoundary::output_bytes` for this
/// call: if its pointer is non-null, it points into one live allocation valid for writes of
/// `output.length` bytes (they need not be initialized), and nothing else reads or writes them
/// until this function returns.
// SAFETY: the attribute publishes an unmangled, brook_rust_-prefixed name (objects audit). The
// function is unsafe only for the `# Safety` contract above, which its one caller, the facade
// named below, upholds: it lends the caller's own buffers with the lengths the C++ used.
// FACADE: src/kernel/src/rust_facade/HwInventoryFormat.h#HwTextBegin
#[unsafe(no_mangle)]
#[allow(unsafe_code)]
pub unsafe extern "C" fn brook_rust_diagnostics_hw_inventory_text_begin(
    mut output: ForeignBytesMut,
) -> HwTextOutcome {
    // SAFETY: output_bytes is sound here because:
    // - `output` is valid for writes of its length in one allocation and exclusively ours for the
    //   call: this function's # Safety contract, upheld by the facade below;
    // - it yields MaybeUninit bytes, so the buffer need not be initialized;
    // - null with a length, a length above isize::MAX and address wrap are checked by output_bytes,
    //   not assumed;
    // - the slice borrows `output`, a by-value parameter, so it cannot outlive this call.
    // FACADE: src/kernel/src/rust_facade/HwInventoryFormat.h#HwTextBegin
    let Ok(bytes) = (unsafe { ForeignBoundary::output_bytes(&mut output) }) else {
        return refused(HwTextStateIn {
            length: 0,
            overflow: 0,
        });
    };
    let text = HwText::begin(bytes);
    let state = text.state();
    HwTextOutcome {
        length: state.length,
        overflow: state.overflow,
        succeeded: true,
    }
}

/// Appends one character (`HwText::ch`; `end` is the character newline).
///
/// # Safety
/// `output` satisfies the `ForeignBytesMut` contract of `ForeignBoundary::output_bytes` for this
/// call: if its pointer is non-null, it points into one live allocation valid for writes of
/// `output.length` bytes (they need not be initialized), and nothing else reads or writes them
/// until this function returns.
// SAFETY: the attribute publishes an unmangled, brook_rust_-prefixed name (objects audit). The
// function is unsafe only for the `# Safety` contract above, which its one caller, the facade
// named below, upholds: it lends the caller's own buffers with the lengths the C++ used.
// FACADE: src/kernel/src/rust_facade/HwInventoryFormat.h#HwTextCh
#[unsafe(no_mangle)]
#[allow(unsafe_code)]
pub unsafe extern "C" fn brook_rust_diagnostics_hw_inventory_text_char(
    mut output: ForeignBytesMut,
    state: HwTextStateIn,
    character: u8,
) -> HwTextOutcome {
    // SAFETY: output_bytes is sound here because:
    // - `output` is valid for writes of its length in one allocation and exclusively ours for the
    //   call: this function's # Safety contract, upheld by the facade below;
    // - it yields MaybeUninit bytes, so the buffer need not be initialized;
    // - null with a length, a length above isize::MAX and address wrap are checked by output_bytes,
    //   not assumed;
    // - the slice borrows `output`, a by-value parameter, so it cannot outlive this call.
    // FACADE: src/kernel/src/rust_facade/HwInventoryFormat.h#HwTextCh
    let Ok(bytes) = (unsafe { ForeignBoundary::output_bytes(&mut output) }) else {
        return refused(state);
    };
    append_to(bytes, state, |text| text.ch(character))
}

/// Appends `text` (`HwText::str`, or `HwText::raw` when `printable_only` is non-zero: bytes that are not printable ASCII become a dot).
///
/// # Safety
/// `output` satisfies the `ForeignBytesMut` contract of `ForeignBoundary::output_bytes` for this
/// call: if its pointer is non-null, it points into one live allocation valid for writes of
/// `output.length` bytes (they need not be initialized), and nothing else reads or writes them
/// until this function returns. `text` satisfies the `ForeignBytes` contract: if non-null, it is
/// readable for its length of initialized bytes in one allocation, not written until this function
/// returns, and it does not overlap `output` (checked here as well).
// SAFETY: the attribute publishes an unmangled, brook_rust_-prefixed name (objects audit). The
// function is unsafe only for the `# Safety` contract above, which its one caller, the facade
// named below, upholds: it lends the caller's own buffers with the lengths the C++ used.
// FACADE: src/kernel/src/rust_facade/HwInventoryFormat.h#HwTextStr
// FACADE: src/kernel/src/rust_facade/HwInventoryFormat.h#HwTextRaw
// FACADE: src/kernel/src/rust_facade/HwInventoryFormat.h#LendText
#[unsafe(no_mangle)]
#[allow(unsafe_code)]
pub unsafe extern "C" fn brook_rust_diagnostics_hw_inventory_text_string(
    mut output: ForeignBytesMut,
    state: HwTextStateIn,
    text: ForeignBytes,
    printable_only: u8,
) -> HwTextOutcome {
    // Overlap is refused before any conversion: a shared and an exclusive borrow of one byte
    // would be undefined behaviour the moment both exist.
    if ForeignBoundary::disjoint(&text, &output).is_err() {
        return refused(state);
    }
    // SAFETY: the conversions are sound here because:
    // - `output` is valid for writes of its length in one allocation and exclusively ours for the
    //   call, and `text` is readable initialized bytes nobody writes: this function's # Safety
    //   contract, upheld by the facade below;
    // - output_bytes yields MaybeUninit bytes, so the buffer need not be initialized;
    // - the input does not overlap the output: checked by disjoint just above;
    // - null with a length, lengths above isize::MAX and address wrap are checked by the
    //   conversions, not assumed;
    // - every slice borrows a by-value parameter, so none outlives this call.
    // FACADE: src/kernel/src/rust_facade/HwInventoryFormat.h#HwTextStr
    // FACADE: src/kernel/src/rust_facade/HwInventoryFormat.h#HwTextRaw
    // FACADE: src/kernel/src/rust_facade/HwInventoryFormat.h#LendText
    let (Ok(bytes), Ok(text_bytes)) = (unsafe {
        (
            ForeignBoundary::output_bytes(&mut output),
            ForeignBoundary::readable_bytes(&text),
        )
    }) else {
        return refused(state);
    };
    append_to(bytes, state, |writer| {
        if printable_only != 0 {
            writer.raw(text_bytes);
        } else {
            writer.string(text_bytes);
        }
    })
}

/// Appends `value` in hexadecimal, zero padded to `digits` (`HwText::hex`), after `0x` when `prefix` is non-zero (`HwText::hx`).
///
/// # Safety
/// `output` satisfies the `ForeignBytesMut` contract of `ForeignBoundary::output_bytes` for this
/// call: if its pointer is non-null, it points into one live allocation valid for writes of
/// `output.length` bytes (they need not be initialized), and nothing else reads or writes them
/// until this function returns.
// SAFETY: the attribute publishes an unmangled, brook_rust_-prefixed name (objects audit). The
// function is unsafe only for the `# Safety` contract above, which its one caller, the facade
// named below, upholds: it lends the caller's own buffers with the lengths the C++ used.
// FACADE: src/kernel/src/rust_facade/HwInventoryFormat.h#HwTextHex
#[unsafe(no_mangle)]
#[allow(unsafe_code)]
pub unsafe extern "C" fn brook_rust_diagnostics_hw_inventory_text_hex(
    mut output: ForeignBytesMut,
    state: HwTextStateIn,
    value: u64,
    digits: u32,
    prefix: u8,
) -> HwTextOutcome {
    // SAFETY: output_bytes is sound here because:
    // - `output` is valid for writes of its length in one allocation and exclusively ours for the
    //   call: this function's # Safety contract, upheld by the facade below;
    // - it yields MaybeUninit bytes, so the buffer need not be initialized;
    // - null with a length, a length above isize::MAX and address wrap are checked by output_bytes,
    //   not assumed;
    // - the slice borrows `output`, a by-value parameter, so it cannot outlive this call.
    // FACADE: src/kernel/src/rust_facade/HwInventoryFormat.h#HwTextHex
    let Ok(bytes) = (unsafe { ForeignBoundary::output_bytes(&mut output) }) else {
        return refused(state);
    };
    append_to(bytes, state, |text| {
        if prefix != 0 {
            text.hx(value, digits);
        } else {
            text.hex(value, digits);
        }
    })
}

/// Appends `value` in decimal (`HwText::dec`), or as a byte size with its unit when `as_size` is non-zero (`HwText::size`).
///
/// # Safety
/// `output` satisfies the `ForeignBytesMut` contract of `ForeignBoundary::output_bytes` for this
/// call: if its pointer is non-null, it points into one live allocation valid for writes of
/// `output.length` bytes (they need not be initialized), and nothing else reads or writes them
/// until this function returns.
// SAFETY: the attribute publishes an unmangled, brook_rust_-prefixed name (objects audit). The
// function is unsafe only for the `# Safety` contract above, which its one caller, the facade
// named below, upholds: it lends the caller's own buffers with the lengths the C++ used.
// FACADE: src/kernel/src/rust_facade/HwInventoryFormat.h#HwTextDec
#[unsafe(no_mangle)]
#[allow(unsafe_code)]
pub unsafe extern "C" fn brook_rust_diagnostics_hw_inventory_text_decimal(
    mut output: ForeignBytesMut,
    state: HwTextStateIn,
    value: u64,
    as_size: u8,
) -> HwTextOutcome {
    // SAFETY: output_bytes is sound here because:
    // - `output` is valid for writes of its length in one allocation and exclusively ours for the
    //   call: this function's # Safety contract, upheld by the facade below;
    // - it yields MaybeUninit bytes, so the buffer need not be initialized;
    // - null with a length, a length above isize::MAX and address wrap are checked by output_bytes,
    //   not assumed;
    // - the slice borrows `output`, a by-value parameter, so it cannot outlive this call.
    // FACADE: src/kernel/src/rust_facade/HwInventoryFormat.h#HwTextDec
    let Ok(bytes) = (unsafe { ForeignBoundary::output_bytes(&mut output) }) else {
        return refused(state);
    };
    append_to(bytes, state, |text| {
        if as_size != 0 {
            text.size(value);
        } else {
            text.dec(value);
        }
    })
}

/// Appends the DMAR summary of `table` (`HwFormatDmar`); a null table is the C++ `dmar absent` line.
///
/// # Safety
/// `output` satisfies the `ForeignBytesMut` contract of `ForeignBoundary::output_bytes` for this
/// call: if its pointer is non-null, it points into one live allocation valid for writes of
/// `output.length` bytes (they need not be initialized), and nothing else reads or writes them
/// until this function returns. `table` satisfies the `ForeignBytes` contract: if non-null, it is
/// readable for its length of initialized bytes in one allocation, not written until this function
/// returns, and it does not overlap `output` (checked here as well).
// SAFETY: the attribute publishes an unmangled, brook_rust_-prefixed name (objects audit). The
// function is unsafe only for the `# Safety` contract above, which its one caller, the facade
// named below, upholds: it lends the caller's own buffers with the lengths the C++ used.
// FACADE: src/kernel/src/rust_facade/HwInventoryFormat.h#HwFormatDmar
#[unsafe(no_mangle)]
#[allow(unsafe_code)]
pub unsafe extern "C" fn brook_rust_diagnostics_hw_inventory_format_dmar(
    mut output: ForeignBytesMut,
    state: HwTextStateIn,
    table: ForeignBytes,
) -> HwTextOutcome {
    let absent = table.is_absent();
    // Overlap is refused before any conversion: a shared and an exclusive borrow of one byte
    // would be undefined behaviour the moment both exist.
    if ForeignBoundary::disjoint(&table, &output).is_err() {
        return refused(state);
    }
    // SAFETY: the conversions are sound here because:
    // - `output` is valid for writes of its length in one allocation and exclusively ours for the
    //   call, and `table` is readable initialized bytes nobody writes: this function's # Safety
    //   contract, upheld by the facade below;
    // - output_bytes yields MaybeUninit bytes, so the buffer need not be initialized;
    // - the input does not overlap the output: checked by disjoint just above;
    // - null with a length, lengths above isize::MAX and address wrap are checked by the
    //   conversions, not assumed;
    // - every slice borrows a by-value parameter, so none outlives this call.
    // FACADE: src/kernel/src/rust_facade/HwInventoryFormat.h#HwFormatDmar
    let (Ok(bytes), Ok(table_bytes)) = (unsafe {
        (
            ForeignBoundary::output_bytes(&mut output),
            ForeignBoundary::readable_bytes(&table),
        )
    }) else {
        return refused(state);
    };
    append_to(bytes, state, |text| {
        format_dmar(text, (!absent).then_some(table_bytes));
    })
}

/// One step of the PCI function formatter's replay: `action` is `PciFormatNeedRegister` (read the
/// register at `offset`, append its value to the transcript, call again) or `PciFormatFinished`
/// (keep `text` when it succeeded). A NeedRegister step's `text` is always refused.
#[repr(C)]
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct HwPciFormatStep {
    pub text: HwTextOutcome,
    pub action: u32,
    pub offset: PciConfigOffset,
}

// Value-state steps stay within the reviewed stack-size limit.
const MaximumStepBytes: usize = 256;
const _: () = assert!(size_of::<HwPciFormatStep>() <= MaximumStepBytes);

/// The formatter needs the register at `offset` next.
pub const PciFormatNeedRegister: u32 = 0;
/// The formatter finished.
pub const PciFormatFinished: u32 = 1;

/// A refused step: the state it was given, `Finished` with `succeeded` false.
fn refused_pci_step(state: HwTextStateIn) -> HwPciFormatStep {
    HwPciFormatStep {
        text: refused(state),
        action: PciFormatFinished,
        offset: PciConfigOffset::new(0),
    }
}

/// Runs one step of the PCI function formatter (`HwFormatPciFunction`, hw_inventory_format.h): the text
/// is formatted from the state the C++ object had when the call began, every read the formatter makes is
/// answered from `transcript` (the values read so far, little-endian dwords, in call order), and the step
/// is either the next register it needs or its finish. A transcript that is not whole dwords, a state
/// outside the buffer and an overlap are refused.
///
/// # Safety
/// `output` satisfies the `ForeignBytesMut` contract of `ForeignBoundary::output_bytes` for this
/// call: if its pointer is non-null, it points into one live allocation valid for writes of
/// `output.length` bytes (they need not be initialized), and nothing else reads or writes them
/// until this function returns. `transcript` satisfies the `ForeignBytes` contract: if non-null, it is
/// readable for its length of initialized bytes in one allocation, not written until this function
/// returns, and it does not overlap `output` (checked here as well).
// SAFETY: the attribute publishes an unmangled, brook_rust_-prefixed name (objects audit). The
// function is unsafe only for the `# Safety` contract above, which its one caller, the facade
// named below, upholds: it lends the caller's own buffers with the lengths the C++ used.
// FACADE: src/kernel/src/rust_facade/HwInventoryFormat.h#HwFormatPciFunction
#[unsafe(no_mangle)]
#[allow(unsafe_code)]
pub unsafe extern "C" fn brook_rust_diagnostics_hw_inventory_format_pci_function(
    mut output: ForeignBytesMut,
    state: HwTextStateIn,
    bus: u8,
    device: u8,
    function: u8,
    extended: u8,
    transcript: ForeignBytes,
) -> HwPciFormatStep {
    // Overlap is refused before any conversion: a shared and an exclusive borrow of one byte
    // would be undefined behaviour the moment both exist.
    if ForeignBoundary::disjoint(&transcript, &output).is_err() {
        return refused_pci_step(state);
    }
    // SAFETY: the conversions are sound here because:
    // - `output` is valid for writes of its length in one allocation and exclusively ours for the
    //   call, and `transcript` is readable initialized bytes nobody writes: this function's # Safety
    //   contract, upheld by the facade below;
    // - output_bytes yields MaybeUninit bytes, so the buffer need not be initialized;
    // - the input does not overlap the output: checked by disjoint just above;
    // - null with a length, lengths above isize::MAX and address wrap are checked by the
    //   conversions, not assumed;
    // - every slice borrows a by-value parameter, so none outlives this call.
    // FACADE: src/kernel/src/rust_facade/HwInventoryFormat.h#HwFormatPciFunction
    let (Ok(bytes), Ok(values)) = (unsafe {
        (
            ForeignBoundary::output_bytes(&mut output),
            ForeignBoundary::readable_bytes(&transcript),
        )
    }) else {
        return refused_pci_step(state);
    };
    let incoming = HwTextState {
        length: state.length,
        overflow: state.overflow != 0,
    };
    let address = PciFunctionAddress {
        bus,
        device,
        function,
    };
    match replay_pci_function(bytes, incoming, address, extended != 0, values) {
        Ok(PciFormatStep::Finished(after)) => HwPciFormatStep {
            text: HwTextOutcome {
                length: after.length,
                overflow: after.overflow,
                succeeded: true,
            },
            action: PciFormatFinished,
            offset: PciConfigOffset::new(0),
        },
        Ok(PciFormatStep::NeedRegister(offset)) => HwPciFormatStep {
            text: refused(state),
            action: PciFormatNeedRegister,
            offset,
        },
        Err(_) => refused_pci_step(state),
    }
}

/// Parses the allocation entries of an MCFG `table` into `output`, an array of C++ `HwMcfgEntry` (16 bytes each: base at 0, segment at 8, start bus at 10, end bus at 11); returns how many were written. A length that is not whole entries is refused and nothing is written.
///
/// # Safety
/// `output` satisfies the `ForeignBytesMut` contract of `ForeignBoundary::output_bytes` for this
/// call: if its pointer is non-null, it points into one live allocation valid for writes of
/// `output.length` bytes (they need not be initialized), and nothing else reads or writes them
/// until this function returns. `table` satisfies the `ForeignBytes` contract: if non-null, it is
/// readable for its length of initialized bytes in one allocation, not written until this function
/// returns, and it does not overlap `output` (checked here as well).
// SAFETY: the attribute publishes an unmangled, brook_rust_-prefixed name (objects audit). The
// function is unsafe only for the `# Safety` contract above, which its one caller, the facade
// named below, upholds: it lends the caller's own buffers with the lengths the C++ used.
// FACADE: src/kernel/src/rust_facade/HwInventoryFormat.h#HwParseMcfg
#[unsafe(no_mangle)]
#[allow(unsafe_code)]
pub unsafe extern "C" fn brook_rust_diagnostics_hw_inventory_parse_mcfg(
    mut output: ForeignBytesMut,
    table: ForeignBytes,
) -> HwMcfgOutcome {
    let absent = table.is_absent();
    // Overlap is refused before any conversion: a shared and an exclusive borrow of one byte
    // would be undefined behaviour the moment both exist.
    if ForeignBoundary::disjoint(&table, &output).is_err() {
        return refused_mcfg();
    }
    // SAFETY: the conversions are sound here because:
    // - `output` is valid for writes of its length in one allocation and exclusively ours for the
    //   call, and `table` is readable initialized bytes nobody writes: this function's # Safety
    //   contract, upheld by the facade below;
    // - output_bytes yields MaybeUninit bytes, so the buffer need not be initialized;
    // - the input does not overlap the output: checked by disjoint just above;
    // - null with a length, lengths above isize::MAX and address wrap are checked by the
    //   conversions, not assumed;
    // - every slice borrows a by-value parameter, so none outlives this call.
    // FACADE: src/kernel/src/rust_facade/HwInventoryFormat.h#HwParseMcfg
    let (Ok(bytes), Ok(table_bytes)) = (unsafe {
        (
            ForeignBoundary::output_bytes(&mut output),
            ForeignBoundary::readable_bytes(&table),
        )
    }) else {
        return refused_mcfg();
    };
    let Ok(entries) = McfgOutput::new(bytes) else {
        return refused_mcfg();
    };
    let plan = parse_mcfg((!absent).then_some(table_bytes), entries.capacity());
    HwMcfgOutcome {
        count: entries.write(plan),
        succeeded: true,
    }
}

/// Little-endian value of all of `bytes` (`HwLe`; the C++ took a count of at most 8).
///
/// # Safety
/// `bytes` satisfies the `ForeignBytes` contract for this call: if its pointer is non-null, it
/// points into one live allocation readable for `bytes.length` initialized bytes, and nothing
/// writes those bytes until this function returns.
// SAFETY: the attribute publishes an unmangled, brook_rust_-prefixed name (objects audit). The
// function is unsafe only for the `# Safety` contract above, which its one caller, the facade
// named below, upholds: it lends the caller's own buffers with the lengths the C++ used.
// FACADE: src/kernel/src/rust_facade/HwInventoryFormat.h#HwLe
#[unsafe(no_mangle)]
#[allow(unsafe_code)]
pub unsafe extern "C" fn brook_rust_diagnostics_hw_inventory_le(bytes: ForeignBytes) -> u64 {
    // SAFETY: readable_bytes is sound here because:
    // - validity for bytes.length initialized bytes in one allocation, and no writes during the
    //   call: this function's # Safety contract, upheld by the facade below;
    // - null with a non-zero length, a length above isize::MAX and address wrap are checked by
    //   readable_bytes, not assumed;
    // - the slice borrows `bytes`, a by-value parameter, so it cannot outlive this call.
    // FACADE: src/kernel/src/rust_facade/HwInventoryFormat.h#HwLe
    unsafe { ForeignBoundary::readable_bytes(&bytes) }.map_or(0, hw_le)
}

/// The name of a PCI class and subclass (`HwPciClassName`).
// SAFETY: the attribute publishes an unmangled, brook_rust_-prefixed name (objects audit); the
// function takes plain integers and returns the name by value, so there is no caller contract.
#[unsafe(no_mangle)]
#[allow(unsafe_code)]
pub extern "C" fn brook_rust_diagnostics_hw_inventory_pci_class_name(
    class: u8,
    subclass: u8,
) -> HwName {
    HwName {
        bytes: pci_class_name(class, subclass).bytes,
    }
}

/// The name of a PCI Express capability type (`HwPcieTypeName`).
// SAFETY: the attribute publishes an unmangled, brook_rust_-prefixed name (objects audit); the
// function takes plain integers and returns the name by value, so there is no caller contract.
#[unsafe(no_mangle)]
#[allow(unsafe_code)]
pub extern "C" fn brook_rust_diagnostics_hw_inventory_pcie_type_name(type_field: u32) -> HwName {
    HwName {
        bytes: pcie_type_name(type_field).bytes,
    }
}

/// The name of an extended capability id (`HwExtCapName`).
// SAFETY: the attribute publishes an unmangled, brook_rust_-prefixed name (objects audit); the
// function takes plain integers and returns the name by value, so there is no caller contract.
#[unsafe(no_mangle)]
#[allow(unsafe_code)]
pub extern "C" fn brook_rust_diagnostics_hw_inventory_ext_cap_name(id: u32) -> HwName {
    HwName {
        bytes: ext_cap_name(id).bytes,
    }
}

/// The name of a capability id (`HwCapName`).
// SAFETY: the attribute publishes an unmangled, brook_rust_-prefixed name (objects audit); the
// function takes plain integers and returns the name by value, so there is no caller contract.
#[unsafe(no_mangle)]
#[allow(unsafe_code)]
pub extern "C" fn brook_rust_diagnostics_hw_inventory_cap_name(id: u32) -> HwName {
    HwName {
        bytes: cap_name(id).bytes,
    }
}

/// The name of a boot memory map region type (`HwMemoryTypeName`).
// SAFETY: the attribute publishes an unmangled, brook_rust_-prefixed name (objects audit); the
// function takes plain integers and returns the name by value, so there is no caller contract.
#[unsafe(no_mangle)]
#[allow(unsafe_code)]
pub extern "C" fn brook_rust_diagnostics_hw_inventory_memory_type_name(type_number: u32) -> HwName {
    HwName {
        bytes: memory_type_name(type_number).bytes,
    }
}
