//! The read-only half of the TPM 2.0 wire format Brook speaks: which commands it will send, how a
//! response is checked, and how the ACPI TPM2 table prefix is read. Pure parsing of bytes the caller
//! lends; no I/O. A command the TPM should never see (anything but the two allowed ones) is refused
//! before it is sent, because a bad command can cost a dictionary-attack lockout count.
//! Concept: docs/os-concepts/tpm-command-format.md.
//! Ported from src/kernel/src/tpm_wire.h (task #55: the readers; task #109: the writers PutBe, Header,
//! MakeGet and MakeShutdown). A writer is split in two as the out-buffer rule asks (rust/README.md,
//! playbook 1b): a plan computes every byte of the command and cannot touch the caller's buffer; the
//! write copies the planned bytes into an output already checked to be exactly the command's size,
//! and cannot fail, so a refused call leaves the caller's buffer untouched.
//!
//! Every function takes slices of exactly the length the format needs. The C++ took bare pointers; the
//! facade lends each buffer with its known length, and a slice of any other length is refused the way
//! the C++ refused a bad size.
#![forbid(unsafe_code)]

use core::mem::MaybeUninit;

/// Bytes of the header every command and response starts with: tag (2), size (4), code (4).
pub const HeaderBytes: usize = 10;
/// A GetCapability(properties) command: header, capability, property, count.
pub const GetBytes: usize = 22;
/// A Shutdown command: header and the shutdown type.
pub const ShutdownBytes: usize = 12;
/// A GetCapability response carrying one property: header, more-data flag, capability, count, tag, value.
pub const PropertyBytes: usize = 27;
/// The first six bytes of a response (tag and advertised size) say how long it is.
pub const SizePrefixBytes: usize = 6;
/// An ACPI TPM2 table up to and including its start method.
pub const Tpm2PrefixBytes: usize = 52;

/// The tag of a command or response without sessions.
const NoSessions: u32 = 0x8001;
const GetCapability: u32 = 0x17a;
const Shutdown: u32 = 0x145;
/// TPM_CAP_TPM_PROPERTIES.
const CapProperties: u32 = 6;
/// Only one property is asked for per command.
const OneProperty: u32 = 1;

/// Offsets in a command or response (big-endian fields).
const TagOffset: usize = 0;
const SizeOffset: usize = 2;
const CodeOffset: usize = 6;
const ShutdownTypeOffset: usize = 10;
const CapabilityOffset: usize = 10;
const PropertyOffset: usize = 14;
const CountOffset: usize = 18;
const ResponseMoreDataOffset: usize = 10;
const ResponseCapabilityOffset: usize = 11;
const ResponseCountOffset: usize = 15;
const ResponsePropertyOffset: usize = 19;
const ResponseValueOffset: usize = 23;
/// Widths of the big-endian fields.
const TagBytes: usize = 2;
const WordBytes: usize = 4;
/// The size field of each command, the same numbers as `GetBytes` and `ShutdownBytes`.
const GetSizeField: u32 = 22;
const ShutdownSizeField: u32 = 12;
const _: () =
    assert!(GetSizeField as usize == GetBytes && ShutdownSizeField as usize == ShutdownBytes);
/// "More data" is a boolean byte.
const MaximumMoreData: u8 = 1;

/// PC Client locality 0 starts here; the CRB control area is `CrbControlOffset` into it.
const LocalityZeroBase: u64 = 0xfed4_0000;
const CrbControlOffset: u64 = 0x40;
/// ACPI TPM2 start methods Brook recognises as the fixed locality-zero interface.
const StartMethodFifo: u32 = 6;
const StartMethodCrb: u32 = 7;
/// ACPI TPM2 table revisions 3 through 6 share the prefix layout read below.
const Tpm2FirstRevision: u8 = 3;
const Tpm2LastRevision: u8 = 6;
const Tpm2RevisionOffset: usize = 8;
const Tpm2ControlOffset: usize = 40;
const Tpm2StartMethodOffset: usize = 48;
const ControlBytes: usize = 8;
const ByteBits: u32 = 8;

/// TPM property ids, as the C++ `Property` enumerators.
const ManufacturerProperty: u32 = 0x105;
const Firmware1Property: u32 = 0x10b;
const Firmware2Property: u32 = 0x10c;
const PermanentProperty: u32 = 0x200;
const StartupClearProperty: u32 = 0x201;
const LockoutCounterProperty: u32 = 0x20e;
const MaxAuthFailProperty: u32 = 0x20f;
const LockoutIntervalProperty: u32 = 0x210;
const LockoutRecoveryProperty: u32 = 0x211;
/// The manufacturer, firmware, permanent and lockout properties Brook may read.
const AllowedProperties: [u32; 9] = [
    ManufacturerProperty,
    Firmware1Property,
    Firmware2Property,
    PermanentProperty,
    StartupClearProperty,
    LockoutCounterProperty,
    MaxAuthFailProperty,
    LockoutIntervalProperty,
    LockoutRecoveryProperty,
];

/// Outcome of checking a response; the numbers match the C++ `TpmResult` enumerators this code uses.
#[repr(i32)]
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum TpmResult {
    Success = 0,
    InvalidResponse = 9,
    DeviceError = 10,
}

/// The two numbers a parsed response may deliver. Each is set exactly when the C++ wrote its
/// out-parameter, so the facade can leave the caller's variable alone otherwise.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct ParsedResponse {
    pub result: TpmResult,
    /// The TPM's response code; set once the header was accepted.
    pub tpm_rc: Option<u32>,
    /// The property value; set only by a successful property response.
    pub value: Option<u32>,
}

/// The start method and control area an ACPI TPM2 table advertises.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct Tpm2Table {
    pub method: u32,
    pub control: u64,
}

/// A response's advertised size and whether the tag and size are acceptable.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct ResponseSizeCheck {
    pub size: u32,
    pub acceptable: bool,
}

/// Big-endian value of all of `bytes`; a fifth byte pushes the first out, as in C++ `uint32_t`.
pub fn get_be(bytes: &[u8]) -> u32 {
    bytes
        .iter()
        .fold(0u32, |value, &byte| (value << ByteBits) | u32::from(byte))
}

/// Little-endian value of all of `bytes`. Bytes past the eighth cannot contribute; the C++ shifted
/// them out of range (undefined), here they count as zero.
pub fn get_le(bytes: &[u8]) -> u64 {
    bytes
        .iter()
        .enumerate()
        .fold(0u64, |value, (index, &byte)| {
            let shift = ByteBits.saturating_mul(u32::try_from(index).unwrap_or(u32::MAX));
            value | u64::from(byte).checked_shl(shift).unwrap_or(0)
        })
}

/// `count` bytes at `offset`, read big-endian; zero when the range is not inside `bytes`.
/// Callers have already checked the length, so the zero is never used.
fn be_at(bytes: &[u8], offset: usize, count: usize) -> u32 {
    offset
        .checked_add(count)
        .and_then(|end| bytes.get(offset..end))
        .map_or(0, get_be)
}

/// Whether `value` is a TPM property Brook may query.
pub fn allowed_property(value: u32) -> bool {
    AllowedProperties.contains(&value)
}

/// Whether `command` is exactly one of the two commands Brook may send: GetCapability for an allowed
/// property, or Shutdown. `command.len()` is the command's size.
pub fn allowed_command(command: &[u8]) -> bool {
    let size = command.len();
    if (size != GetBytes && size != ShutdownBytes)
        || be_at(command, TagOffset, TagBytes) != NoSessions
        || usize::try_from(be_at(command, SizeOffset, WordBytes)).ok() != Some(size)
    {
        return false;
    }
    let code = be_at(command, CodeOffset, WordBytes);
    if size == ShutdownBytes {
        return code == Shutdown && be_at(command, ShutdownTypeOffset, TagBytes) == 0;
    }
    code == GetCapability
        && be_at(command, CapabilityOffset, WordBytes) == CapProperties
        && allowed_property(be_at(command, PropertyOffset, WordBytes))
        && be_at(command, CountOffset, WordBytes) == OneProperty
}

/// Reads the advertised size from the first `SizePrefixBytes` of a response and checks the tag and
/// that the size is between a bare header and a property response. `prefix` is at least that long;
/// a shorter slice is refused.
pub fn response_size(prefix: &[u8]) -> ResponseSizeCheck {
    if prefix.len() < SizePrefixBytes {
        return ResponseSizeCheck {
            size: 0,
            acceptable: false,
        };
    }
    let size = be_at(prefix, SizeOffset, WordBytes);
    let in_range =
        usize::try_from(size).is_ok_and(|bytes| (HeaderBytes..=PropertyBytes).contains(&bytes));
    ResponseSizeCheck {
        size,
        acceptable: be_at(prefix, TagOffset, TagBytes) == NoSessions && in_range,
    }
}

/// Checks a complete response (`response.len()` is its size) against the `command` that asked for
/// it. `command` must be a whole command (12 or 22 bytes, as AllowedCommand admitted); the C++ read
/// it without a length, and a command of any other length is refused as an invalid response here.
pub fn parse_response(response: &[u8], command: &[u8]) -> ParsedResponse {
    let invalid = |tpm_rc| ParsedResponse {
        result: TpmResult::InvalidResponse,
        tpm_rc,
        value: None,
    };
    let size = response.len();
    if size < HeaderBytes {
        return invalid(None);
    }
    let advertised = response_size(response);
    if !advertised.acceptable || usize::try_from(advertised.size).ok() != Some(size) {
        return invalid(None);
    }
    let tpm_rc = be_at(response, CodeOffset, WordBytes);
    if tpm_rc != 0 {
        return ParsedResponse {
            result: if size == HeaderBytes {
                TpmResult::DeviceError
            } else {
                TpmResult::InvalidResponse
            },
            tpm_rc: Some(tpm_rc),
            value: None,
        };
    }
    let command_size = command.len();
    if command_size != GetBytes && command_size != ShutdownBytes {
        return invalid(Some(tpm_rc));
    }
    if be_at(command, CodeOffset, WordBytes) == Shutdown {
        return ParsedResponse {
            result: if size == HeaderBytes {
                TpmResult::Success
            } else {
                TpmResult::InvalidResponse
            },
            tpm_rc: Some(tpm_rc),
            value: None,
        };
    }
    // A property command is the 22-byte one; a 12-byte command that is not Shutdown has no property.
    let matches_command = command_size == GetBytes
        && size == PropertyBytes
        && response
            .get(ResponseMoreDataOffset)
            .is_some_and(|&more| more <= MaximumMoreData)
        && be_at(response, ResponseCapabilityOffset, WordBytes) == CapProperties
        && be_at(response, ResponseCountOffset, WordBytes) == OneProperty
        && be_at(response, ResponsePropertyOffset, WordBytes)
            == be_at(command, PropertyOffset, WordBytes);
    if !matches_command {
        return invalid(Some(tpm_rc));
    }
    ParsedResponse {
        result: TpmResult::Success,
        tpm_rc: Some(tpm_rc),
        value: Some(be_at(response, ResponseValueOffset, WordBytes)),
    }
}

/// Whether the advertised start method and control area are the fixed PC Client locality-zero
/// interface. A descriptor for a different resource is still reportable, but does not prove that
/// resource belongs to locality 0.
pub fn fixed_locality_zero(method: u32, control: u64) -> bool {
    match method {
        StartMethodFifo => control == 0 || control == LocalityZeroBase,
        StartMethodCrb => control == LocalityZeroBase + CrbControlOffset,
        _ => false,
    }
}

/// Reads the start method and control area from the first 52 bytes of an ACPI TPM2 table (revisions
/// 3 through 6). Anything but exactly that prefix, or another revision, is refused.
pub fn parse_tpm2_prefix(prefix: &[u8]) -> Option<Tpm2Table> {
    let revision = *prefix.get(Tpm2RevisionOffset)?;
    if prefix.len() != Tpm2PrefixBytes
        || !(Tpm2FirstRevision..=Tpm2LastRevision).contains(&revision)
    {
        return None;
    }
    let control_bytes = prefix.get(Tpm2ControlOffset..Tpm2ControlOffset + ControlBytes)?;
    let method_bytes = prefix.get(Tpm2StartMethodOffset..Tpm2StartMethodOffset + WordBytes)?;
    Some(Tpm2Table {
        method: u32::try_from(get_le(method_bytes)).ok()?,
        control: get_le(control_bytes),
    })
}

/// The caller's buffer is not the size the command needs; nothing was written.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum CommandOutputError {
    WrongSize,
}

/// An output buffer checked to be exactly `BYTES` long. Its bytes may be uninitialized
/// (`ForeignBoundary::output_bytes`), so nothing here reads them.
#[derive(Debug)]
pub struct CommandOutput<'call, const BYTES: usize> {
    bytes: &'call mut [MaybeUninit<u8>; BYTES],
}

impl<'call, const BYTES: usize> CommandOutput<'call, BYTES> {
    pub fn new(bytes: &'call mut [MaybeUninit<u8>]) -> Result<Self, CommandOutputError> {
        let bytes = bytes
            .try_into()
            .map_err(|_| CommandOutputError::WrongSize)?;
        Ok(Self { bytes })
    }
}

/// A whole command, every byte computed, not yet written anywhere.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct CommandPlan<const BYTES: usize> {
    bytes: [u8; BYTES],
}

impl<const BYTES: usize> CommandPlan<BYTES> {
    /// Copies the command into `output`. Returns nothing on purpose: no function that touches the
    /// output may fail (playbook 1b).
    pub fn write(&self, output: CommandOutput<'_, BYTES>) {
        for (slot, &byte) in output.bytes.iter_mut().zip(&self.bytes) {
            slot.write(byte);
        }
    }

    /// The planned bytes, for tests and for callers that only need to read them.
    pub fn bytes(&self) -> &[u8; BYTES] {
        &self.bytes
    }
}

/// Stores the low `count` bytes of `value` big-endian at `offset`, leaving the range alone when it
/// is not inside `bytes` (the plans below only ask for ranges inside their own arrays).
fn store_be(bytes: &mut [u8], offset: usize, count: usize, value: u32) {
    if let Some(field) = offset
        .checked_add(count)
        .and_then(|end| bytes.get_mut(offset..end))
    {
        for (index, slot) in field.iter_mut().enumerate() {
            *slot = big_endian_byte(value, count - 1 - index);
        }
    }
}

/// The byte of `value` that is `from_end` bytes above the lowest one; zero above the fourth, as the
/// C++ loop shifted a 32-bit value right until nothing was left.
fn big_endian_byte(value: u32, from_end: usize) -> u8 {
    u32::try_from(from_end)
        .ok()
        .and_then(|bytes| bytes.checked_mul(ByteBits))
        .and_then(|bits| value.checked_shr(bits))
        .map_or(0, |shifted| shifted as u8)
}

/// Writes `value` big-endian over the whole of `output` (`PutBe`): its last byte is the lowest byte
/// of `value`, and bytes above the fourth are zero. Cannot fail; the caller lends exactly the
/// `count` bytes the C++ wrote.
pub fn write_big_endian(output: &mut [MaybeUninit<u8>], value: u32) {
    let count = output.len();
    for (index, slot) in output.iter_mut().enumerate() {
        slot.write(big_endian_byte(value, count - 1 - index));
    }
}

/// The ten-byte header every command starts with (`Header`): no-sessions tag, `size`, `code`.
pub fn plan_header(size: u32, code: u32) -> CommandPlan<HeaderBytes> {
    let mut bytes = [0u8; HeaderBytes];
    store_be(&mut bytes, TagOffset, TagBytes, NoSessions);
    store_be(&mut bytes, SizeOffset, WordBytes, size);
    store_be(&mut bytes, CodeOffset, WordBytes, code);
    CommandPlan { bytes }
}

/// A GetCapability(properties) command for one TPM property (`MakeGet`).
pub fn plan_get_capability(property: u32) -> CommandPlan<GetBytes> {
    let mut bytes = [0u8; GetBytes];
    let header = plan_header(GetSizeField, GetCapability);
    for (slot, &byte) in bytes.iter_mut().zip(header.bytes()) {
        *slot = byte;
    }
    store_be(&mut bytes, CapabilityOffset, WordBytes, CapProperties);
    store_be(&mut bytes, PropertyOffset, WordBytes, property);
    store_be(&mut bytes, CountOffset, WordBytes, OneProperty);
    CommandPlan { bytes }
}

/// A Shutdown(clear) command (`MakeShutdown`).
pub fn plan_shutdown() -> CommandPlan<ShutdownBytes> {
    let mut bytes = [0u8; ShutdownBytes];
    let header = plan_header(ShutdownSizeField, Shutdown);
    for (slot, &byte) in bytes.iter_mut().zip(header.bytes()) {
        *slot = byte;
    }
    store_be(&mut bytes, ShutdownTypeOffset, TagBytes, 0);
    CommandPlan { bytes }
}

#[cfg(test)]
mod tests {
    use super::*;

    const Manufacturer: u32 = 0x105;

    fn put_be(bytes: &mut [u8], at: usize, count: usize, value: u32) {
        for index in 0..count {
            bytes[at + index] = (value >> (ByteBits as usize * (count - 1 - index))) as u8;
        }
    }

    fn get_command(property: u32) -> [u8; GetBytes] {
        let mut command = [0u8; GetBytes];
        put_be(&mut command, TagOffset, TagBytes, NoSessions);
        put_be(&mut command, SizeOffset, WordBytes, GetBytes as u32);
        put_be(&mut command, CodeOffset, WordBytes, GetCapability);
        put_be(&mut command, CapabilityOffset, WordBytes, CapProperties);
        put_be(&mut command, PropertyOffset, WordBytes, property);
        put_be(&mut command, CountOffset, WordBytes, OneProperty);
        command
    }

    fn shutdown_command() -> [u8; ShutdownBytes] {
        let mut command = [0u8; ShutdownBytes];
        put_be(&mut command, TagOffset, TagBytes, NoSessions);
        put_be(&mut command, SizeOffset, WordBytes, ShutdownBytes as u32);
        put_be(&mut command, CodeOffset, WordBytes, Shutdown);
        command
    }

    fn response(size: usize, rc: u32, property: u32, value: u32) -> Vec<u8> {
        let mut bytes = vec![0u8; size];
        if size >= HeaderBytes {
            put_be(&mut bytes, TagOffset, TagBytes, NoSessions);
            put_be(&mut bytes, SizeOffset, WordBytes, size as u32);
            put_be(&mut bytes, CodeOffset, WordBytes, rc);
        }
        if size >= PropertyBytes {
            put_be(
                &mut bytes,
                ResponseCapabilityOffset,
                WordBytes,
                CapProperties,
            );
            put_be(&mut bytes, ResponseCountOffset, WordBytes, OneProperty);
            put_be(&mut bytes, ResponsePropertyOffset, WordBytes, property);
            put_be(&mut bytes, ResponseValueOffset, WordBytes, value);
        }
        bytes
    }

    #[test]
    fn big_and_little_endian_readers() {
        assert_eq!(get_be(&[]), 0);
        assert_eq!(get_be(&[0x12, 0x34]), 0x1234);
        assert_eq!(get_be(&[1, 2, 3, 4, 5]), 0x0203_0405);
        assert_eq!(get_le(&[0x34, 0x12]), 0x1234);
        assert_eq!(get_le(&[1, 2, 3, 4, 5, 6, 7, 8]), 0x0807_0605_0403_0201);
        // Past the eighth byte nothing can contribute.
        assert_eq!(get_le(&[1, 0, 0, 0, 0, 0, 0, 0, 0xff]), 1);
        assert_eq!(be_at(&[1, 2, 3], 2, 4), 0);
    }

    #[test]
    fn every_listed_property_is_allowed_and_neighbours_are_not() {
        for property in AllowedProperties {
            assert!(allowed_property(property));
            assert!(!allowed_property(property + 1000));
        }
        assert!(!allowed_property(0));
        assert!(!allowed_property(0x20c));
    }

    #[test]
    fn the_two_real_commands_are_allowed() {
        assert!(allowed_command(&get_command(Manufacturer)));
        assert!(allowed_command(&shutdown_command()));
    }

    #[test]
    fn a_damaged_command_is_refused() {
        let good = get_command(Manufacturer);
        for offset in 0..GetBytes {
            let mut bad = good;
            bad[offset] ^= 0x01;
            assert!(!allowed_command(&bad), "get byte {offset}");
        }
        let shutdown = shutdown_command();
        for offset in 0..ShutdownBytes {
            let mut bad = shutdown;
            bad[offset] ^= 0x01;
            assert!(!allowed_command(&bad), "shutdown byte {offset}");
        }
        assert!(!allowed_command(&good[..GetBytes - 1]));
        assert!(!allowed_command(&[]));
        assert!(!allowed_command(&get_command(0x20c)));
    }

    #[test]
    fn response_size_checks_tag_and_range() {
        let ok = response(HeaderBytes, 0, 0, 0);
        assert_eq!(
            response_size(&ok[..SizePrefixBytes]),
            ResponseSizeCheck {
                size: 10,
                acceptable: true
            }
        );
        assert!(!response_size(&ok[..SizePrefixBytes - 1]).acceptable);
        let mut bad_tag = ok.clone();
        bad_tag[1] = 2;
        assert!(!response_size(&bad_tag).acceptable);
        for (advertised, expected) in [(9u32, false), (10, true), (27, true), (28, false)] {
            let mut bytes = ok.clone();
            put_be(&mut bytes, SizeOffset, WordBytes, advertised);
            assert_eq!(
                response_size(&bytes),
                ResponseSizeCheck {
                    size: advertised,
                    acceptable: expected
                }
            );
        }
    }

    #[test]
    fn a_property_response_delivers_value_and_code() {
        let command = get_command(Manufacturer);
        let parsed = parse_response(
            &response(PropertyBytes, 0, Manufacturer, 0xdead_beef),
            &command,
        );
        assert_eq!(
            parsed,
            ParsedResponse {
                result: TpmResult::Success,
                tpm_rc: Some(0),
                value: Some(0xdead_beef)
            }
        );
    }

    #[test]
    fn a_shutdown_response_is_a_bare_header() {
        let command = shutdown_command();
        let parsed = parse_response(&response(HeaderBytes, 0, 0, 0), &command);
        assert_eq!(
            parsed,
            ParsedResponse {
                result: TpmResult::Success,
                tpm_rc: Some(0),
                value: None
            }
        );
        let long = parse_response(&response(PropertyBytes, 0, 0, 0), &command);
        assert_eq!(long.result, TpmResult::InvalidResponse);
        assert_eq!(long.tpm_rc, Some(0));
    }

    #[test]
    fn device_errors_and_malformed_responses() {
        let command = get_command(Manufacturer);
        let rejected = parse_response(&response(HeaderBytes, 0x9a2, 0, 0), &command);
        assert_eq!(
            rejected,
            ParsedResponse {
                result: TpmResult::DeviceError,
                tpm_rc: Some(0x9a2),
                value: None
            }
        );
        let wrong_size = parse_response(&response(PropertyBytes, 0x9a2, 0, 0), &command);
        assert_eq!(wrong_size.result, TpmResult::InvalidResponse);
        assert_eq!(wrong_size.tpm_rc, Some(0x9a2));
        for short in 0..HeaderBytes {
            assert_eq!(
                parse_response(&response(short, 0, 0, 0), &command),
                ParsedResponse {
                    result: TpmResult::InvalidResponse,
                    tpm_rc: None,
                    value: None
                }
            );
        }
        let mut disagree = response(PropertyBytes, 0, Manufacturer, 1);
        put_be(&mut disagree, SizeOffset, WordBytes, 26);
        assert_eq!(parse_response(&disagree, &command).tpm_rc, None);
        // Each body field wrong in turn.
        for offset in ResponseMoreDataOffset..PropertyBytes - WordBytes {
            let mut bad = response(PropertyBytes, 0, Manufacturer, 1);
            bad[offset] = 0x7f;
            let parsed = parse_response(&bad, &command);
            assert_eq!(
                (parsed.result, parsed.value),
                (TpmResult::InvalidResponse, None),
                "offset {offset}"
            );
        }
        let wrong_property = response(PropertyBytes, 0, 0x106, 1);
        assert_eq!(
            parse_response(&wrong_property, &command).result,
            TpmResult::InvalidResponse
        );
    }

    #[test]
    fn a_command_that_is_not_whole_is_refused_after_the_code() {
        let command = get_command(Manufacturer);
        let property = response(PropertyBytes, 0, Manufacturer, 1);
        assert_eq!(
            parse_response(&property, &command[..GetBytes - 1]).result,
            TpmResult::InvalidResponse
        );
        assert_eq!(parse_response(&property, &[]).tpm_rc, Some(0));
        // A 12-byte command that is not Shutdown has no property to match.
        let mut odd = shutdown_command();
        put_be(&mut odd, CodeOffset, WordBytes, GetCapability);
        assert_eq!(
            parse_response(&property, &odd).result,
            TpmResult::InvalidResponse
        );
    }

    #[test]
    fn fixed_locality_zero_methods() {
        assert!(fixed_locality_zero(6, 0));
        assert!(fixed_locality_zero(6, LocalityZeroBase));
        assert!(!fixed_locality_zero(6, LocalityZeroBase + CrbControlOffset));
        assert!(fixed_locality_zero(7, LocalityZeroBase + CrbControlOffset));
        assert!(!fixed_locality_zero(7, LocalityZeroBase));
        assert!(!fixed_locality_zero(7, 0));
        assert!(!fixed_locality_zero(8, LocalityZeroBase));
        assert!(!fixed_locality_zero(0, 0));
    }

    #[test]
    fn tpm2_prefix_reads_method_and_control() {
        let mut table = [0u8; Tpm2PrefixBytes];
        table[Tpm2RevisionOffset] = 4;
        table[Tpm2ControlOffset..Tpm2ControlOffset + ControlBytes]
            .copy_from_slice(&0xfed4_0040u64.to_le_bytes());
        table[Tpm2StartMethodOffset..Tpm2StartMethodOffset + WordBytes]
            .copy_from_slice(&7u32.to_le_bytes());
        assert_eq!(
            parse_tpm2_prefix(&table),
            Some(Tpm2Table {
                method: 7,
                control: 0xfed4_0040
            })
        );
        for revision in [0u8, 2, 7, 0xff] {
            table[Tpm2RevisionOffset] = revision;
            assert_eq!(parse_tpm2_prefix(&table), None);
        }
        for revision in 3..=6u8 {
            table[Tpm2RevisionOffset] = revision;
            assert!(parse_tpm2_prefix(&table).is_some());
        }
        assert_eq!(parse_tpm2_prefix(&table[..Tpm2PrefixBytes - 1]), None);
        assert_eq!(parse_tpm2_prefix(&[]), None);
        let long = [3u8; Tpm2PrefixBytes + 1];
        assert_eq!(parse_tpm2_prefix(&long), None);
    }

    /// Safe tests cannot read MaybeUninit storage back, so `write` itself is checked byte for byte
    /// by parity_tpm_wire against the C++; here the plans are compared with the hand-built commands.
    #[test]
    fn plans_match_the_hand_built_commands() {
        assert_eq!(
            plan_get_capability(Manufacturer).bytes(),
            &get_command(Manufacturer)
        );
        assert_eq!(plan_shutdown().bytes(), &shutdown_command());
        assert!(allowed_command(plan_get_capability(0x211).bytes()));
        assert!(allowed_command(plan_shutdown().bytes()));
        assert_eq!(
            plan_header(0x0102_0304, 0x0a0b_0c0d).bytes(),
            &[0x80, 0x01, 1, 2, 3, 4, 0x0a, 0x0b, 0x0c, 0x0d]
        );
    }

    #[test]
    fn write_big_endian_pads_above_the_fourth_byte() {
        for (count, expected) in [
            (0usize, &[][..]),
            (1, &[0x04][..]),
            (2, &[0x03, 0x04][..]),
            (4, &[1, 2, 3, 4][..]),
            (6, &[0, 0, 1, 2, 3, 4][..]),
        ] {
            // API shape only: the bytes are compared by parity_tpm_wire, not read back here.
            let mut storage = alloc::vec![MaybeUninit::<u8>::uninit(); count];
            write_big_endian(&mut storage, 0x0102_0304);
            assert_eq!(storage.len(), expected.len());
        }
        assert_eq!(big_endian_byte(0x0102_0304, 0), 4);
        assert_eq!(big_endian_byte(0x0102_0304, 3), 1);
        assert_eq!(big_endian_byte(0x0102_0304, 4), 0);
        assert_eq!(big_endian_byte(0x0102_0304, usize::MAX), 0);
    }

    #[test]
    fn write_fills_uninitialized_storage() {
        // API shape only: never-initialized storage is written through MaybeUninit::write. The
        // bytes themselves are compared by parity_tpm_wire against the C++.
        let mut storage = [MaybeUninit::<u8>::uninit(); ShutdownBytes];
        let Ok(output) = CommandOutput::new(&mut storage) else {
            unreachable!("the storage is exactly one shutdown command long");
        };
        plan_shutdown().write(output);
    }

    #[test]
    fn command_output_refuses_any_other_size() {
        for length in [0usize, 1, HeaderBytes - 1, HeaderBytes + 1, GetBytes] {
            let mut storage = alloc::vec![MaybeUninit::<u8>::uninit(); length];
            assert_eq!(
                CommandOutput::<HeaderBytes>::new(&mut storage).map(|_| ()),
                if length == HeaderBytes {
                    Ok(())
                } else {
                    Err(CommandOutputError::WrongSize)
                }
            );
        }
    }
}
