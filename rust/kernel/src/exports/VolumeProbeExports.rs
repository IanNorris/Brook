//! Pointer-free volume identities and reason codes. Only initialized buffer loans are borrowed;
//! the large seal range array uses the established output-only loan.
#![deny(unsafe_code)]

use crate::runtime::ForeignBoundary::{ForeignBoundary, ForeignBytes, ForeignBytesMut};
use crate::storage::volume_identification::VolumeNames::{
    VolumeFatNameBytes, VolumeSuffixOutcome, VolumeTextOutcome, fat_root_has,
    fat_root_is_brook_boot, fat_root_is_multiboot, fat_root_label, gpt_has_microsoft_type,
    label_is_multiboot, media_name, unique_suffix,
};
use crate::storage::volume_identification::VolumePolicy::{
    VolumeExtent, VolumeMaximumSealRanges, VolumeWriteDecision, WriteInput, allowlisted,
    decide_write, opted_out, plan_disk_seal,
};
use crate::storage::volume_identification::VolumeProbe::{VolumeFs, VolumeIdentity, probe};
use brook_shared::units::ByteCount::ByteCount;
use brook_shared::utilities::byte_order::ByteOrder::{read_u64_le, write_u64_le};

// SAFETY: only the unique unmangled attribute is unsafe; plain value in and enum code out.
#[unsafe(no_mangle)]
#[allow(unsafe_code)]
pub extern "C" fn brook_rust_storage_volume_fs_name(code: u8) -> VolumeFs {
    VolumeFs::from_code(code)
}

// SAFETY: only the unique unmangled attribute is unsafe; plain scalar values only.
#[unsafe(no_mangle)]
#[allow(unsafe_code)]
pub extern "C" fn brook_rust_storage_volume_fs_is_fat(code: u8) -> bool {
    VolumeFs::from_code(code).is_fat()
}

/// # Safety
/// Non-null head points to one initialized live allocation readable for its stated length,
/// with no writes until the call returns.
// SAFETY: the unique symbol is exported under this loan contract.
// FACADE: src/kernel/src/rust_facade/VolumeProbe.h#VolumeProbe
#[unsafe(no_mangle)]
#[allow(unsafe_code)]
pub unsafe extern "C" fn brook_rust_storage_volume_probe(head: ForeignBytes) -> VolumeIdentity {
    // SAFETY: the facade lends the initialized head for this call; range checked by the central
    // helper and the slice cannot outlive the local loan.
    // FACADE: src/kernel/src/rust_facade/VolumeProbe.h#VolumeProbe
    let Ok(head) = (unsafe { ForeignBoundary::readable_bytes(&head) }) else {
        return VolumeIdentity::default();
    };
    probe(head)
}

#[repr(C)]
pub struct VolumeFatShortName {
    pub bytes: [u8; VolumeFatNameBytes],
}

/// # Safety
/// Non-null directory is readable initialized storage of the loan's length, not written during
/// the call, from a single live allocation.
// SAFETY: the unique symbol is published; the facade lends that directory and a value short name.
// FACADE: src/kernel/src/rust_facade/VolumeProbe.h#VolumeFatRootHas
#[unsafe(no_mangle)]
#[allow(unsafe_code)]
pub unsafe extern "C" fn brook_rust_storage_volume_fat_root_has(
    directory: ForeignBytes,
    name: VolumeFatShortName,
) -> bool {
    // SAFETY: the facade's initialized/read-only loan contract holds, with range checks by the
    // central helper; the reference is limited to the call.
    // FACADE: src/kernel/src/rust_facade/VolumeProbe.h#VolumeFatRootHas
    let Ok(directory) = (unsafe { ForeignBoundary::readable_bytes(&directory) }) else {
        return false;
    };
    fat_root_has(directory, &name.bytes)
}

#[repr(C)]
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub struct VolumeRootMarkers {
    pub brook_boot: bool,
    pub multiboot: bool,
}

/// # Safety
/// Non-null directory is initialized readable storage for its stated length of one live
/// allocation, with no writes until return.
// SAFETY: the unique name is exported; both facade calls lend the complete initialized directory.
// FACADE: src/kernel/src/rust_facade/VolumeProbe.h#VolumeFatRootIsBrookBoot
// FACADE: src/kernel/src/rust_facade/VolumeProbe.h#VolumeFatRootIsMultiboot
#[unsafe(no_mangle)]
#[allow(unsafe_code)]
pub unsafe extern "C" fn brook_rust_storage_volume_root_markers(
    directory: ForeignBytes,
) -> VolumeRootMarkers {
    // SAFETY: the initialized/read-only contract comes from both facades, the central helper
    // checks range validity and the reference cannot outlive the call.
    // FACADE: src/kernel/src/rust_facade/VolumeProbe.h#VolumeFatRootIsBrookBoot
    // FACADE: src/kernel/src/rust_facade/VolumeProbe.h#VolumeFatRootIsMultiboot
    let Ok(directory) = (unsafe { ForeignBoundary::readable_bytes(&directory) }) else {
        return VolumeRootMarkers::default();
    };
    VolumeRootMarkers {
        brook_boot: fat_root_is_brook_boot(directory),
        multiboot: fat_root_is_multiboot(directory),
    }
}

/// # Safety
/// Non-null directory is a single live initialized allocation readable for the loan length,
/// with no writes throughout this call.
// SAFETY: unique export; the facade lends only the directory and a value capacity.
// FACADE: src/kernel/src/rust_facade/VolumeProbe.h#VolumeFatRootLabel
#[unsafe(no_mangle)]
#[allow(unsafe_code)]
pub unsafe extern "C" fn brook_rust_storage_volume_fat_root_label(
    directory: ForeignBytes,
    capacity: u32,
) -> VolumeTextOutcome {
    // SAFETY: the facade provides initialized bytes for the call, the central helper checks the
    // loan range and the reference is tied to this call.
    // FACADE: src/kernel/src/rust_facade/VolumeProbe.h#VolumeFatRootLabel
    let Ok(directory) = (unsafe { ForeignBoundary::readable_bytes(&directory) }) else {
        return VolumeTextOutcome::default();
    };
    fat_root_label(directory, capacity as usize)
}

/// # Safety
/// Non-null label is readable initialized storage in a live allocation for the given length,
/// with no writes until return.
// SAFETY: unique name; the facade measures the NUL-terminated source before lending it.
// FACADE: src/kernel/src/rust_facade/VolumeProbe.h#VolumeLabelIsMultiboot
#[unsafe(no_mangle)]
#[allow(unsafe_code)]
pub unsafe extern "C" fn brook_rust_storage_volume_label_is_multiboot(label: ForeignBytes) -> bool {
    // SAFETY: the bounded measured text is initialized and read-only, the central helper checks
    // its range and the reference is limited to the call.
    // FACADE: src/kernel/src/rust_facade/VolumeProbe.h#VolumeLabelIsMultiboot
    let Ok(label) = (unsafe { ForeignBoundary::readable_bytes(&label) }) else {
        return false;
    };
    label_is_multiboot(label)
}

/// # Safety
/// Non-null header and entries are readable initialized bytes in their respective live allocations
/// for the stated lengths, with no writes during the call.
// SAFETY: unique export; the facade lends two initialized buffers within this contract.
// FACADE: src/kernel/src/rust_facade/VolumeProbe.h#VolumeGptHasMicrosoftType
#[unsafe(no_mangle)]
#[allow(unsafe_code)]
pub unsafe extern "C" fn brook_rust_storage_volume_gpt_has_microsoft_type(
    header: ForeignBytes,
    entries: ForeignBytes,
) -> bool {
    // SAFETY: facade supplies initialized readable loans with no concurrent writer; checked
    // ranges and call-local reference lifetimes are supplied by the central helper.
    // FACADE: src/kernel/src/rust_facade/VolumeProbe.h#VolumeGptHasMicrosoftType
    let (Ok(header), Ok(entries)) = (unsafe {
        (
            ForeignBoundary::readable_bytes(&header),
            ForeignBoundary::readable_bytes(&entries),
        )
    }) else {
        return false;
    };
    gpt_has_microsoft_type(header, entries)
}

/// # Safety
/// Non-null label and fallback are readable for their stated initialized lengths in live
/// allocations, with no writes until return.
// SAFETY: unique export; the facade measures the relevant source bytes and owns the final output.
// FACADE: src/kernel/src/rust_facade/VolumeProbe.h#VolumeMediaName
#[unsafe(no_mangle)]
#[allow(unsafe_code)]
pub unsafe extern "C" fn brook_rust_storage_volume_media_name(
    label: ForeignBytes,
    fallback: ForeignBytes,
    capacity: u32,
) -> VolumeTextOutcome {
    // SAFETY: the strings are measured by the facade, initialized and not modified during the
    // call; the central helper checks their ranges and binds references to the loans.
    // FACADE: src/kernel/src/rust_facade/VolumeProbe.h#VolumeMediaName
    let (Ok(label), Ok(fallback)) = (unsafe {
        (
            ForeignBoundary::readable_bytes(&label),
            ForeignBoundary::readable_bytes(&fallback),
        )
    }) else {
        return VolumeTextOutcome::default();
    };
    media_name(label, fallback, capacity as usize)
}

// SAFETY: only the unique unmangled attribute is unsafe; plain inputs and result.
#[unsafe(no_mangle)]
#[allow(unsafe_code)]
pub extern "C" fn brook_rust_storage_volume_unique_suffix(
    base: u32,
    capacity: u32,
    number: u32,
) -> VolumeSuffixOutcome {
    unique_suffix(base, capacity, number)
}

#[repr(C)]
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub struct VolumeListOutcome {
    pub allowlisted: bool,
    pub opted_out: bool,
}

/// # Safety
/// Non-null list and UUID are one live readable initialized allocation each for their indicated
/// lengths, with no concurrent writes.
// SAFETY: unique export; facades lend initialized list bytes and measured UUID text.
// FACADE: src/kernel/src/rust_facade/VolumeProbe.h#VolumeAllowlisted
// FACADE: src/kernel/src/rust_facade/VolumeProbe.h#VolumeOptedOut
#[unsafe(no_mangle)]
#[allow(unsafe_code)]
pub unsafe extern "C" fn brook_rust_storage_volume_list_policy(
    list: ForeignBytes,
    uuid: ForeignBytes,
) -> VolumeListOutcome {
    // SAFETY: the facade loans initialized read-only ranges and the central helper checks them
    // and ties the reference lifetimes to the call.
    // FACADE: src/kernel/src/rust_facade/VolumeProbe.h#VolumeAllowlisted
    // FACADE: src/kernel/src/rust_facade/VolumeProbe.h#VolumeOptedOut
    let (Ok(list), Ok(uuid)) = (unsafe {
        (
            ForeignBoundary::readable_bytes(&list),
            ForeignBoundary::readable_bytes(&uuid),
        )
    }) else {
        return VolumeListOutcome::default();
    };
    VolumeListOutcome {
        allowlisted: allowlisted(list, uuid),
        opted_out: opted_out(list, uuid),
    }
}

#[repr(C)]
pub struct VolumeWriteFlags {
    pub fs: u8,
    pub unsupported: u8,
    pub write_blocked: u8,
    pub allowlisted: u8,
    pub opted_out: u8,
    pub windows_disk: u8,
    pub multiboot_disk: u8,
}
// SAFETY: only the unique unmangled attribute is unsafe; integer flags and a value result.
#[unsafe(no_mangle)]
#[allow(unsafe_code)]
pub extern "C" fn brook_rust_storage_volume_decide_write(
    flags: VolumeWriteFlags,
) -> VolumeWriteDecision {
    decide_write(WriteInput {
        fs: VolumeFs::from_code(flags.fs),
        unsupported: flags.unsupported != 0,
        write_blocked: flags.write_blocked != 0,
        allowlisted: flags.allowlisted != 0,
        opted_out: flags.opted_out != 0,
        windows_disk: flags.windows_disk != 0,
        multiboot_disk: flags.multiboot_disk != 0,
    })
}

const ExtentBytes: usize = 2 * size_of::<u64>();
const ExtentLengthOffset: usize = size_of::<u64>();
pub const VolumeSealOutputBytes: usize = 256;
const _: () = assert!(VolumeSealOutputBytes == VolumeMaximumSealRanges * ExtentBytes);
#[repr(C)]
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub struct VolumeSealOutcome {
    pub count: u32,
    pub valid: bool,
}

/// # Safety
/// Non-null writable describes one live allocation of initialized extent-record bytes with no
/// concurrent writes. Non-null ranges is one live allocation valid for its stated length of
/// exclusive writes; bytes may be uninitialized.
// SAFETY: unique export; the facade lends records from its own initialized array and exclusive
// output array. No pointers are retained.
// FACADE: src/kernel/src/rust_facade/VolumeProbe.h#VolumePlanDiskSeal
#[unsafe(no_mangle)]
#[allow(unsafe_code)]
pub unsafe extern "C" fn brook_rust_storage_volume_plan_disk_seal(
    disk: ByteCount,
    writable: ForeignBytes,
    mut ranges: ForeignBytesMut,
) -> VolumeSealOutcome {
    if !writable.length().is_multiple_of(ExtentBytes)
        || ranges.length() != VolumeSealOutputBytes
        || ForeignBoundary::disjoint(&writable, &ranges).is_err()
    {
        return VolumeSealOutcome::default();
    }
    // SAFETY: facade lends initialized readable extents and exclusive output records, disjoint
    // before borrowing. Central helpers check both ranges and accept uninitialized output.
    // FACADE: src/kernel/src/rust_facade/VolumeProbe.h#VolumePlanDiskSeal
    let (Ok(writable), Ok(ranges)) = (unsafe {
        (
            ForeignBoundary::readable_bytes(&writable),
            ForeignBoundary::output_bytes(&mut ranges),
        )
    }) else {
        return VolumeSealOutcome::default();
    };
    let extents = writable
        .chunks_exact(ExtentBytes)
        .map(|bytes| VolumeExtent {
            start: ByteCount::new(read_u64_le(bytes, 0).unwrap_or(0)),
            length: ByteCount::new(read_u64_le(bytes, ExtentLengthOffset).unwrap_or(0)),
        });
    let plan = plan_disk_seal(disk, extents);
    for (record, output) in plan.ranges.iter().zip(ranges.chunks_exact_mut(ExtentBytes)) {
        let mut bytes = [0; ExtentBytes];
        write_u64_le(&mut bytes, 0, record.start.get());
        write_u64_le(&mut bytes, ExtentLengthOffset, record.length.get());
        for (slot, byte) in output.iter_mut().zip(bytes) {
            slot.write(byte);
        }
    }
    VolumeSealOutcome {
        count: plan.count,
        valid: plan.valid,
    }
}
