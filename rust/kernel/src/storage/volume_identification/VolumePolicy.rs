//! Pure removable-volume read/write decisions and parent-disk seal plans.
#![forbid(unsafe_code)]

use super::VolumeProbe::VolumeFs;
use brook_shared::units::ByteCount::ByteCount;

fn trim_policy_whitespace(mut bytes: &[u8]) -> &[u8] {
    while bytes
        .first()
        .is_some_and(|byte| matches!(byte, b' ' | b'\t' | b'\r'))
    {
        bytes = &bytes[1..];
    }
    while bytes
        .last()
        .is_some_and(|byte| matches!(byte, b' ' | b'\t' | b'\r'))
    {
        bytes = &bytes[..bytes.len() - 1];
    }
    bytes
}
pub fn allowlisted(list: &[u8], uuid: &[u8]) -> bool {
    if uuid.is_empty() {
        return false;
    }
    list.split(|byte| *byte == b'\n').any(|line| {
        let comment = line
            .iter()
            .position(|&byte| byte == b'#')
            .unwrap_or(line.len());
        let line = trim_policy_whitespace(&line[..comment]);
        !line.is_empty() && line.eq_ignore_ascii_case(uuid)
    })
}
pub fn opted_out(list: &[u8], uuid: &[u8]) -> bool {
    allowlisted(list, b"*") || allowlisted(list, uuid)
}

#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub struct WriteInput {
    pub fs: VolumeFs,
    pub unsupported: bool,
    pub write_blocked: bool,
    pub allowlisted: bool,
    pub opted_out: bool,
    pub windows_disk: bool,
    pub multiboot_disk: bool,
}
#[repr(u8)]
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum WriteReason {
    NtfsReadOnly,
    FilesystemReadOnly,
    WindowsDisk,
    Blocked,
    OptedOut,
    Allowlisted,
    Multiboot,
    Ext3,
    RemovableDefault,
}
#[repr(C)]
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct VolumeWriteDecision {
    pub read_write: bool,
    pub reason: WriteReason,
}
pub fn decide_write(input: WriteInput) -> VolumeWriteDecision {
    let writable_fs = input.fs.is_fat() || matches!(input.fs, VolumeFs::Ext2 | VolumeFs::Ext3);
    let reason = if input.unsupported || !writable_fs {
        if input.fs == VolumeFs::Ntfs {
            WriteReason::NtfsReadOnly
        } else {
            WriteReason::FilesystemReadOnly
        }
    } else if input.windows_disk {
        WriteReason::WindowsDisk
    } else if input.write_blocked {
        WriteReason::Blocked
    } else if input.opted_out {
        WriteReason::OptedOut
    } else if input.allowlisted {
        WriteReason::Allowlisted
    } else if input.multiboot_disk {
        WriteReason::Multiboot
    } else if input.fs == VolumeFs::Ext3 {
        WriteReason::Ext3
    } else {
        WriteReason::RemovableDefault
    };
    VolumeWriteDecision {
        read_write: matches!(
            reason,
            WriteReason::Allowlisted | WriteReason::RemovableDefault
        ),
        reason,
    }
}

pub const VolumeMaximumSealRanges: usize = 16;
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct VolumeExtent {
    pub start: ByteCount,
    pub length: ByteCount,
}
const EmptyExtent: VolumeExtent = VolumeExtent {
    start: ByteCount::new(0),
    length: ByteCount::new(0),
};
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct SealPlan {
    pub ranges: [VolumeExtent; VolumeMaximumSealRanges],
    pub count: u32,
    pub valid: bool,
}
impl Default for SealPlan {
    fn default() -> Self {
        Self {
            ranges: [EmptyExtent; VolumeMaximumSealRanges],
            count: 0,
            valid: false,
        }
    }
}

pub fn plan_disk_seal(
    disk: ByteCount,
    writable: impl IntoIterator<Item = VolumeExtent>,
) -> SealPlan {
    let mut plan = SealPlan::default();
    if disk.get() == 0 {
        return plan;
    }
    let mut cursor = ByteCount::new(0);
    for extent in writable {
        if extent.length.get() == 0
            || extent.start < cursor
            || extent.start > disk
            || extent.length.get() > disk.get() - extent.start.get()
        {
            return SealPlan::default();
        }
        if extent.start > cursor {
            if plan.count as usize == VolumeMaximumSealRanges {
                return SealPlan::default();
            }
            plan.ranges[plan.count as usize] = VolumeExtent {
                start: cursor,
                length: ByteCount::new(extent.start.get() - cursor.get()),
            };
            plan.count += 1;
        }
        // Bounds above guarantee the exclusive end is representable.
        cursor = ByteCount::new(extent.start.get() + extent.length.get());
    }
    if cursor < disk {
        if plan.count as usize == VolumeMaximumSealRanges {
            return SealPlan::default();
        }
        plan.ranges[plan.count as usize] = VolumeExtent {
            start: cursor,
            length: ByteCount::new(disk.get() - cursor.get()),
        };
        plan.count += 1;
    }
    plan.valid = true;
    plan
}

#[cfg(test)]
mod tests {
    use super::*;
    fn extent(start: u64, length: u64) -> VolumeExtent {
        VolumeExtent {
            start: ByteCount::new(start),
            length: ByteCount::new(length),
        }
    }
    #[test]
    fn lists_and_all_write_decision_reasons() {
        assert!(allowlisted(b"# x\n ABCD-1234\r\n", b"abcd-1234"));
        assert!(!allowlisted(b"ABCD-1234", b"ABCD-123"));
        assert!(opted_out(b"*\n", b""));
        assert!(!opted_out(b"ABCD-1234", b"different"));
        let mut covered = [false; 9];
        // Exercise every boolean combination for every ordinary filesystem representation.
        for fs in 0..=12 {
            for flags in 0u8..64 {
                let outcome = decide_write(WriteInput {
                    fs: VolumeFs::from_code(fs),
                    unsupported: flags & 1 != 0,
                    write_blocked: flags & 2 != 0,
                    allowlisted: flags & 4 != 0,
                    opted_out: flags & 8 != 0,
                    windows_disk: flags & 16 != 0,
                    multiboot_disk: flags & 32 != 0,
                });
                covered[outcome.reason as usize] = true;
                assert_eq!(
                    outcome.read_write,
                    matches!(
                        outcome.reason,
                        WriteReason::Allowlisted | WriteReason::RemovableDefault
                    )
                );
            }
        }
        assert!(covered.iter().all(|covered| *covered));
    }
    #[test]
    fn seal_plan_branches_and_range_capacity() {
        let disk = ByteCount::new(1000);
        assert!(!plan_disk_seal(ByteCount::new(0), []).valid);
        let none = plan_disk_seal(disk, []);
        assert!(none.valid);
        assert_eq!(none.ranges[0], extent(0, 1000));
        let whole = plan_disk_seal(disk, [extent(0, 1000)]);
        assert!(whole.valid && whole.count == 0);
        let middle = plan_disk_seal(disk, [extent(100, 200)]);
        assert_eq!(&middle.ranges[..2], &[extent(0, 100), extent(300, 700)]);
        assert!(!plan_disk_seal(disk, [extent(1, 0)]).valid);
        assert!(!plan_disk_seal(disk, [extent(1, 20), extent(20, 1)]).valid);
        assert!(!plan_disk_seal(disk, [extent(1001, 1)]).valid);
        assert!(!plan_disk_seal(disk, [extent(999, 2)]).valid);
        let many = core::array::from_fn::<_, 17, _>(|i| extent(10 + i as u64 * 20, 10));
        assert_eq!(plan_disk_seal(disk, many[..15].iter().copied()).count, 16);
        assert!(!plan_disk_seal(disk, many[..16].iter().copied()).valid);
        assert!(!plan_disk_seal(disk, many).valid);
    }
}
