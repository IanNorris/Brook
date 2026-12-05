#pragma once

#include <stddef.h>
#include <stdint.h>

namespace brook::install_boot {

// Shared by the loader and kernel. A null pointer with zero size denotes a
// missing file; an existing empty file is malformed. Callers must distinguish
// missing files from filesystem read failures before invoking these parsers.
inline constexpr size_t MaxConfigBytes = 1024;
inline constexpr size_t MaxLineBytes = 128;
inline constexpr size_t MaxVolumeLabel = 16; // ext2 superblock volume label
inline constexpr size_t MaxWriteAllow = 8;

enum class Status : uint8_t { Absent, Malformed, Valid };
enum class Error : uint8_t {
    None, InvalidInput, TooLarge, LineTooLong, InvalidCharacter, ExpectedAssignment,
    UnknownField, InvalidValue, DuplicateField, MissingField, ConflictingFields,
    TooManyWriteVolumes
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
    uint8_t writableCount = 0;
    PartUuid writable[MaxWriteAllow]{};
};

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

constexpr bool ParsePartition(Text value, PartUuid& uuid) {
    if (!StripPrefix(value, "partuuid:") || value.size != 36) return false;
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
            size_t eq = 0;
            while (eq < text.size && text.data[eq] != '=') ++eq;
            if (eq == text.size) return {Status::Malformed, Error::ExpectedAssignment, line};
            const Text key = Trim({text.data, eq});
            const Text value = Trim({text.data + eq + 1, text.size - eq - 1});
            if (!key.size) return {Status::Malformed, Error::ExpectedAssignment, line};
            if (const auto error = handle(key, value); error != Error::None)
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
} // namespace detail

constexpr Result ParseVolumes(const char* data, size_t size, Volumes& out) {
    out = {};
    Volumes parsed{};
    bool version = false, esp = false;
    const Result result = detail::ParseLines(data, size, [&](detail::Text key, detail::Text value) {
        using namespace detail;
        if (Is(key, "version")) return ParseVersion(value, version);
        if (Is(key, "esp")) {
            if (esp) return Error::DuplicateField;
            if (!ParsePartition(value, parsed.esp)) return Error::InvalidValue;
            esp = true;
        } else if (Is(key, "data")) {
            if (parsed.dataMatch != DataMatch::None) return Error::DuplicateField;
            if (ParsePartition(value, parsed.dataUuid)) {
                parsed.dataMatch = DataMatch::PartUuid;
            } else {
                if (!StripPrefix(value, "label:") || !value.size || value.size > MaxVolumeLabel ||
                    value.data[0] == ' ') return Error::InvalidValue;
                for (size_t i = 0; i < value.size; ++i) parsed.dataLabel[i] = value.data[i];
                parsed.dataMatch = DataMatch::Label;
            }
        } else if (Is(key, "write-allow")) {
            PartUuid uuid{};
            if (!ParsePartition(value, uuid)) return Error::InvalidValue;
            for (size_t i = 0; i < parsed.writableCount; ++i)
                if (parsed.writable[i] == uuid) return Error::DuplicateField;
            if (parsed.writableCount == MaxWriteAllow) return Error::TooManyWriteVolumes;
            parsed.writable[parsed.writableCount++] = uuid;
        } else {
            return Error::UnknownField;
        }
        if (esp && parsed.dataMatch == DataMatch::PartUuid && parsed.esp == parsed.dataUuid)
            return Error::ConflictingFields;
        return Error::None;
    });
    if (result.status != Status::Valid) return result;
    if (!version || !esp || parsed.dataMatch == DataMatch::None)
        return {Status::Malformed, Error::MissingField};
    out = parsed;
    return result;
}

constexpr Result ParseSlots(const char* data, size_t size, Slots& out) {
    out = {};
    Slots parsed{};
    bool version = false;
    const Result result = detail::ParseLines(data, size, [&](detail::Text key, detail::Text value) {
        using namespace detail;
        if (Is(key, "version")) return ParseVersion(value, version);
        Slot* field = nullptr;
        if (Is(key, "confirmed")) field = &parsed.confirmed;
        else if (Is(key, "previous")) field = &parsed.previous;
        else if (Is(key, "trial")) field = &parsed.trial;
        else return Error::UnknownField;
        if (*field != Slot::None) return Error::DuplicateField;
        *field = ParseSlot(value);
        if (!IsAB(*field)) return Error::InvalidValue;
        return Consistent(parsed) ? Error::None : Error::ConflictingFields;
    });
    if (result.status != Status::Valid) return result;
    if (!version || !detail::IsAB(parsed.confirmed))
        return {Status::Malformed, Error::MissingField};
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
