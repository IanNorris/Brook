//! Diagnostics/DebugBridge: the structured job request the debug bridge uploads to start a
//! process (BJ01, or BJ02 with a task limit): uid, argv, cwd and environment, with no shell
//! parsing. Pure validation of bytes the caller lends; the result names each string by its
//! offset in the request, so the C++ facade can point into the caller's buffer.
//! Concepts: docs/os-concepts/debug-job-requests.md.
//! Ported from src/kernel/src/debug_job_wire.h (task #113).
#![forbid(unsafe_code)]

/// Largest request accepted, in bytes (`DebugJobMaxRequest`): the upload buffer's size.
pub const DebugJobMaximumRequestBytes: usize = 32768;

/// Largest task limit a BJ02 request may ask for (`DebugJobMaxTaskLimit`).
pub const DebugJobMaximumTaskLimit: u32 = 1023;

/// Slots in each of the argv and environment tables (`DebugJobRequest::argv`, `::env`).
pub const DebugJobTableSlots: usize = 64;

/// A string's offset in the request. Every string starts before the request's end, and a request
/// is at most `DebugJobMaximumRequestBytes`, so every offset fits (Fable, N911: u16 halves the
/// result the export returns by value).
pub type DebugJobStringOffset = u16;
const _: () = assert!(DebugJobMaximumRequestBytes <= DebugJobStringOffset::MAX as usize + 1);

/// `DebugJobTableSlots` as a count from the header.
const TableSlotCount: u32 = DebugJobTableSlots as u32;
/// Bytes before the first string: magic (4), uid, argc and envc (4 each).
const VersionOneHeaderBytes: usize = 16;
/// BJ02 adds the task limit after envc.
const VersionTwoHeaderBytes: usize = 20;
const MagicPrefix: &[u8] = b"BJ0";
const VersionOne: u8 = b'1';
const VersionTwo: u8 = b'2';
const UidOffset: usize = 4;
const ArgumentCountOffset: usize = 8;
const EnvironmentCountOffset: usize = 12;
const TaskLimitOffset: usize = 16;
/// The two users a job may run as: root, and the desktop user.
const RootUid: u32 = 0;
const DesktopUid: u32 = 1000;
const StringTerminator: u8 = 0;
/// argv[0] and the cwd must be absolute paths.
const PathSeparator: u8 = b'/';
const NameValueSeparator: u8 = b'=';
const Underscore: u8 = b'_';

/// Why a request was refused, in the order the C++ checked.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum DebugJobDecodeError {
    /// Shorter than a header, longer than `DebugJobMaximumRequestBytes`, or not BJ01/BJ02.
    BadHeader,
    /// A BJ02 request shorter than its header.
    TruncatedHeader,
    /// A BJ02 task limit of 0 or above `DebugJobMaximumTaskLimit`.
    BadTaskLimit,
    /// A uid other than root or the desktop user.
    BadUser,
    /// argc 0 or above the table, or envc above the table.
    BadCount,
    /// A string runs past the end of the request, or starts at it.
    UnterminatedString,
    /// argv[0] or the cwd is not an absolute path.
    RelativePath,
    /// An environment entry that is not NAME=value with NAME = [A-Za-z_][A-Za-z0-9_]*.
    BadEnvironmentEntry,
    /// Bytes after the last environment entry.
    TrailingBytes,
}

/// A request, with each string named by the offset of its first byte in the request. After a
/// successful decode every offset below the counts is inside the request and so is its string's
/// NUL; every slot past the counts is 0. `repr(C)` because the export returns it, in place,
/// inside its result.
#[repr(C)]
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct DebugJobRequestLayout {
    pub uid: u32,
    pub argument_count: u32,
    pub environment_count: u32,
    /// 0 for BJ01 (no limit requested).
    pub task_limit: u32,
    pub cwd_offset: DebugJobStringOffset,
    pub argument_offsets: [DebugJobStringOffset; DebugJobTableSlots],
    pub environment_offsets: [DebugJobStringOffset; DebugJobTableSlots],
}

impl DebugJobRequestLayout {
    /// Every field and slot 0: what a refused decode leaves.
    pub const Empty: Self = Self {
        uid: 0,
        argument_count: 0,
        environment_count: 0,
        task_limit: 0,
        cwd_offset: 0,
        argument_offsets: [0; DebugJobTableSlots],
        environment_offsets: [0; DebugJobTableSlots],
    };
}

/// The little-endian u32 at `offset`, which the caller has checked is inside the request.
fn word_at(request: &[u8], offset: usize) -> Result<u32, DebugJobDecodeError> {
    let bytes = request
        .get(offset..offset + core::mem::size_of::<u32>())
        .ok_or(DebugJobDecodeError::TruncatedHeader)?;
    let mut word = [0u8; core::mem::size_of::<u32>()];
    word.copy_from_slice(bytes);
    Ok(u32::from_le_bytes(word))
}

/// The version byte of a request whose size and magic are valid.
fn header_version(request: &[u8]) -> Result<u8, DebugJobDecodeError> {
    if request.len() < VersionOneHeaderBytes || request.len() > DebugJobMaximumRequestBytes {
        return Err(DebugJobDecodeError::BadHeader);
    }
    match request.split_at_checked(MagicPrefix.len()) {
        Some((MagicPrefix, [version @ (VersionOne | VersionTwo), ..])) => Ok(*version),
        _ => Err(DebugJobDecodeError::BadHeader),
    }
}

/// The BJ02 task limit, which must be 1..=DebugJobMaximumTaskLimit.
fn read_task_limit(request: &[u8]) -> Result<u32, DebugJobDecodeError> {
    if request.len() < VersionTwoHeaderBytes {
        return Err(DebugJobDecodeError::TruncatedHeader);
    }
    let limit = word_at(request, TaskLimitOffset)?;
    if limit == 0 || limit > DebugJobMaximumTaskLimit {
        return Err(DebugJobDecodeError::BadTaskLimit);
    }
    Ok(limit)
}

/// Refuses users other than root and the desktop user, and counts the tables cannot hold.
fn check_header_values(
    uid: u32,
    argument_count: u32,
    environment_count: u32,
) -> Result<(), DebugJobDecodeError> {
    if uid != RootUid && uid != DesktopUid {
        return Err(DebugJobDecodeError::BadUser);
    }
    if argument_count == 0 || argument_count > TableSlotCount || environment_count > TableSlotCount
    {
        return Err(DebugJobDecodeError::BadCount);
    }
    Ok(())
}

/// One string of the request: where it starts, its bytes without the NUL, and the position just
/// past its NUL.
struct RequestString<'request> {
    offset: DebugJobStringOffset,
    text: &'request [u8],
    next: usize,
}

/// Reads the NUL-terminated string at `position`, which must start inside the request and end
/// before its end. The request has an explicit length, so this scan is bounded by it.
fn read_string(request: &[u8], position: usize) -> Result<RequestString<'_>, DebugJobDecodeError> {
    let rest = request
        .get(position..)
        .filter(|rest| !rest.is_empty())
        .ok_or(DebugJobDecodeError::UnterminatedString)?;
    let length = rest
        .iter()
        .position(|&byte| byte == StringTerminator)
        .ok_or(DebugJobDecodeError::UnterminatedString)?;
    // position < request.len() <= DebugJobMaximumRequestBytes, so it fits (the const assertion
    // on DebugJobStringOffset); a longer request is refused, never truncated.
    let offset = DebugJobStringOffset::try_from(position)
        .map_err(|_| DebugJobDecodeError::UnterminatedString)?;
    let (text, _) = rest
        .split_at_checked(length)
        .ok_or(DebugJobDecodeError::UnterminatedString)?;
    Ok(RequestString {
        offset,
        text,
        next: position + length + 1,
    })
}

/// argv[0] and the cwd start with '/'.
fn check_absolute(text: &[u8]) -> Result<(), DebugJobDecodeError> {
    match text.first() {
        Some(&PathSeparator) => Ok(()),
        _ => Err(DebugJobDecodeError::RelativePath),
    }
}

/// NAME=value, NAME = [A-Za-z_][A-Za-z0-9_]*; the value may be anything, even empty.
fn check_environment_entry(entry: &[u8]) -> Result<(), DebugJobDecodeError> {
    let Some((first, rest)) = entry.split_first() else {
        return Err(DebugJobDecodeError::BadEnvironmentEntry);
    };
    if !(first.is_ascii_alphabetic() || *first == Underscore) {
        return Err(DebugJobDecodeError::BadEnvironmentEntry);
    }
    let name_rest = rest
        .iter()
        .take_while(|byte| byte.is_ascii_alphanumeric() || **byte == Underscore)
        .count();
    match rest.get(name_rest) {
        Some(&NameValueSeparator) => Ok(()),
        _ => Err(DebugJobDecodeError::BadEnvironmentEntry),
    }
}

/// argv: only argv[0] has a rule of its own.
fn check_argument(index: usize, text: &[u8]) -> Result<(), DebugJobDecodeError> {
    if index == 0 {
        check_absolute(text)
    } else {
        Ok(())
    }
}

/// Reads `count` strings into the leading slots of `offsets`, checking each with `check` (given
/// its index) as it is read; returns the position after them.
fn read_strings(
    request: &[u8],
    mut position: usize,
    offsets: &mut [DebugJobStringOffset; DebugJobTableSlots],
    count: u32,
    check: impl Fn(usize, &[u8]) -> Result<(), DebugJobDecodeError>,
) -> Result<usize, DebugJobDecodeError> {
    // check_header_values already refused counts above the table; refusing here too means a
    // count can never be silently cut to the table's size.
    let slots = offsets
        .get_mut(..count as usize)
        .ok_or(DebugJobDecodeError::BadCount)?;
    for (index, slot) in slots.iter_mut().enumerate() {
        let string = read_string(request, position)?;
        check(index, string.text)?;
        *slot = string.offset;
        position = string.next;
    }
    Ok(position)
}

/// The C++ `DebugJobDecode`: validates a whole request and fills `layout` with where its
/// strings are. `layout` is written in place (the export's result, Fable N911) and is
/// `DebugJobRequestLayout::Empty` after any refusal, so no slot ever holds a stale offset.
pub fn decode_debug_job(
    request: &[u8],
    layout: &mut DebugJobRequestLayout,
) -> Result<(), DebugJobDecodeError> {
    *layout = DebugJobRequestLayout::Empty;
    let decoded = fill_layout(request, layout);
    if decoded.is_err() {
        *layout = DebugJobRequestLayout::Empty;
    }
    decoded
}

/// decode_debug_job's checks, in the C++ order, writing into a layout that starts Empty.
fn fill_layout(
    request: &[u8],
    layout: &mut DebugJobRequestLayout,
) -> Result<(), DebugJobDecodeError> {
    let version = header_version(request)?;
    let uid = word_at(request, UidOffset)?;
    let argument_count = word_at(request, ArgumentCountOffset)?;
    let environment_count = word_at(request, EnvironmentCountOffset)?;
    let (task_limit, header_bytes) = if version == VersionTwo {
        (read_task_limit(request)?, VersionTwoHeaderBytes)
    } else {
        (0, VersionOneHeaderBytes)
    };
    check_header_values(uid, argument_count, environment_count)?;
    layout.uid = uid;
    layout.argument_count = argument_count;
    layout.environment_count = environment_count;
    layout.task_limit = task_limit;
    let after_arguments = read_strings(
        request,
        header_bytes,
        &mut layout.argument_offsets,
        argument_count,
        check_argument,
    )?;
    let cwd = read_string(request, after_arguments)?;
    check_absolute(cwd.text)?;
    layout.cwd_offset = cwd.offset;
    let end = read_strings(
        request,
        cwd.next,
        &mut layout.environment_offsets,
        environment_count,
        |_, entry| check_environment_entry(entry),
    )?;
    if end != request.len() {
        return Err(DebugJobDecodeError::TrailingBytes);
    }
    Ok(())
}

#[cfg(test)]
mod tests {
    use super::*;
    use alloc::vec::Vec;

    /// A request with the given header and strings (argv, then cwd, then environment).
    fn request(
        version: u8,
        uid: u32,
        counts: (u32, u32),
        limit: Option<u32>,
        strings: &[&[u8]],
    ) -> Vec<u8> {
        let mut bytes = Vec::from(&b"BJ0"[..]);
        bytes.push(version);
        for word in [uid, counts.0, counts.1].into_iter().chain(limit) {
            bytes.extend_from_slice(&word.to_le_bytes());
        }
        for text in strings {
            bytes.extend_from_slice(text);
            bytes.push(0);
        }
        bytes
    }

    // The request of src/tests/test_debug_job_wire.
    fn host_test_request() -> Vec<u8> {
        request(
            b'1',
            1000,
            (2, 1),
            None,
            &[
                b"/bin/test",
                b"quotes ' \" ; $()\n",
                b"/data/home",
                b"CUSTOM=hello\nworld",
            ],
        )
    }

    #[test]
    fn word_at_reads_little_endian() {
        assert_eq!(word_at(&[1, 2, 3, 4, 5], 1), Ok(0x0504_0302));
        assert_eq!(
            word_at(&[1, 2, 3], 0),
            Err(DebugJobDecodeError::TruncatedHeader)
        );
    }

    #[test]
    fn header_version_checks_size_and_magic() {
        let valid = host_test_request();
        assert_eq!(header_version(&valid), Ok(b'1'));
        assert_eq!(
            header_version(&valid[..15]),
            Err(DebugJobDecodeError::BadHeader)
        );
        let mut two = valid.clone();
        two[3] = b'2';
        assert_eq!(header_version(&two), Ok(b'2'));
        for (at, value) in [(0, b'X'), (1, b'K'), (2, b'1'), (3, b'0'), (3, b'3')] {
            let mut changed = valid.clone();
            changed[at] = value;
            assert_eq!(
                header_version(&changed),
                Err(DebugJobDecodeError::BadHeader),
                "{at}"
            );
        }
        let mut huge = valid.clone();
        huge.resize(DebugJobMaximumRequestBytes + 1, 0);
        assert_eq!(header_version(&huge), Err(DebugJobDecodeError::BadHeader));
        huge.truncate(DebugJobMaximumRequestBytes);
        assert_eq!(header_version(&huge), Ok(b'1'));
    }

    #[test]
    fn read_task_limit_accepts_one_to_the_maximum() {
        let with = |limit| request(b'2', 0, (1, 0), Some(limit), &[]);
        assert_eq!(read_task_limit(&with(1)), Ok(1));
        assert_eq!(read_task_limit(&with(1023)), Ok(1023));
        assert_eq!(
            read_task_limit(&with(0)),
            Err(DebugJobDecodeError::BadTaskLimit)
        );
        assert_eq!(
            read_task_limit(&with(1024)),
            Err(DebugJobDecodeError::BadTaskLimit)
        );
        assert_eq!(
            read_task_limit(&with(1)[..19]),
            Err(DebugJobDecodeError::TruncatedHeader)
        );
    }

    #[test]
    fn check_header_values_knows_two_users_and_the_table_size() {
        assert_eq!(check_header_values(0, 1, 0), Ok(()));
        assert_eq!(check_header_values(1000, 64, 64), Ok(()));
        assert_eq!(
            check_header_values(1, 1, 0),
            Err(DebugJobDecodeError::BadUser)
        );
        assert_eq!(
            check_header_values(0, 0, 0),
            Err(DebugJobDecodeError::BadCount)
        );
        assert_eq!(
            check_header_values(0, 65, 0),
            Err(DebugJobDecodeError::BadCount)
        );
        assert_eq!(
            check_header_values(0, 1, 65),
            Err(DebugJobDecodeError::BadCount)
        );
    }

    #[test]
    fn read_string_needs_a_nul_inside_the_request() {
        let string = read_string(b"ab\0cd\0", 3)
            .ok()
            .map(|s| (s.offset, s.text, s.next));
        assert_eq!(string, Some((3, &b"cd"[..], 6)));
        assert!(read_string(b"ab", 0).is_err());
        assert!(read_string(b"ab\0", 3).is_err());
        assert!(read_string(b"ab\0", 4).is_err());
        let empty = read_string(b"\0", 0).ok().map(|s| (s.text.len(), s.next));
        assert_eq!(empty, Some((0, 1)));
    }

    #[test]
    fn check_absolute_wants_a_leading_slash() {
        assert_eq!(check_absolute(b"/"), Ok(()));
        assert_eq!(
            check_absolute(b"bin"),
            Err(DebugJobDecodeError::RelativePath)
        );
        assert_eq!(check_absolute(b""), Err(DebugJobDecodeError::RelativePath));
    }

    #[test]
    fn check_environment_entry_follows_the_name_rule() {
        for entry in [&b"A="[..], b"_=", b"Z9_=x", b"a=1", b"A==", b"PATH=/bin"] {
            assert_eq!(check_environment_entry(entry), Ok(()), "{entry:?}");
        }
        for entry in [
            &b""[..],
            b"=x",
            b"9A=1",
            b"A",
            b"A-B=1",
            b"A B=1",
            b"\x80=1",
            b"A\x80=1",
        ] {
            assert_eq!(
                check_environment_entry(entry),
                Err(DebugJobDecodeError::BadEnvironmentEntry),
                "{entry:?}"
            );
        }
    }

    #[test]
    fn check_argument_checks_only_the_first() {
        assert_eq!(
            check_argument(0, b"x"),
            Err(DebugJobDecodeError::RelativePath)
        );
        assert_eq!(check_argument(1, b"x"), Ok(()));
    }

    #[test]
    fn read_strings_fills_leading_slots_in_order() {
        let mut offsets = [0; DebugJobTableSlots];
        let end = read_strings(b"a\0bc\0", 0, &mut offsets, 2, |_, _| Ok(()));
        assert_eq!(end, Ok(5));
        assert_eq!(offsets[..3], [0, 2, 0]);
        let refused = read_strings(b"a\0b\0", 0, &mut offsets, 2, |index, _| {
            if index == 1 {
                Err(DebugJobDecodeError::BadEnvironmentEntry)
            } else {
                Ok(())
            }
        });
        assert_eq!(refused, Err(DebugJobDecodeError::BadEnvironmentEntry));
        let too_many = read_strings(b"a\0", 0, &mut offsets, TableSlotCount + 1, |_, _| Ok(()));
        assert_eq!(too_many, Err(DebugJobDecodeError::BadCount));
    }

    /// decode_debug_job into a fresh layout, as a Result of the layout.
    fn decode(request: &[u8]) -> Result<DebugJobRequestLayout, DebugJobDecodeError> {
        let mut layout = DebugJobRequestLayout::Empty;
        decode_debug_job(request, &mut layout).map(|()| layout)
    }

    // The cases of src/tests/test_debug_job_wire.
    #[test]
    fn decode_debug_job_matches_the_cpp_host_test() {
        let bytes = host_test_request();
        let Ok(layout) = decode(&bytes) else {
            unreachable!("the host test's request is valid");
        };
        assert_eq!(
            (
                layout.uid,
                layout.argument_count,
                layout.environment_count,
                layout.task_limit
            ),
            (1000, 2, 1, 0)
        );
        assert_eq!(
            string_of(&bytes, layout.argument_offsets[1]),
            b"quotes ' \" ; $()\n"
        );
        assert_eq!(string_of(&bytes, layout.cwd_offset), b"/data/home");
        assert_eq!(
            string_of(&bytes, layout.environment_offsets[0]),
            b"CUSTOM=hello\nworld"
        );
        assert_eq!(layout.argument_offsets[2..], [0; DebugJobTableSlots - 2]);
        for size in 0..bytes.len() {
            assert!(decode(&bytes[..size]).is_err(), "{size}");
        }
        let mut longer = bytes.clone();
        longer.push(0);
        assert_eq!(decode(&longer), Err(DebugJobDecodeError::TrailingBytes));
        for at in [0, 4, 8, 12, 16] {
            let mut changed = bytes.clone();
            changed[at] = 255;
            assert!(decode(&changed).is_err(), "{at}");
        }
        let mut bad_name = bytes.clone();
        let name_at = bytes.len() - b"CUSTOM=hello\nworld".len() - 1;
        bad_name[name_at] = b'=';
        assert_eq!(
            decode(&bad_name),
            Err(DebugJobDecodeError::BadEnvironmentEntry)
        );
        let mut bounded = bytes.clone();
        bounded[3] = b'2';
        bounded.splice(16..16, [0, 1, 0, 0]);
        assert_eq!(decode(&bounded).map(|layout| layout.task_limit), Ok(256));
    }

    #[test]
    fn decode_debug_job_zeroes_every_slot_past_the_counts_and_on_refusal() {
        let bytes = host_test_request();
        let mut layout = DebugJobRequestLayout {
            argument_offsets: [DebugJobStringOffset::MAX; DebugJobTableSlots],
            environment_offsets: [DebugJobStringOffset::MAX; DebugJobTableSlots],
            ..DebugJobRequestLayout::Empty
        };
        assert_eq!(decode_debug_job(&bytes, &mut layout), Ok(()));
        assert_eq!(layout.argument_offsets[2..], [0; DebugJobTableSlots - 2]);
        assert_eq!(layout.environment_offsets[1..], [0; DebugJobTableSlots - 1]);
        // Refused after argv was read (the cwd is unterminated): nothing of it is left.
        let cut = &bytes[..bytes.len() - b"CUSTOM=hello\nworld".len() - 2];
        assert!(decode_debug_job(cut, &mut layout).is_err());
        assert_eq!(layout, DebugJobRequestLayout::Empty);
    }

    #[test]
    fn every_offset_of_a_maximum_request_fits() {
        // header, then argv[0] = "/" + padding, then the cwd "/" ending at the last byte.
        let cwd_bytes = b"/\0".len();
        let mut argument =
            alloc::vec![b'p'; DebugJobMaximumRequestBytes - VersionOneHeaderBytes - cwd_bytes - 1];
        argument[0] = b'/';
        let bytes = request(b'1', 0, (1, 0), None, &[&argument, b"/"]);
        assert_eq!(bytes.len(), DebugJobMaximumRequestBytes);
        let cwd = decode(&bytes).map(|layout| usize::from(layout.cwd_offset));
        assert_eq!(cwd, Ok(DebugJobMaximumRequestBytes - cwd_bytes));
    }

    fn string_of(bytes: &[u8], offset: DebugJobStringOffset) -> &[u8] {
        let rest = &bytes[offset as usize..];
        &rest[..rest
            .iter()
            .position(|&byte| byte == 0)
            .unwrap_or(rest.len())]
    }
}
