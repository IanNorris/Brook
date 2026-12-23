//! Static `_S5` reader: finds the sleep-type values of the ACPI soft-off state in a firmware DSDT
//! without executing any AML. The input is untrusted firmware bytes, so every access is
//! bounds-checked, every namespace term is either understood or refuses the whole table, and
//! anything executable (a method that could define `_S5`, an unknown load-time opcode, a duplicate
//! definition) fails closed. Concepts: docs/os-concepts/acpi-machine-language-and-sleep-states.md.
//! Ported from src/kernel/src/acpi_s5_aml.h (task #46). The caller (acpi.cpp, the Dell shutdown path)
//! has already validated the table checksum and passes only the AML body.
#![forbid(unsafe_code)]

/// Longest AML body accepted (1 MiB); a DSDT is a few hundred KiB at most.
pub const MaximumTableBytes: usize = 1024 * 1024;

/// Every opcode or prefix byte the walker steps over is one byte wide: AML encodes these as one byte.
const OpcodeBytes: u32 = 1;

const ZeroOp: u8 = 0x00;
const OneOp: u8 = 0x01;
const AliasOp: u8 = 0x06;
const NameOp: u8 = 0x08;
/// Integer prefixes 0x0a (byte), 0x0b (word), 0x0c (dword) and 0x0e (qword) sit in `IntegerWidths`.
const BytePrefix: u8 = 0x0a;
const StringPrefix: u8 = 0x0d;
const ScopeOp: u8 = 0x10;
const BufferOp: u8 = 0x11;
const PackageOp: u8 = 0x12;
const VarPackageOp: u8 = 0x13;
const MethodOp: u8 = 0x14;
const ExternalOp: u8 = 0x15;
const DualNamePrefix: u8 = 0x2e;
const SingleNameSegments: u8 = 1;
const DualNameSegments: u8 = 2;
const MultiNamePrefix: u8 = 0x2f;
const ExtOpPrefix: u8 = 0x5b;
const RootChar: u8 = 0x5c;
const ParentPrefixChar: u8 = 0x5e;
const AddOp: u8 = 0x72;
const NoopOp: u8 = 0xa3;
const OnesOp: u8 = 0xff;
const NullName: u8 = 0x00;

/// Opcodes after the extended-opcode prefix 0x5b.
const MutexOp: u8 = 0x01;
const EventOp: u8 = 0x02;
const OperationRegionOp: u8 = 0x80;
const FieldOp: u8 = 0x81;
const DeviceOp: u8 = 0x82;
const ProcessorOp: u8 = 0x83;
const PowerResourceOp: u8 = 0x84;
const ThermalZoneOp: u8 = 0x85;
const IndexFieldOp: u8 = 0x86;
const BankFieldOp: u8 = 0x87;

/// Entry kinds inside a field list.
const ReservedField: u8 = 0;
const AccessField: u8 = 1;
const ConnectField: u8 = 2;
const ExtendedAccessField: u8 = 3;
const AccessFieldBytes: u32 = 3;
const ExtendedAccessFieldBytes: u32 = 4;
/// ProcID, PblkAddr, PblkLen.
const ProcessorFixedBytes: u32 = 6;
/// SystemLevel, ResourceOrder.
const PowerResourceFixedBytes: u32 = 3;
/// ObjectType and ArgumentCount.
const ExternalTypeBytes: u32 = 2;
const MethodFlagsBytes: u32 = 1;
const FieldFlagsBytes: u32 = 1;
const MutexFlagsBytes: u32 = 1;
const RegionSpaceBytes: u32 = 1;
/// How deep scopes and devices may nest, and how deep a region operand expression may recurse.
const MaxNamespaceDepth: u32 = 24;
const MaxRegionOperandDepth: u32 = 8;

/// Fields of a package length byte: the top two bits count the extra bytes, bits 4 and 5 must be
/// zero when there are extra bytes, and the low nibble (or six bits) starts the length.
const PackageMoreShift: u32 = 6;
const PackageReservedBits: u8 = 0x30;
const PackageNibbleMask: u8 = 0x0f;
const PackageSingleMask: u8 = 0x3f;
/// Extra length bytes land at bit 4, 12 and 20.
const PackageFirstExtraShift: u32 = 4;
const BitsPerByte: u32 = 8;
/// Bytes of the integer operand after each integer prefix.
const ByteWidth: u32 = 1;
const WordWidth: u32 = 2;
const DWordWidth: u32 = 4;
const QWordWidth: u32 = 8;
/// Width of the integer after each prefix from `BytePrefix` (0x0a) to `QWordPrefix` (0x0e); the slot
/// between (`StringPrefix`) is no integer.
const NotAnInteger: u32 = 0;
const IntegerWidths: [u32; 5] = [ByteWidth, WordWidth, DWordWidth, NotAnInteger, QWordWidth];

/// The name `_S5_` as four name-segment bytes, and the largest sleep type a register can hold.
const S5Name: [u8; 4] = *b"_S5_";
const MaximumSleepType: u64 = 7;
/// An `_S5` package holds at least the two sleep types.
const MinimumS5Elements: u8 = 2;

/// Names mentioned by region operands, tracked in a bitmask of this many bits.
const RegionReferenceCapacity: usize = 16;

/// Outcome of the static `_S5` search; the numbers match the C++ `AcpiS5Result`.
#[repr(i32)]
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum AcpiS5Result {
    Absent = 0,
    Found = 1,
    Unsupported = 2,
}

/// What the search found. `type_a` and `type_b` are meaningful only for `Found`; `failure_offset` is
/// the offset of the namespace term that was being read when a table was refused (zero if none);
/// `used_region_references` is true when the table needed the second, region-reference pass.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct StaticS5 {
    pub result: AcpiS5Result,
    pub type_a: u8,
    pub type_b: u8,
    pub failure_offset: u32,
    pub used_region_references: bool,
}

/// A cursor over a slice of the table. Every read checks what is left; `base` is the offset of the
/// slice's first byte in the whole table, so a failure can be reported as a table offset.
#[derive(Clone, Copy)]
struct AmlReader<'a> {
    bytes: &'a [u8],
    base: u32,
}

impl<'a> AmlReader<'a> {
    fn new(bytes: &'a [u8], base: u32) -> Self {
        AmlReader { bytes, base }
    }

    fn remaining(&self) -> usize {
        self.bytes.len()
    }

    /// Offset in the whole table of the next unread byte.
    fn offset(&self) -> u32 {
        self.base
    }

    /// The next byte without consuming it, or zero at the end (zero is `NullName`).
    fn peek(&self) -> u8 {
        self.bytes.first().copied().unwrap_or(0)
    }

    fn byte(&mut self) -> Option<u8> {
        let (&first, rest) = self.bytes.split_first()?;
        self.bytes = rest;
        self.base = self.base.wrapping_add(1);
        Some(first)
    }

    fn skip(&mut self, count: u32) -> bool {
        let Ok(count) = usize::try_from(count) else {
            return false;
        };
        let Some(rest) = self.bytes.get(count..) else {
            return false;
        };
        self.bytes = rest;
        self.base = self.base.wrapping_add(u32::try_from(count).unwrap_or(0));
        true
    }

    fn package_length(&mut self) -> Option<u32> {
        let lead = self.byte()?;
        let more = u32::from(lead) >> PackageMoreShift;
        if more != 0 && lead & PackageReservedBits != 0 {
            return None;
        }
        let mask = if more != 0 {
            PackageNibbleMask
        } else {
            PackageSingleMask
        };
        let mut length = u32::from(lead & mask);
        for index in 0..more {
            let part = self.byte()?;
            length |= u32::from(part) << (PackageFirstExtraShift + BitsPerByte * index);
        }
        Some(length)
    }

    /// Reads a package length and returns a reader over the package's payload, advancing past it.
    fn package(&mut self) -> Option<AmlReader<'a>> {
        let before = self.remaining();
        let length = usize::try_from(self.package_length()?).ok()?;
        let prefix = before - self.remaining();
        if length < prefix || length > before {
            return None;
        }
        let payload = length - prefix;
        let contents = AmlReader::new(self.bytes.get(..payload)?, self.base);
        self.skip(u32::try_from(payload).ok()?).then_some(contents)
    }

    fn integer(&mut self) -> Option<u64> {
        let opcode = self.byte()?;
        if opcode == ZeroOp || opcode == OneOp || opcode == OnesOp {
            return Some(if opcode == OnesOp {
                u64::MAX
            } else {
                u64::from(opcode)
            });
        }
        // A table lookup, not a match or an if-chain: LLVM lowers those to a jump table, and the kernel
        // object audit (check_rust_objects) cannot size a function whose jump table can re-enter
        // its own prologue.
        let width = *IntegerWidths.get(usize::from(opcode.checked_sub(BytePrefix)?))?;
        if width == NotAnInteger {
            return None;
        }
        let mut value = 0u64;
        for index in 0..width {
            value |= u64::from(self.byte()?) << (BitsPerByte * index);
        }
        Some(value)
    }
}

/// Where a name resolves: its shallowest and deepest possible depth below the root, whether it is
/// exactly the root-level `_S5_`, and its last segment packed big-endian.
#[derive(Clone, Copy, Default)]
struct AmlPath {
    min_depth: u32,
    max_depth: u32,
    root_s5: bool,
    last_segment: u32,
}

/// Reads one four-byte name segment; returns whether it is `_S5_` and the segment packed.
fn segment(aml: &mut AmlReader) -> Option<(bool, u32)> {
    let mut is_s5 = true;
    let mut packed = 0u32;
    for (index, &expected) in S5Name.iter().enumerate() {
        let part = aml.byte()?;
        let valid =
            part == b'_' || part.is_ascii_uppercase() || (index != 0 && part.is_ascii_digit());
        if !valid {
            return None;
        }
        is_s5 &= part == expected;
        packed = (packed << BitsPerByte) | u32::from(part);
    }
    Some((is_s5, packed))
}

fn name_path(aml: &mut AmlReader, scope_in: AmlPath, scope_lookup: bool) -> Option<AmlPath> {
    let mut scope = scope_in;
    let mut anchored = false;
    if aml.peek() == RootChar {
        if !aml.skip(OpcodeBytes) {
            return None;
        }
        scope = AmlPath::default();
        anchored = true;
    } else {
        while aml.peek() == ParentPrefixChar {
            if scope.min_depth == 0 || !aml.skip(OpcodeBytes) {
                return None;
            }
            scope.min_depth -= 1;
            // max_depth >= min_depth always holds, so it is non-zero here; refuse if it is not.
            scope.max_depth = scope.max_depth.checked_sub(1)?;
            scope.root_s5 = false;
            anchored = true;
        }
    }
    let mut segments = SingleNameSegments;
    match aml.peek() {
        NullName => {
            if !scope_lookup || !anchored || !aml.skip(OpcodeBytes) {
                return None;
            }
            return Some(scope);
        }
        DualNamePrefix => {
            if !aml.skip(OpcodeBytes) {
                return None;
            }
            segments = DualNameSegments;
        }
        MultiNamePrefix => {
            if !aml.skip(OpcodeBytes) {
                return None;
            }
            segments = aml.byte()?;
            if segments == 0 {
                return None;
            }
        }
        _ => {}
    }
    let mut is_s5 = false;
    let mut last_segment = 0u32;
    for _ in 0..segments {
        (is_s5, last_segment) = segment(aml)?;
    }
    // An unanchored Scope may resolve in an ancestor. Conservatively retain that range, so parent
    // prefixes cannot hide another root definition.
    let least = if scope_lookup && !anchored {
        0
    } else {
        scope.min_depth
    };
    Some(AmlPath {
        min_depth: least + u32::from(segments),
        max_depth: scope.max_depth + u32::from(segments),
        root_s5: least == 0 && segments == 1 && is_s5,
        last_segment,
    })
}

/// A data object after a name: a string, a buffer, a package, or an integer. Buffers and packages
/// need a static size or count, so this never follows an invocation.
fn data_object(aml: &mut AmlReader) -> bool {
    let opcode = aml.peek();
    if opcode == StringPrefix {
        if !aml.skip(OpcodeBytes) {
            return false;
        }
        while let Some(character) = aml.byte() {
            if character == 0 {
                return true;
            }
        }
        return false;
    }
    if opcode == BufferOp || opcode == PackageOp || opcode == VarPackageOp {
        if !aml.skip(OpcodeBytes) {
            return false;
        }
        let Some(mut body) = aml.package() else {
            return false;
        };
        return if opcode == PackageOp {
            body.byte().is_some()
        } else {
            body.integer().is_some()
        };
    }
    aml.integer().is_some()
}

/// The `_S5` package: a count of at least two, two sleep types of 0 to 7, and optionally trailing
/// integer slots that the count allows. Returns the two types.
fn s5_package(aml: &mut AmlReader) -> Option<(u8, u8)> {
    if aml.byte()? != PackageOp {
        return None;
    }
    let mut body = aml.package()?;
    let count = body.byte()?;
    if count < MinimumS5Elements {
        return None;
    }
    let first = body.integer()?;
    let second = body.integer()?;
    if first > MaximumSleepType || second > MaximumSleepType {
        return None;
    }
    // Historical firmware emits reserved trailing integer slots. Trailing uninitialized elements are
    // permitted by AML; surplus bytes are not.
    let mut index = MinimumS5Elements;
    while body.remaining() != 0 {
        if index >= count || body.integer().is_none() {
            return None;
        }
        index = index.saturating_add(1);
    }
    Some((u8::try_from(first).ok()?, u8::try_from(second).ok()?))
}

/// Names that region operands mention. A NameSeg in a TermArg could instead invoke a method and
/// consume further operands, so the table is walked a second time after collecting the names: each
/// must occur as a field and must not be declared as a method, an external or an alias target.
struct RegionReferences {
    names: [u32; RegionReferenceCapacity],
    count: usize,
    fields: u32,
    checking: bool,
}

impl RegionReferences {
    fn new() -> Self {
        RegionReferences {
            names: [0; RegionReferenceCapacity],
            count: 0,
            fields: 0,
            checking: false,
        }
    }

    fn known(&self) -> &[u32] {
        self.names.get(..self.count).unwrap_or(&[])
    }

    fn mention(&mut self, name: u32) -> bool {
        if self.known().contains(&name) {
            return true;
        }
        if self.checking || self.count == RegionReferenceCapacity {
            return false;
        }
        if let Some(slot) = self.names.get_mut(self.count) {
            *slot = name;
        }
        self.count += 1;
        true
    }

    fn may_invoke(&self, name: u32) -> bool {
        self.checking && self.known().contains(&name)
    }

    fn field(&mut self, name: u32) {
        if !self.checking {
            return;
        }
        if let Some(index) = self.known().iter().position(|&known| known == name) {
            self.fields |= 1u32 << index;
        }
    }

    fn all_fields(&self) -> bool {
        // count <= 16, so the shift cannot overflow.
        self.fields == (1u32 << self.count) - 1
    }
}

fn region_operand(aml: &mut AmlReader, refs: Option<&mut RegionReferences>, depth: u32) -> bool {
    if depth > MaxRegionOperandDepth {
        return false;
    }
    let mut literal = *aml;
    if literal.integer().is_some() {
        *aml = literal;
        return true;
    }
    let Some(references) = refs else {
        return false;
    };
    if aml.peek() == AddOp {
        // Add with a discarded result, no assignment.
        return aml.skip(OpcodeBytes)
            && region_operand(aml, Some(&mut *references), depth + 1)
            && region_operand(aml, Some(&mut *references), depth + 1)
            && aml.peek() == NullName
            && aml.skip(OpcodeBytes);
    }
    aml.peek().is_ascii_uppercase()
        && segment(aml).is_some_and(|(_, packed)| references.mention(packed))
}

fn field_list(
    field: &mut AmlReader,
    scope: AmlPath,
    mut refs: Option<&mut RegionReferences>,
) -> bool {
    while field.remaining() != 0 {
        match field.peek() {
            ReservedField => {
                if !field.skip(OpcodeBytes) || field.package_length().is_none() {
                    return false;
                }
            }
            AccessField => {
                if !field.skip(AccessFieldBytes) {
                    return false;
                }
            }
            ConnectField => {
                if !field.skip(OpcodeBytes) {
                    return false;
                }
                let valid = if field.peek() == BufferOp {
                    data_object(field)
                } else {
                    name_path(field, scope, false).is_some()
                };
                if !valid {
                    return false;
                }
            }
            ExtendedAccessField => {
                if !field.skip(ExtendedAccessFieldBytes) {
                    return false;
                }
            }
            _ => {
                let Some((is_s5, name)) = segment(field) else {
                    return false;
                };
                if (scope.min_depth == 0 && is_s5) || field.package_length().is_none() {
                    return false;
                }
                if let Some(references) = refs.as_deref_mut() {
                    references.field(name);
                }
            }
        }
    }
    true
}

/// The `_S5` search state: the last term started (as a table offset, for failure reports) and the
/// package once found.
#[derive(Default)]
struct S5State {
    term: Option<u32>,
    found: bool,
    type_a: u8,
    type_b: u8,
}

fn namespace_name_term(aml: &mut AmlReader, scope: AmlPath, s5: &mut S5State) -> bool {
    let Some(name) = name_path(aml, scope, false) else {
        return false;
    };
    if !name.root_s5 {
        return data_object(aml);
    }
    if name.min_depth != name.max_depth || s5.found {
        return false;
    }
    let Some((type_a, type_b)) = s5_package(aml) else {
        return false;
    };
    s5.type_a = type_a;
    s5.type_b = type_b;
    s5.found = true;
    true
}

fn namespace_declaration(
    aml: &mut AmlReader,
    scope: AmlPath,
    op: u8,
    refs: Option<&RegionReferences>,
) -> bool {
    let name = match op {
        AliasOp => {
            let Some(_source) = name_path(aml, scope, false) else {
                return false;
            };
            match name_path(aml, scope, false) {
                Some(name) if !name.root_s5 => name,
                _ => return false,
            }
        }
        MethodOp => {
            // A method body is executable bytecode and is skipped as a package.
            let Some(mut body) = aml.package() else {
                return false;
            };
            match name_path(&mut body, scope, false) {
                Some(name) if !name.root_s5 && body.skip(MethodFlagsBytes) => name,
                _ => return false,
            }
        }
        ExternalOp => match name_path(aml, scope, false) {
            Some(name) if aml.skip(ExternalTypeBytes) => name,
            _ => return false,
        },
        _ => return false,
    };
    !refs.is_some_and(|references| references.may_invoke(name.last_segment))
}

fn read_namespace_container<'a>(
    aml: &mut AmlReader<'a>,
    scope: AmlPath,
    op: u8,
) -> Option<(AmlReader<'a>, AmlPath)> {
    let mut body = aml.package()?;
    let name = name_path(&mut body, scope, op == ScopeOp)?;
    if name.root_s5 {
        return None;
    }
    let fixed_bytes = match op {
        ProcessorOp => ProcessorFixedBytes,
        PowerResourceOp => PowerResourceFixedBytes,
        _ => 0,
    };
    (fixed_bytes == 0 || body.skip(fixed_bytes)).then_some((body, name))
}

fn namespace_field_term(
    aml: &mut AmlReader,
    scope: AmlPath,
    op: u8,
    refs: Option<&mut RegionReferences>,
) -> bool {
    let Some(mut body) = aml.package() else {
        return false;
    };
    name_path(&mut body, scope, false).is_some()
        && (op == FieldOp || name_path(&mut body, scope, false).is_some())
        && (op != BankFieldOp || body.integer().is_some())
        && body.skip(FieldFlagsBytes)
        && field_list(&mut body, scope, refs)
}

fn namespace_extended_term(
    aml: &mut AmlReader,
    scope: AmlPath,
    op: u8,
    mut refs: Option<&mut RegionReferences>,
) -> bool {
    match op {
        MutexOp | EventOp => {
            name_path(aml, scope, false).is_some_and(|name| !name.root_s5)
                && (op != MutexOp || aml.skip(MutexFlagsBytes))
        }
        OperationRegionOp => {
            name_path(aml, scope, false).is_some_and(|name| !name.root_s5)
                && aml.skip(RegionSpaceBytes)
                && region_operand(aml, refs.as_deref_mut(), 0)
                && region_operand(aml, refs.as_deref_mut(), 0)
        }
        FieldOp | IndexFieldOp | BankFieldOp => namespace_field_term(aml, scope, op, refs),
        _ => false,
    }
}

fn namespace_terms(
    mut aml: AmlReader,
    scope: AmlPath,
    level: u32,
    s5: &mut S5State,
    mut refs: Option<&mut RegionReferences>,
) -> bool {
    if level > MaxNamespaceDepth {
        return false;
    }
    while aml.remaining() != 0 {
        s5.term = Some(aml.offset());
        let Some(mut op) = aml.byte() else {
            return false;
        };
        match op {
            AliasOp | MethodOp | ExternalOp => {
                if !namespace_declaration(&mut aml, scope, op, refs.as_deref()) {
                    return false;
                }
            }
            NameOp => {
                if !namespace_name_term(&mut aml, scope, s5) {
                    return false;
                }
            }
            ScopeOp | ExtOpPrefix => {
                if op == ExtOpPrefix {
                    let Some(extended) = aml.byte() else {
                        return false;
                    };
                    op = extended;
                    if !matches!(op, DeviceOp | ProcessorOp | PowerResourceOp | ThermalZoneOp) {
                        if !namespace_extended_term(&mut aml, scope, op, refs.as_deref_mut()) {
                            return false;
                        }
                        continue;
                    }
                }
                // Finish parsing the container before recursing so a helper frame does not
                // accumulate at each namespace level.
                let Some((body, name)) = read_namespace_container(&mut aml, scope, op) else {
                    return false;
                };
                if !namespace_terms(body, name, level + 1, s5, refs.as_deref_mut()) {
                    return false;
                }
            }
            NoopOp => {}
            // Unknown load-time terms can create or change namespace objects.
            _ => return false,
        }
    }
    true
}

/// One walk over the whole table with fresh `_S5` state.
fn walk(aml: &[u8], refs: Option<&mut RegionReferences>) -> (bool, S5State) {
    let mut s5 = S5State::default();
    let ok = namespace_terms(AmlReader::new(aml, 0), AmlPath::default(), 0, &mut s5, refs);
    (ok, s5)
}

/// Resolves only a literal root `_S5` package in `aml`, the AML body of the DSDT (`None` is a
/// missing table and is unsupported). With `use_region_references`, region operands may name
/// fields declared elsewhere, which triggers the second checking pass. Executable definitions,
/// unsupported load-time syntax, malformed namespace terms and duplicate definitions fail closed.
pub fn read_static_s5(aml: Option<&[u8]>, use_region_references: bool) -> StaticS5 {
    let mut outcome = StaticS5 {
        result: AcpiS5Result::Unsupported,
        type_a: 0,
        type_b: 0,
        failure_offset: 0,
        used_region_references: false,
    };
    let Some(aml) = aml.filter(|bytes| bytes.len() <= MaximumTableBytes) else {
        return outcome;
    };
    let mut references = RegionReferences::new();
    let (read_ok, mut s5) = walk(aml, use_region_references.then_some(&mut references));
    let refuse = |outcome: StaticS5, s5: &S5State| StaticS5 {
        failure_offset: s5.term.unwrap_or(0),
        ..outcome
    };
    if !read_ok {
        return refuse(outcome, &s5);
    }
    if references.count != 0 {
        references.checking = true;
        let (checked_ok, checked) = walk(aml, Some(&mut references));
        s5 = checked;
        if !checked_ok || !references.all_fields() {
            return refuse(outcome, &s5);
        }
        outcome.used_region_references = true;
    }
    if !s5.found {
        outcome.result = AcpiS5Result::Absent;
        return outcome;
    }
    outcome.result = AcpiS5Result::Found;
    outcome.type_a = s5.type_a;
    outcome.type_b = s5.type_b;
    outcome
}

#[cfg(test)]
mod tests {
    use super::*;

    fn with_package(prefix: &[u8], body: &[u8]) -> Vec<u8> {
        let mut bytes = prefix.to_vec();
        if body.len() < 63 {
            bytes.push((body.len() + 1) as u8);
        } else {
            let length = body.len() + 2;
            bytes.push(0x40 | (length & 0xf) as u8);
            bytes.push((length >> 4) as u8);
        }
        bytes.extend_from_slice(body);
        bytes
    }

    fn join(parts: &[&[u8]]) -> Vec<u8> {
        parts.concat()
    }

    fn s5() -> Vec<u8> {
        with_package(
            &[0x08, b'_', b'S', b'5', b'_', 0x12],
            &[4, 0x0a, 5, 0x0b, 7, 0, 0, 0],
        )
    }

    fn read(aml: &[u8]) -> StaticS5 {
        read_static_s5(Some(aml), false)
    }

    fn reader(bytes: &[u8]) -> AmlReader<'_> {
        AmlReader::new(bytes, 0)
    }

    #[test]
    fn reader_peek_byte_skip_and_offset() {
        let mut aml = reader(&[1, 2, 3]);
        assert_eq!((aml.peek(), aml.remaining(), aml.offset()), (1, 3, 0));
        assert_eq!(aml.byte(), Some(1));
        assert!(aml.skip(1));
        assert_eq!(aml.offset(), 2);
        assert!(!aml.skip(2));
        assert_eq!(aml.byte(), Some(3));
        assert_eq!((aml.byte(), aml.peek()), (None, 0));
        assert!(aml.skip(0));
    }

    #[test]
    fn package_lengths_of_every_width() {
        for (bytes, expected) in [
            (vec![0x05u8], Some(5u32)),
            (vec![0x3f], Some(0x3f)),
            (vec![0x45, 0x01], Some(0x15)),
            (vec![0x85, 0x01, 0x02], Some(0x2015)),
            (vec![0xc5, 0x01, 0x02, 0x03], Some(0x30_2015)),
            (vec![0x55, 0x01], None),
            (vec![0x45], None),
            (vec![], None),
        ] {
            assert_eq!(reader(&bytes).package_length(), expected, "{bytes:?}");
        }
    }

    #[test]
    fn package_returns_the_payload_and_checks_its_length() {
        let bytes = [0x03, 0xaa, 0xbb, 0xcc];
        let mut aml = reader(&bytes);
        let body = aml.package();
        assert_eq!(body.map(|b| (b.remaining(), b.offset())), Some((2, 1)));
        assert_eq!(aml.remaining(), 1);
        for bad in [&[0x00u8][..], &[0x05, 1][..], &[0x02][..], &[][..]] {
            assert!(reader(bad).package().is_none(), "{bad:?}");
        }
    }

    #[test]
    fn integers_of_every_width() {
        for (bytes, expected) in [
            (vec![0x00u8], Some(0u64)),
            (vec![0x01], Some(1)),
            (vec![0xff], Some(u64::MAX)),
            (vec![0x0a, 5], Some(5)),
            (vec![0x0b, 0x34, 0x12], Some(0x1234)),
            (vec![0x0c, 0x78, 0x56, 0x34, 0x12], Some(0x1234_5678)),
            (
                vec![0x0e, 1, 2, 3, 4, 5, 6, 7, 8],
                Some(0x0807_0605_0403_0201),
            ),
            (vec![0x0b, 1], None),
            (vec![0x02], None),
            (vec![], None),
        ] {
            assert_eq!(reader(&bytes).integer(), expected, "{bytes:?}");
        }
    }

    #[test]
    fn segments_accept_only_name_characters() {
        assert_eq!(segment(&mut reader(b"_S5_")), Some((true, 0x5f53_355f)));
        assert_eq!(segment(&mut reader(b"ABC1")).map(|s| s.0), Some(false));
        assert!(segment(&mut reader(b"1ABC")).is_none());
        assert!(segment(&mut reader(b"ABc1")).is_none());
        assert!(segment(&mut reader(b"AB")).is_none());
    }

    #[test]
    fn name_paths_resolve_prefixes() {
        let root = AmlPath::default();
        let path = |bytes: &[u8], scope: AmlPath, lookup: bool| {
            name_path(&mut reader(bytes), scope, lookup)
        };
        let single = path(b"_S5_", root, false);
        assert!(single.is_some_and(|p| p.root_s5 && p.min_depth == 1 && p.max_depth == 1));
        assert!(
            path(
                b"\\_S5_",
                AmlPath {
                    min_depth: 2,
                    max_depth: 2,
                    ..root
                },
                false
            )
            .is_some_and(|p| p.root_s5)
        );
        assert!(path(b"ABCD", root, false).is_some_and(|p| !p.root_s5));
        assert!(path(b".ABCDEFGH", root, false).is_some_and(|p| p.min_depth == 2));
        assert!(path(b"/\x03ABCDEFGHIJKL", root, false).is_some_and(|p| p.min_depth == 3));
        assert!(path(b"/\x00", root, false).is_none());
        // A parent prefix needs a parent; it leaves the root-S5 flag off.
        assert!(path(b"^_S5_", root, false).is_none());
        let deep = AmlPath {
            min_depth: 2,
            max_depth: 2,
            ..root
        };
        assert!(path(b"^_S5_", deep, false).is_some_and(|p| !p.root_s5 && p.min_depth == 2));
        // A NullName names the scope itself, only for an anchored Scope.
        assert!(path(b"\\\0", root, true).is_some());
        assert!(path(b"\\\0", root, false).is_none());
        assert!(path(b"\0", root, true).is_none());
        // An unanchored Scope lookup may resolve in an ancestor.
        assert!(path(b"_S5_", deep, true).is_some_and(|p| p.root_s5));
        assert!(path(b"_S5_", deep, false).is_some_and(|p| !p.root_s5));
        assert!(path(b"", root, false).is_none());
    }

    #[test]
    fn data_objects() {
        let ok = |bytes: &[u8]| data_object(&mut reader(bytes));
        assert!(ok(&[0x0d, b't', 0]));
        assert!(!ok(&[0x0d, b't']));
        assert!(ok(&[0x00]) && ok(&[0x0a, 1]) && ok(&[0xff]));
        assert!(!ok(&[0x02]));
        assert!(ok(&with_package(&[0x12], &[2, 0x0a, 1])));
        assert!(ok(&with_package(&[0x13], &[0x0a, 2])));
        assert!(ok(&with_package(&[0x11], &[0x0a, 2, 0xaa])));
        assert!(!ok(&with_package(&[0x11], &[0x02])));
        assert!(!ok(&[0x12]));
    }

    #[test]
    fn s5_packages() {
        let package = |body: &[u8]| s5_package(&mut reader(&with_package(&[0x12], body)));
        assert_eq!(package(&[2, 0, 1]), Some((0, 1)));
        assert_eq!(package(&[4, 0, 1]), Some((0, 1)));
        assert_eq!(
            package(&[2, 0x0c, 3, 0, 0, 0, 0x0e, 6, 0, 0, 0, 0, 0, 0, 0]),
            Some((3, 6))
        );
        assert_eq!(package(&[3, 0, 1, 0xff]), Some((0, 1)));
        assert_eq!(package(&[1, 0, 0]), None);
        assert_eq!(package(&[2, 0x0a, 8, 1]), None);
        assert_eq!(package(&[2, 0, 1, 0, 0]), None);
        assert_eq!(package(&[2, b'N', b'A', b'M', b'E', 1]), None);
        assert!(s5_package(&mut reader(&[0x13])).is_none());
    }

    #[test]
    fn region_references_track_names_and_fields() {
        let mut refs = RegionReferences::new();
        assert!(refs.all_fields());
        assert!(refs.mention(1) && refs.mention(1) && refs.mention(2));
        assert!(!refs.all_fields());
        refs.field(1);
        assert!(!refs.all_fields());
        refs.checking = true;
        refs.field(2);
        refs.field(3);
        refs.field(1);
        assert!(refs.all_fields());
        assert!(refs.may_invoke(1) && !refs.may_invoke(3));
        assert!(!refs.mention(3));
        let mut full = RegionReferences::new();
        for name in 0..16 {
            assert!(full.mention(name));
        }
        assert!(!full.mention(99));
        assert!(!full.may_invoke(0));
    }

    #[test]
    fn region_operands_are_integers_adds_or_names() {
        let mut refs = RegionReferences::new();
        let operand = |bytes: &[u8], refs: Option<&mut RegionReferences>| {
            region_operand(&mut reader(bytes), refs, 0)
        };
        assert!(operand(&[0x0a, 4], None));
        assert!(!operand(b"ADDR", None));
        assert!(operand(b"ADDR", Some(&mut refs)));
        assert!(operand(
            &join(&[&[0x72], b"ADDR", &[0x0a, 4, 0]]),
            Some(&mut refs)
        ));
        assert!(!operand(
            &join(&[&[0x72], b"ADDR", &[0x0a, 4, 1]]),
            Some(&mut refs)
        ));
        assert!(!operand(b"addr", Some(&mut refs)));
        let mut nested = vec![0x72u8; 10];
        nested.extend_from_slice(&[0x0a, 1]);
        assert!(!operand(&nested, Some(&mut refs)));
    }

    #[test]
    fn field_lists() {
        let scope = AmlPath::default();
        let fields = |bytes: &[u8]| field_list(&mut reader(bytes), scope, None);
        assert!(fields(&[]));
        assert!(fields(&join(&[b"FLD0", &[8]])));
        assert!(fields(&[0, 8, 1, 0, 0, 2, 0x11, 3, 0, 0, 3, 0, 0, 0]));
        assert!(!fields(&join(&[b"_S5_", &[8]])));
        assert!(!fields(&[1, 0]));
        assert!(!fields(&[0]));
        let mut refs = RegionReferences::new();
        refs.checking = true;
        refs.mention_for_test();
        let mut list = reader(b"ADDR\x08");
        assert!(field_list(&mut list, scope, Some(&mut refs)));
    }

    impl RegionReferences {
        fn mention_for_test(&mut self) {
            self.checking = false;
            self.mention(0x4144_4452);
            self.checking = true;
        }
    }

    #[test]
    fn the_basic_tables() {
        let package = s5();
        assert_eq!(read(&[]).result, AcpiS5Result::Absent);
        let found = read(&package);
        assert_eq!(
            (found.result, found.type_a, found.type_b),
            (AcpiS5Result::Found, 5, 7)
        );
        let absolute = join(&[&[0x08, 0x5c], &package[1..]]);
        assert_eq!(read(&absolute).result, AcpiS5Result::Found);
        let scoped = with_package(&[0x10], &join(&[&[0x5c, 0], &package]));
        assert_eq!(read(&scoped).result, AcpiS5Result::Found);
        let device = with_package(&[0x5b, 0x82], &join(&[b"DEV0", &package]));
        assert_eq!(read(&device).result, AcpiS5Result::Absent);
        assert_eq!(
            read(&join(&[&package, &package])).result,
            AcpiS5Result::Unsupported
        );
        assert_eq!(
            read_static_s5(None, false).result,
            AcpiS5Result::Unsupported
        );
    }

    #[test]
    fn every_prefix_of_a_table_is_refused_or_complete() {
        let package = s5();
        for length in 1..package.len() {
            assert_eq!(
                read(&package[..length]).result,
                AcpiS5Result::Unsupported,
                "{length}"
            );
        }
    }

    #[test]
    fn unsupported_terms_report_where_they_start() {
        let unsupported = with_package(&[0x10], &join(&[&[0x5c, 0], &s5(), &[0xa0, 2, 1]]));
        let outcome = read(&unsupported);
        assert_eq!(outcome.result, AcpiS5Result::Unsupported);
        assert_eq!(outcome.failure_offset as usize, unsupported.len() - 3);
        assert_eq!(unsupported[outcome.failure_offset as usize], 0xa0);
    }

    #[test]
    fn methods_externals_and_aliases() {
        let method = with_package(&[0x14], &[b'_', b'S', b'5', b'_', 0, 0xa4, 0]);
        assert_eq!(read(&method).result, AcpiS5Result::Unsupported);
        assert_eq!(
            read(&[0x06, b'A', b'B', b'C', b'D', b'_', b'S', b'5', b'_']).result,
            AcpiS5Result::Unsupported
        );
        let other = with_package(&[0x14], &[b'M', b'T', b'H', b'D', 0]);
        assert_eq!(read(&other).result, AcpiS5Result::Absent);
        assert_eq!(
            read(&join(&[&[0x15], b"EXT0", &[0, 0]])).result,
            AcpiS5Result::Absent
        );
    }

    #[test]
    fn nesting_depth_is_limited() {
        let mut table = s5();
        for _ in 0..25 {
            table = with_package(&[0x10], &join(&[&[0x5c, 0], &table]));
        }
        assert_eq!(read(&table).result, AcpiS5Result::Unsupported);
    }

    #[test]
    fn region_operands_need_the_second_pass() {
        let region = join(&[&[0x5b, 0x80], b"REG1", &[0], b"ADDR", b"LEN0"]);
        let field = |names: &[&[u8]]| {
            let mut body = b"REG1\0".to_vec();
            for name in names {
                body.extend_from_slice(name);
                body.push(8);
            }
            with_package(&[0x5b, 0x81], &body)
        };
        let both = join(&[&region, &field(&[b"ADDR", b"LEN0"]), &s5()]);
        assert_eq!(read(&both).result, AcpiS5Result::Unsupported);
        let outcome = read_static_s5(Some(&both), true);
        assert_eq!(outcome.result, AcpiS5Result::Found);
        assert!(outcome.used_region_references);
        let missing = join(&[&region, &field(&[b"ADDR"]), &s5()]);
        assert_eq!(
            read_static_s5(Some(&missing), true).result,
            AcpiS5Result::Unsupported
        );
        let invoked = join(&[
            &region,
            &field(&[b"ADDR", b"LEN0"]),
            &with_package(&[0x14], &join(&[b"ADDR", &[0]])),
            &s5(),
        ]);
        assert_eq!(
            read_static_s5(Some(&invoked), true).result,
            AcpiS5Result::Unsupported
        );
        let unrelated = join(&[
            &region,
            &field(&[b"ADDR", b"LEN0"]),
            &with_package(&[0x14], &join(&[b"MTH1", &[0]])),
        ]);
        let found_none = read_static_s5(Some(&unrelated), true);
        assert_eq!(
            (found_none.result, found_none.used_region_references),
            (AcpiS5Result::Absent, true)
        );
    }

    #[test]
    fn containers_and_extended_terms() {
        let scope = |op: &[u8], fixed: &[u8]| with_package(op, &join(&[b"NAM0", fixed, &s5()]));
        assert_eq!(
            read(&scope(&[0x5b, 0x83], &[0; 6])).result,
            AcpiS5Result::Absent
        );
        assert_eq!(
            read(&scope(&[0x5b, 0x84], &[0; 3])).result,
            AcpiS5Result::Absent
        );
        assert_eq!(
            read(&scope(&[0x5b, 0x85], &[])).result,
            AcpiS5Result::Absent
        );
        assert_eq!(
            read(&join(&[&[0x5b, 1], b"MTX0", &[0]])).result,
            AcpiS5Result::Absent
        );
        assert_eq!(
            read(&join(&[&[0x5b, 2], b"EVT0"])).result,
            AcpiS5Result::Absent
        );
        assert_eq!(read(&[0x5b, 0x99]).result, AcpiS5Result::Unsupported);
        assert_eq!(read(&[0xa3, 0xa3]).result, AcpiS5Result::Absent);
        assert_eq!(read(&[0x42]).result, AcpiS5Result::Unsupported);
        assert_eq!(
            read(&join(&[&[0x5b, 0x86], &[0x0a], b"X"])).result,
            AcpiS5Result::Unsupported
        );
    }

    #[test]
    fn the_size_limit() {
        let noops = vec![NoopOp; MaximumTableBytes];
        assert_eq!(read(&noops).result, AcpiS5Result::Absent);
        let too_big = vec![NoopOp; MaximumTableBytes + 1];
        assert_eq!(read(&too_big).result, AcpiS5Result::Unsupported);
    }

    /// The `_S5` package of `s5()` under the name `path`, which may carry prefixes.
    fn definition_named(path: &[u8]) -> Vec<u8> {
        join(&[&[NameOp], path, &s5()[1 + S5Name.len()..]])
    }

    #[test]
    fn only_a_single_segment_at_the_root_is_the_shutdown_object() {
        // `ABCD._S5_` is a child of ABCD, although its last segment matches.
        let child = definition_named(b".ABCD_S5_");
        assert_eq!(read(&child).result, AcpiS5Result::Absent);
        assert_eq!(read(&join(&[&child, &s5()])).result, AcpiS5Result::Found);
    }

    #[test]
    fn parent_prefixes_cannot_climb_out_of_an_ambiguous_scope() {
        // Scope (DEV1) inside DEV0 may be DEV0.DEV1 or \DEV1, so its depth is one or two. One parent
        // prefix leaves the depth unknown; two would climb past the root in one of the readings.
        for path in [&b"^_S5_"[..], b"^^_S5_", b"^^^_S5_"] {
            let scope = with_package(&[ScopeOp], &join(&[b"DEV1", &definition_named(path)]));
            let device = with_package(&[ExtOpPrefix, DeviceOp], &join(&[b"DEV0", &scope]));
            assert_eq!(read(&device).result, AcpiS5Result::Unsupported, "{path:?}");
        }
    }

    #[test]
    fn each_sleep_type_stops_at_seven() {
        let types = |first: u8, second: u8| {
            let package = with_package(&[PackageOp], &[2, BytePrefix, first, BytePrefix, second]);
            read(&join(&[&[NameOp], b"_S5_", &package])).result
        };
        assert_eq!(types(7, 7), AcpiS5Result::Found);
        assert_eq!(types(8, 7), AcpiS5Result::Unsupported);
        assert_eq!(types(7, 8), AcpiS5Result::Unsupported);
    }

    #[test]
    fn nothing_but_a_package_may_take_the_shutdown_name() {
        for table in [
            with_package(&[ExtOpPrefix, DeviceOp], b"_S5_"),
            with_package(&[ExtOpPrefix, ThermalZoneOp], b"_S5_"),
            join(&[&[ExtOpPrefix, MutexOp], b"_S5_", &[0]]),
            join(&[&[ExtOpPrefix, EventOp], b"_S5_"]),
            join(&[&[ExtOpPrefix, OperationRegionOp], b"_S5_", &[0, 0, 1]]),
        ] {
            assert_eq!(read(&table).result, AcpiS5Result::Unsupported, "{table:?}");
        }
    }

    #[test]
    fn terms_cut_short_inside_their_package_are_refused() {
        for table in [
            // A package object with no element count.
            join(&[&[NameOp], b"OBJ0", &with_package(&[PackageOp], &[])]),
            // A method with no flags byte.
            with_package(&[MethodOp], b"MTHD"),
            // Processor and PowerResource, one byte short of their fixed fields. The bytes they do
            // have are no-ops, which would pass if the walker took them for terms.
            with_package(&[ExtOpPrefix, ProcessorOp], &join(&[b"CPU0", &[NoopOp; 5]])),
            with_package(
                &[ExtOpPrefix, PowerResourceOp],
                &join(&[b"PWR0", &[NoopOp; 2]]),
            ),
        ] {
            assert_eq!(read(&table).result, AcpiS5Result::Unsupported, "{table:?}");
        }
    }

    #[test]
    fn a_region_operand_name_starts_with_a_letter() {
        // A leading underscore is a reserved name, which firmware may define as a method.
        let mut refs = RegionReferences::new();
        assert!(!region_operand(&mut reader(b"_ADR"), Some(&mut refs), 0));
        assert_eq!(refs.count, 0);
    }
}
