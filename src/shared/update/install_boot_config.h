#pragma once

#include <stddef.h>
#include <stdint.h>

namespace brook::install_boot {

// Shared by the loader and kernel. A null pointer with zero size denotes a
// missing file; an existing empty file is malformed. Callers must distinguish
// missing files from filesystem read failures before invoking these parsers.
inline constexpr size_t MaxConfigBytes = 4096;
inline constexpr size_t MaxLineBytes = 128;
inline constexpr size_t MaxVolumeLabel = 16; // ext2 superblock volume label
inline constexpr size_t MaxWriteAllow = 8;
inline constexpr size_t MaxAccessUuids = 8;
inline constexpr size_t MaxOperators = 2;

enum class Status : uint8_t { Absent, Malformed, Valid };
enum class Error : uint8_t {
    None, InvalidInput, TooLarge, LineTooLong, InvalidCharacter, ExpectedAssignment,
    UnknownField, InvalidValue, DuplicateField, MissingField, ConflictingFields,
    TooManyAccessVolumes, ExpectedVersion, ExpectedSection, UnknownSection,
    DuplicateSection, TooManyOperators, RestrictedSystemVolume
};
struct Result {
    Status status;
    Error error = Error::None;
    uint16_t line = 0; // 1-based, zero for file-wide or missing-field errors
};

struct PartUuid {
    uint8_t bytes[16]{}; // GPT's on-disk byte order
};
constexpr bool operator==(const PartUuid& a, const PartUuid& b) {
    for (size_t i = 0; i < sizeof(a.bytes); ++i)
        if (a.bytes[i] != b.bytes[i]) return false;
    return true;
}

enum class DataMatch : uint8_t { None, PartUuid, Label };
struct Volumes {
    PartUuid esp{};
    DataMatch dataMatch = DataMatch::None;
    PartUuid dataUuid{};
    char dataLabel[MaxVolumeLabel + 1]{};
    // Retained until the tagged access-policy handoff replaces these zero fields.
    uint8_t writableCount = 0;
    PartUuid writable[MaxWriteAllow]{};
};

enum class VolumeMode : uint8_t { None, ReadOnly, Write };
enum class VolumeTransport : uint8_t { Unknown, Internal, Removable };
struct AccessUuids {
    uint8_t count = 0;
    PartUuid uuids[MaxAccessUuids]{};
};
struct AccessPolicy {
    AccessUuids none{};
    AccessUuids readOnly{};
    AccessUuids write{};
    bool hasWrite = false;
    VolumeMode removable = VolumeMode::Write;
};
struct VolumeAccess {
    VolumeMode mode = VolumeMode::None;
    bool systemConflict = false;
};
constexpr bool Contains(const AccessUuids& list, const PartUuid& uuid) {
    for (size_t i = 0; i < list.count; ++i)
        if (list.uuids[i] == uuid) return true;
    return false;
}

// Evaluate only a uniquely resolved partition extent. The caller resolves
// system roles and also enforces the policy on whole-device aliases.
constexpr VolumeAccess DecideVolumeAccess(const AccessPolicy& policy, const PartUuid& uuid,
                                          VolumeTransport transport, bool system) {
    if (uuid == PartUuid{}) return {};
    const bool denied = Contains(policy.none, uuid);
    const bool restricted = Contains(policy.readOnly, uuid);
    if (system && (denied || restricted)) return {VolumeMode::None, true};
    if (denied) return {};
    if (transport != VolumeTransport::Internal && transport != VolumeTransport::Removable)
        return {VolumeMode::ReadOnly};
    if (system) return {VolumeMode::Write};
    if (transport == VolumeTransport::Removable) {
        if (policy.removable == VolumeMode::None) return {};
        return {restricted || policy.removable != VolumeMode::Write ?
                VolumeMode::ReadOnly : VolumeMode::Write};
    }
    return {restricted || (policy.hasWrite && !Contains(policy.write, uuid)) ?
            VolumeMode::ReadOnly : VolumeMode::Write};
}

enum class Slot : uint8_t { None, A, B, Recovery };
struct Slots {
    Slot confirmed = Slot::None;
    Slot previous = Slot::None;
    Slot trial = Slot::None;
};
struct BootOrder {
    Slot attempts[3]{};
    uint8_t count = 0;
};

enum class Scheduler : uint8_t { Eevdf = 1, Rr = 2 };
struct OperatorKey {
    uint8_t bytes[32]{};
};
constexpr bool operator==(const OperatorKey& a, const OperatorKey& b) {
    for (size_t i = 0; i < sizeof(a.bytes); ++i)
        if (a.bytes[i] != b.bytes[i]) return false;
    return true;
}

struct Config {
    Volumes volumes{};
    Slots slots{};
    Scheduler scheduler = Scheduler::Eevdf;
    uint8_t operatorCount = 0;
    OperatorKey operators[MaxOperators]{};
    AccessPolicy access{};
};

namespace detail {
struct Text {
    const char* data;
    size_t size;
};

template <size_t N>
constexpr bool Is(Text text, const char (&expected)[N]) {
    if (text.size != N - 1) return false;
    for (size_t i = 0; i < text.size; ++i)
        if (text.data[i] != expected[i]) return false;
    return true;
}

template <size_t N>
constexpr bool StripPrefix(Text& text, const char (&prefix)[N]) {
    if (text.size < N - 1 || !Is({text.data, N - 1}, prefix)) return false;
    text = {text.data + N - 1, text.size - (N - 1)};
    return true;
}

constexpr Text Trim(Text text) {
    while (text.size && text.data[0] == ' ') {
        ++text.data;
        --text.size;
    }
    while (text.size && text.data[text.size - 1] == ' ') --text.size;
    return text;
}

constexpr int Hex(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

constexpr bool ParseUuid(Text value, PartUuid& uuid) {
    if (value.size != 36) return false;
    constexpr uint8_t order[]{3, 2, 1, 0, 5, 4, 7, 6, 8, 9, 10, 11, 12, 13, 14, 15};
    PartUuid parsed{};
    size_t p = 0;
    for (size_t i = 0; i < 16; ++i) {
        if ((p == 8 || p == 13 || p == 18 || p == 23) && value.data[p++] != '-')
            return false;
        const int high = Hex(value.data[p++]);
        const int low = Hex(value.data[p++]);
        if (high < 0 || low < 0) return false;
        parsed.bytes[order[i]] = static_cast<uint8_t>((high << 4) | low);
    }
    if (parsed == PartUuid{}) return false;
    uuid = parsed;
    return true;
}

constexpr bool ParsePartition(Text value, PartUuid& uuid) {
    return StripPrefix(value, "partuuid:") && ParseUuid(value, uuid);
}

template <typename Handler>
constexpr Result ParseLines(const char* data, size_t size, Handler handle) {
    if (!data) return size ? Result{Status::Malformed, Error::InvalidInput} : Result{Status::Absent};
    if (size > MaxConfigBytes) return {Status::Malformed, Error::TooLarge};
    uint16_t line = 1;
    size_t pos = 0;
    while (pos < size) {
        const size_t start = pos;
        while (pos < size && data[pos] != '\n' && data[pos] != '\r') {
            const uint8_t c = static_cast<uint8_t>(data[pos++]);
            if (c < 0x20 || c > 0x7e) return {Status::Malformed, Error::InvalidCharacter, line};
        }
        if (pos - start > MaxLineBytes) return {Status::Malformed, Error::LineTooLong, line};
        const Text text = Trim({data + start, pos - start});
        if (pos < size && data[pos] == '\r' && (++pos == size || data[pos] != '\n'))
            return {Status::Malformed, Error::InvalidCharacter, line};
        if (pos < size) ++pos;
        if (text.size && text.data[0] != '#') {
            if (const auto error = handle(text, line); error != Error::None)
                return {Status::Malformed, error, line};
        }
        ++line;
    }
    return {Status::Valid};
}

constexpr Error ParseVersion(Text value, bool& found) {
    if (found) return Error::DuplicateField;
    if (!Is(value, "1")) return Error::InvalidValue;
    found = true;
    return Error::None;
}

constexpr Slot ParseSlot(Text value) {
    if (Is(value, "A")) return Slot::A;
    if (Is(value, "B")) return Slot::B;
    return Slot::None;
}
constexpr bool IsAB(Slot slot) { return slot == Slot::A || slot == Slot::B; }

constexpr bool Consistent(const Slots& slots) {
    return (slots.previous == Slot::None || (IsAB(slots.previous) && slots.previous != slots.confirmed)) &&
           (slots.trial == Slot::None || (IsAB(slots.trial) && slots.trial != slots.confirmed)) &&
           (slots.previous == Slot::None || slots.trial == Slot::None);
}
enum class Section : uint8_t { Volumes, Slots, Operators, Boot, Access, None };
constexpr Section ParseSection(Text text) {
    if (Is(text, "[volumes]")) return Section::Volumes;
    if (Is(text, "[slots]")) return Section::Slots;
    if (Is(text, "[operators]")) return Section::Operators;
    if (Is(text, "[boot]")) return Section::Boot;
    if (Is(text, "[access]")) return Section::Access;
    return Section::None;
}

constexpr Error VolumeField(Text key, Text value, Volumes& volumes, bool& esp) {
    if (Is(key, "esp")) {
        if (esp) return Error::DuplicateField;
        if (!ParsePartition(value, volumes.esp)) return Error::InvalidValue;
        esp = true;
    } else if (Is(key, "data")) {
        if (volumes.dataMatch != DataMatch::None) return Error::DuplicateField;
        if (ParsePartition(value, volumes.dataUuid)) {
            volumes.dataMatch = DataMatch::PartUuid;
        } else {
            if (!StripPrefix(value, "label:") || !value.size || value.size > MaxVolumeLabel ||
                value.data[0] == ' ') return Error::InvalidValue;
            for (size_t i = 0; i < value.size; ++i) volumes.dataLabel[i] = value.data[i];
            volumes.dataMatch = DataMatch::Label;
        }
    } else {
        return Error::UnknownField;
    }
    if (esp && volumes.dataMatch == DataMatch::PartUuid && volumes.esp == volumes.dataUuid)
        return Error::ConflictingFields;
    return Error::None;
}

struct AccessLines {
    uint16_t none[MaxAccessUuids]{};
    uint16_t readOnly[MaxAccessUuids]{};
    bool removable = false;
};

constexpr Error AppendAccessUuids(Text value, AccessUuids& list, uint16_t* sourceLines,
                                  uint16_t line) {
    while (value.size) {
        size_t length = 0;
        while (length < value.size && value.data[length] != ' ') ++length;
        Text token{value.data, length};
        PartUuid uuid{};
        if (!StripPrefix(token, "partuuid=") || !ParseUuid(token, uuid))
            return Error::InvalidValue;
        if (Contains(list, uuid)) return Error::DuplicateField;
        if (list.count == MaxAccessUuids) return Error::TooManyAccessVolumes;
        if (sourceLines) sourceLines[list.count] = line;
        list.uuids[list.count++] = uuid;
        value = Trim({value.data + length, value.size - length});
    }
    return Error::None;
}

constexpr Error AccessField(Text key, Text value, AccessPolicy& policy, AccessLines& lines,
                            uint16_t line) {
    if (Is(key, "none")) return AppendAccessUuids(value, policy.none, lines.none, line);
    if (Is(key, "readonly"))
        return AppendAccessUuids(value, policy.readOnly, lines.readOnly, line);
    if (Is(key, "write")) {
        policy.hasWrite = true;
        return AppendAccessUuids(value, policy.write, nullptr, line);
    }
    if (!Is(key, "removable")) return Error::UnknownField;
    if (lines.removable) return Error::DuplicateField;
    if (Is(value, "none")) policy.removable = VolumeMode::None;
    else if (Is(value, "readonly")) policy.removable = VolumeMode::ReadOnly;
    else if (Is(value, "write")) policy.removable = VolumeMode::Write;
    else return Error::InvalidValue;
    lines.removable = true;
    return Error::None;
}

constexpr uint16_t RestrictedSystemLine(const Volumes& volumes, const AccessUuids& list,
                                        const uint16_t* sourceLines) {
    for (size_t i = 0; i < list.count; ++i)
        if (list.uuids[i] == volumes.esp ||
            (volumes.dataMatch == DataMatch::PartUuid && list.uuids[i] == volumes.dataUuid))
            return sourceLines[i];
    return 0;
}

constexpr Error SlotField(Text key, Text value, Slots& slots) {
    Slot* field = nullptr;
    if (Is(key, "confirmed")) field = &slots.confirmed;
    else if (Is(key, "previous")) field = &slots.previous;
    else if (Is(key, "trial")) field = &slots.trial;
    else return Error::UnknownField;
    if (*field != Slot::None) return Error::DuplicateField;
    *field = ParseSlot(value);
    if (!IsAB(*field)) return Error::InvalidValue;
    return Consistent(slots) ? Error::None : Error::ConflictingFields;
}

constexpr Error OperatorField(Text key, Text value, Config& config) {
    if (!Is(key, "key")) return Error::UnknownField;
    OperatorKey parsed{};
    if (value.size != 2 * sizeof(parsed.bytes)) return Error::InvalidValue;
    for (size_t i = 0; i < sizeof(parsed.bytes); ++i) {
        const int high = Hex(value.data[2 * i]), low = Hex(value.data[2 * i + 1]);
        if (high < 0 || low < 0) return Error::InvalidValue;
        parsed.bytes[i] = static_cast<uint8_t>((high << 4) | low);
    }
    if (parsed == OperatorKey{}) return Error::InvalidValue;
    for (size_t i = 0; i < config.operatorCount; ++i)
        if (config.operators[i] == parsed) return Error::DuplicateField;
    if (config.operatorCount == MaxOperators) return Error::TooManyOperators;
    config.operators[config.operatorCount++] = parsed;
    return Error::None;
}

constexpr Error BootField(Text key, Text value, Config& config, bool& scheduler) {
    if (!Is(key, "scheduler")) return Error::UnknownField;
    if (scheduler) return Error::DuplicateField;
    if (Is(value, "eevdf")) config.scheduler = Scheduler::Eevdf;
    else if (Is(value, "rr")) config.scheduler = Scheduler::Rr;
    else return Error::InvalidValue;
    scheduler = true;
    return Error::None;
}
} // namespace detail

constexpr Result ParseConfig(const char* data, size_t size, Config& out) {
    out = {};
    Config parsed{};
    bool version = false, esp = false, scheduler = false;
    detail::AccessLines accessLines{};
    unsigned sections = 0;
    auto current = detail::Section::None;
    const Result result = detail::ParseLines(data, size, [&](detail::Text text, uint16_t line) {
        using namespace detail;
        if (text.data[0] == '[') {
            if (!version) return Error::ExpectedVersion;
            const auto next = ParseSection(text);
            if (next == Section::None) return Error::UnknownSection;
            const unsigned bit = 1u << static_cast<unsigned>(next);
            if (sections & bit) return Error::DuplicateSection;
            sections |= bit;
            current = next;
            return Error::None;
        }
        size_t eq = 0;
        while (eq < text.size && text.data[eq] != '=') ++eq;
        if (eq == text.size) return Error::ExpectedAssignment;
        const Text key = Trim({text.data, eq});
        const Text value = Trim({text.data + eq + 1, text.size - eq - 1});
        if (!key.size) return Error::ExpectedAssignment;
        if (Is(key, "version")) return ParseVersion(value, version);
        if (!version) return Error::ExpectedVersion;
        switch (current) {
        case Section::Volumes: return VolumeField(key, value, parsed.volumes, esp);
        case Section::Slots: return SlotField(key, value, parsed.slots);
        case Section::Operators: return OperatorField(key, value, parsed);
        case Section::Boot: return BootField(key, value, parsed, scheduler);
        case Section::Access: return AccessField(key, value, parsed.access, accessLines, line);
        case Section::None: return Error::ExpectedSection;
        }
        return Error::UnknownField;
    });
    if (result.status != Status::Valid) return result;
    if (!version || !esp || parsed.volumes.dataMatch == DataMatch::None || !detail::IsAB(parsed.slots.confirmed))
        return {Status::Malformed, Error::MissingField};
    if (const auto line = detail::RestrictedSystemLine(parsed.volumes, parsed.access.none, accessLines.none))
        return {Status::Malformed, Error::RestrictedSystemVolume, line};
    if (const auto line = detail::RestrictedSystemLine(parsed.volumes, parsed.access.readOnly, accessLines.readOnly))
        return {Status::Malformed, Error::RestrictedSystemVolume, line};
    out = parsed;
    return result;
}

// The caller must authenticate every attempted slot, including Recovery, before
// booting it. A skipped advisory trial never becomes a fallback candidate.
constexpr BootOrder ChooseBootOrder(const Slots& config, bool tryTrial) {
    BootOrder order{};
    if (detail::IsAB(config.confirmed) && detail::Consistent(config)) {
        if (tryTrial && config.trial != Slot::None)
            order.attempts[order.count++] = config.trial;
        order.attempts[order.count++] = config.confirmed;
        if (config.previous != Slot::None) order.attempts[order.count++] = config.previous;
    }
    order.attempts[order.count++] = Slot::Recovery;
    return order;
}

} // namespace brook::install_boot
