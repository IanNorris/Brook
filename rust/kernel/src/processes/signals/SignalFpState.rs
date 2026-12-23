//! Normalize initialized snapshots of legacy and extended floating-point images.
//! Image storage, user-memory reads and context commit belong to the caller.
//! Concept: docs/os-concepts/signal-fp-state.md.
#![forbid(unsafe_code)]

use brook_shared::units::{ByteCount::ByteCount, VirtualAddress::VirtualAddress};
use brook_shared::utilities::byte_order::ByteOrder::{
    read_u32_le, read_u64_le, write_u16_le, write_u32_le, write_u64_le,
};
use core::mem::MaybeUninit;

pub const SignalFpImageBytes: usize = 1088;
pub const SignalFpImageAlignment: usize = 64;

const X87: u64 = 1;
const Sse: u64 = 2;
const Avx: u64 = 4;
const LegacyFeatures: u64 = X87 | Sse;
const ExtendedFeatures: u64 = LegacyFeatures | Avx;

const LegacyBytes: usize = 512;
const XsaveHeaderEnd: usize = 576;
const AvxStateEnd: usize = 832;
const TrailerBytes: usize = size_of::<u32>();
const SwReservedMagic1Value: u32 = 0x4650_5853;
const TrailerMagicValue: u32 = 0x4650_5845;

const X87Control: usize = 0;
const X87InitialControl: u16 = 0x037f;
const X87StatusAndTagEnd: usize = 5;
const X87Opcode: usize = 6;
const X87PointersEnd: usize = 24;
const Mxcsr: usize = 24;
const MxcsrInitialValue: u32 = 0x1f80;
const MxcsrMask: usize = 28;
const X87Registers: usize = 32;
const X87RegisterCount: usize = 8;
const X87RegisterStride: usize = 16;
const X87RegisterBytes: usize = 10;
const XmmRegisters: usize = 160;
const XmmRegistersEnd: usize = 416;
const SwReservedMagic1: usize = 464;
const SwReservedExtendedSize: usize = 468;
const SwReservedFeatures: usize = 472;
const SwReservedXstateSize: usize = 480;
const XstateBv: usize = 512;
const XcompBv: usize = 520;
const XsaveReservedStart: usize = 528;
const YmmUpperHalves: usize = 576;

pub type Snapshot = [u8; SignalFpImageBytes];
pub type ImageOutput = [MaybeUninit<u8>; SignalFpImageBytes];

fn supported_features(features: u64) -> bool {
    features == LegacyFeatures || features == ExtendedFeatures
}

pub fn state_size(features: u64) -> usize {
    if features & Avx != 0 {
        AvxStateEnd
    } else {
        XsaveHeaderEnd
    }
}

/// Preserve the original unsigned address arithmetic, including wrap.
pub fn user_address(frame: VirtualAddress, bytes: ByteCount) -> VirtualAddress {
    let mask = SignalFpImageAlignment as u64 - 1;
    VirtualAddress::new(frame.get().wrapping_add(bytes.get()).wrapping_add(mask) & !mask)
}

// Every range in the writer comes from a fixed format offset or an already validated state size.
// Output-only storage may be uninitialized; never read it.
fn write_bytes(output: &mut ImageOutput, offset: usize, bytes: &[u8]) {
    for (slot, &byte) in output[offset..offset + bytes.len()].iter_mut().zip(bytes) {
        slot.write(byte);
    }
}

fn put_u16(output: &mut ImageOutput, offset: usize, value: u16) {
    let mut bytes = [0; size_of::<u16>()];
    let _ = write_u16_le(&mut bytes, 0, value);
    write_bytes(output, offset, &bytes);
}
fn put_u32(output: &mut ImageOutput, offset: usize, value: u32) {
    let mut bytes = [0; size_of::<u32>()];
    let _ = write_u32_le(&mut bytes, 0, value);
    write_bytes(output, offset, &bytes);
}
fn put_u64(output: &mut ImageOutput, offset: usize, value: u64) {
    let mut bytes = [0; size_of::<u64>()];
    let _ = write_u64_le(&mut bytes, 0, value);
    write_bytes(output, offset, &bytes);
}

pub fn reset(output: &mut ImageOutput) {
    output.fill(MaybeUninit::new(0));
    put_u16(output, X87Control, X87InitialControl);
    put_u32(output, Mxcsr, MxcsrInitialValue);
}

/// Copy the architecturally defined legacy fields only. Padding remains untouched.
/// Both export and import clear the complete destination first.
fn copy_legacy(output: &mut ImageOutput, input: &Snapshot, present: u64, mxcsr_mask: u32) {
    put_u16(output, X87Control, X87InitialControl);
    if present & X87 != 0 {
        write_bytes(output, X87Control, &input[X87Control..X87StatusAndTagEnd]);
        write_bytes(output, X87Opcode, &input[X87Opcode..X87PointersEnd]);
        for register in 0..X87RegisterCount {
            let offset = X87Registers + register * X87RegisterStride;
            write_bytes(output, offset, &input[offset..offset + X87RegisterBytes]);
        }
    }
    // MXCSR is independent of whether the SSE component is in its initial state.
    write_bytes(output, Mxcsr, &input[Mxcsr..MxcsrMask]);
    put_u32(output, MxcsrMask, mxcsr_mask);
    if present & Sse != 0 {
        write_bytes(output, XmmRegisters, &input[XmmRegisters..XmmRegistersEnd]);
    }
}

pub fn export_image(
    output: &mut ImageOutput,
    input: &Snapshot,
    features: u64,
    mxcsr_mask: u32,
) -> Option<()> {
    if !supported_features(features) {
        return None;
    }
    let present = read_u64_le(input, XstateBv)? & features;
    if read_u32_le(input, Mxcsr)? & !mxcsr_mask != 0 {
        return None;
    }

    output.fill(MaybeUninit::new(0));
    copy_legacy(output, input, present, mxcsr_mask);
    if present & Avx != 0 {
        write_bytes(output, YmmUpperHalves, &input[YmmUpperHalves..AvxStateEnd]);
    }
    put_u64(output, XstateBv, present | LegacyFeatures);
    let size = state_size(features);
    put_u32(output, SwReservedMagic1, SwReservedMagic1Value);
    put_u32(output, SwReservedExtendedSize, (size + TrailerBytes) as u32);
    put_u64(output, SwReservedFeatures, features);
    put_u32(output, SwReservedXstateSize, size as u32);
    put_u32(output, size, TrailerMagicValue);
    Some(())
}

#[repr(C)]
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub struct SignalFpMetadata {
    pub state_size: u32,
    pub extended: bool,
}

pub fn extended_metadata(input: &Snapshot, features: u64) -> Option<SignalFpMetadata> {
    let size = read_u32_le(input, SwReservedXstateSize)?;
    let extended = read_u32_le(input, SwReservedMagic1)? == SwReservedMagic1Value
        && size as usize >= XsaveHeaderEnd
        && size as usize <= state_size(features)
        && read_u32_le(input, SwReservedExtendedSize)? >= size + TrailerBytes as u32;
    Some(SignalFpMetadata {
        state_size: size,
        extended,
    })
}

/// Validate the entire initialized snapshot before changing the destination.
pub fn import_image(
    output: &mut ImageOutput,
    input: &Snapshot,
    bytes: usize,
    features: u64,
    mxcsr_mask: u32,
) -> Option<()> {
    if !supported_features(features) || bytes < LegacyBytes {
        return None;
    }
    if read_u32_le(input, Mxcsr)? & !mxcsr_mask != 0 {
        return None;
    }
    let mut present = LegacyFeatures;
    let metadata = extended_metadata(input, features)?;
    let mut extended = metadata.extended;
    let size = metadata.state_size as usize;
    if extended {
        if bytes < size + TrailerBytes {
            return None;
        }
        if read_u32_le(input, size)? != TrailerMagicValue {
            extended = false;
        }
    }
    if extended {
        let advertised = read_u64_le(input, SwReservedFeatures)?;
        present = read_u64_le(input, XstateBv)?;
        if advertised & !features != 0
            || present & !advertised != 0
            || (present & Avx != 0 && size < AvxStateEnd)
            || read_u64_le(input, XcompBv)? != 0
        {
            return None;
        }
        if input[XsaveReservedStart..XsaveHeaderEnd]
            .iter()
            .any(|&byte| byte != 0)
        {
            return None;
        }
    }

    output.fill(MaybeUninit::new(0));
    copy_legacy(output, input, present, mxcsr_mask);
    if extended && present & Avx != 0 {
        write_bytes(output, YmmUpperHalves, &input[YmmUpperHalves..AvxStateEnd]);
    }
    put_u64(output, XstateBv, present);
    Some(())
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn reset_writes_initial_control_words_over_uninitialized_output() {
        // Safe Rust cannot read the uninitialized bytes back; parity_signal_fp_state compares
        // all 1088 bytes with the C++ SignalFpReset.
        let mut output = [MaybeUninit::uninit(); SignalFpImageBytes];
        reset(&mut output);
    }

    #[test]
    fn size_and_address_match_unsigned_format_arithmetic() {
        assert_eq!(state_size(LegacyFeatures), XsaveHeaderEnd);
        assert_eq!(state_size(ExtendedFeatures), AvxStateEnd);
        assert_eq!(
            user_address(VirtualAddress::new(1), ByteCount::new(440)).get(),
            448
        );
        assert_eq!(
            user_address(VirtualAddress::new(u64::MAX), ByteCount::new(1)).get(),
            0
        );
    }

    #[test]
    fn metadata_classifies_initialized_snapshots() {
        let mut input = [0; SignalFpImageBytes];
        assert_eq!(
            extended_metadata(&input, ExtendedFeatures),
            Some(SignalFpMetadata::default())
        );
        write_u32_le(&mut input, SwReservedMagic1, SwReservedMagic1Value);
        write_u32_le(&mut input, SwReservedXstateSize, AvxStateEnd as u32);
        write_u32_le(
            &mut input,
            SwReservedExtendedSize,
            (AvxStateEnd + TrailerBytes) as u32,
        );
        assert_eq!(
            extended_metadata(&input, ExtendedFeatures),
            Some(SignalFpMetadata {
                state_size: AvxStateEnd as u32,
                extended: true
            })
        );
        assert_eq!(
            extended_metadata(&input, LegacyFeatures),
            Some(SignalFpMetadata {
                state_size: AvxStateEnd as u32,
                extended: false
            })
        );
    }

    #[test]
    fn accepts_ordinary_legacy_and_refuses_invalid_format_parameters() {
        let mut input = [0; SignalFpImageBytes];
        let mut output = [MaybeUninit::uninit(); SignalFpImageBytes];
        assert_eq!(
            import_image(&mut output, &input, LegacyBytes, LegacyFeatures, 0xffff),
            Some(())
        );
        assert_eq!(
            import_image(&mut output, &input, LegacyBytes - 1, LegacyFeatures, 0xffff),
            None
        );
        assert_eq!(export_image(&mut output, &input, 0, 0xffff), None);
        write_u32_le(&mut input, Mxcsr, 0x10000);
        assert_eq!(
            import_image(&mut output, &input, LegacyBytes, LegacyFeatures, 0xffff),
            None
        );
        assert_eq!(
            export_image(&mut output, &input, LegacyFeatures, 0xffff),
            None
        );
    }
}
