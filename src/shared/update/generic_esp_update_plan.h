#pragma once

#include "guard_slot_health.h"
#include "install_boot_config.h"

namespace brook::install_boot::esp_update {

enum class Decision : uint8_t { Refused, Publish, AlreadyConfirmed };
struct Plan {
    Decision decision = Decision::Refused;
    Slots slots{};
};

constexpr bool ValidSlots(const Slots& slots) {
    return detail::IsAB(slots.confirmed) && detail::Consistent(slots) &&
           (slots.trial != Slot::None || !slots.trialId);
}

// running is a prevalidated boot identity. The caller must authenticate the
// running bytes independently of CFG and obtain health from the exact ESP's
// validated journal, with blank banks represented by zero. A legacy trial
// without an ID can be replaced with the freshly allocated nonzero ID.
inline Plan Stage(const Slots& slots, Slot running, const GuardSlotHealth& health) {
    if (!ValidSlots(slots) || running != slots.confirmed) return {};
    uint64_t latest = slots.trialId;
    for (const auto& entry : health.slots)
        if (entry.generation > latest) latest = entry.generation;
    if (latest == ~uint64_t{0}) return {};
    const Slot target = slots.confirmed == Slot::A ? Slot::B : Slot::A;
    return {Decision::Publish, {slots.confirmed, Slot::None, target, latest + 1}};
}

// request supplies the expected zero-based A/B slot, trial ID and verified
// manifest digest. The caller authenticates the running identity before use.
inline Plan Confirm(const Slots& slots, Slot running, const GuardSlotHealth& health,
                    const BootGuardSlot& request) {
    if (!ValidSlots(slots) || request.slot >= 2 || !GuardSlotKeyValid(request)) return {};
    const Slot target = request.slot == 0 ? Slot::A : Slot::B;
    if (running != target || !GuardSlotMatches(health, request)) return {};
    const auto& entry = health.slots[request.slot];
    if (entry.profileRejected) return {};
    if (slots.confirmed == target && slots.trial == Slot::None)
        return {Decision::AlreadyConfirmed, slots};
    if (!entry.starts || slots.trial != target || slots.trialId != request.generation)
        return {};
    return {Decision::Publish, {target, slots.confirmed, Slot::None, 0}};
}

namespace rewrite_detail {

constexpr bool SlotField(detail::Text text) {
    size_t end = 0;
    while (end < text.size && text.data[end] != '=') ++end;
    if (end == text.size) return false;
    auto key = detail::Trim({text.data, end});
    return detail::Is(key, "confirmed") || detail::Is(key, "previous") ||
           detail::Is(key, "trial") || detail::Is(key, "trial-id");
}

constexpr bool SameList(const AccessUuids& left, const AccessUuids& right) {
    if (left.count != right.count) return false;
    for (unsigned i = 0; i < left.count; ++i)
        if (!(left.uuids[i] == right.uuids[i])) return false;
    return true;
}

constexpr bool SamePolicy(const Config& left, const Config& right) {
    const auto& a = left.volumes;
    const auto& b = right.volumes;
    if (!(a.esp == b.esp) || a.dataMatch != b.dataMatch || !(a.dataUuid == b.dataUuid))
        return false;
    for (size_t i = 0; i < sizeof(a.dataLabel); ++i)
        if (a.dataLabel[i] != b.dataLabel[i]) return false;
    if (left.scheduler != right.scheduler || left.operatorCount != right.operatorCount)
        return false;
    for (unsigned i = 0; i < left.operatorCount; ++i)
        if (!(left.operators[i] == right.operators[i])) return false;
    const auto& x = left.access;
    const auto& y = right.access;
    return x.hasWrite == y.hasWrite && x.removable == y.removable &&
           SameList(x.none, y.none) && SameList(x.readOnly, y.readOnly) && SameList(x.write, y.write);
}

struct Output {
    char* const bytes;
    const size_t cap;
    size_t size = 0;
    bool full = false;

    void Append(detail::Text text) {
        if (full || text.size > cap - size) {
            full = true;
            return;
        }
        for (size_t i = 0; i < text.size; ++i) bytes[size++] = text.data[i];
    }

    template<size_t N>
    void Append(const char (&text)[N]) { Append({text, N - 1}); }

    template<size_t N>
    void AppendSlot(const char (&key)[N], Slot slot, detail::Text newline) {
        Append(key);
        Append(slot == Slot::A ? "A" : "B");
        Append(newline);
    }

    void AppendTrialId(uint64_t id, detail::Text newline) {
        char digits[20];
        size_t begin = sizeof(digits);
        do {
            digits[--begin] = char('0' + id % 10);
            id /= 10;
        } while (id);
        Append("trial-id=");
        Append({digits + begin, sizeof(digits) - begin});
        Append(newline);
    }
};

} // namespace rewrite_detail

// Return zero on refusal. Scratch output may be partial in that case. No
// byte outside a slot assignment is overwritten, including comments and CRLF.
inline size_t RewriteSlots(const char* input, size_t length, const Slots& slots,
                           char* scratch, size_t capacity) {
    if (!input || !scratch || !capacity || !ValidSlots(slots) ||
        (slots.trial != Slot::None && !slots.trialId)) return 0;
    Config old{};
    if (ParseConfig(input, length, old).status != Status::Valid) return 0;
    const uintptr_t in = reinterpret_cast<uintptr_t>(input);
    const uintptr_t out = reinterpret_cast<uintptr_t>(scratch);
    if (capacity > MaxConfigBytes) capacity = MaxConfigBytes;
    if (in <= out ? out - in < length : in - out < capacity) return 0;

    rewrite_detail::Output writer{scratch, capacity};
    bool inSlots = false;
    size_t pos = 0;
    while (pos < length) {
        const size_t start = pos;
        while (pos < length && input[pos] != '\r' && input[pos] != '\n') ++pos;
        const size_t contentEnd = pos;
        if (pos < length && input[pos] == '\r') ++pos;
        if (pos < length && input[pos] == '\n') ++pos;
        const auto line = detail::Trim({input + start, contentEnd - start});
        if (line.size && line.data[0] == '[') {
            inSlots = detail::ParseSection(line) == detail::Section::Slots;
            writer.Append({input + start, pos - start});
            if (inSlots) {
                const detail::Text newline{input + contentEnd, pos - contentEnd};
                writer.AppendSlot("confirmed=", slots.confirmed, newline);
                if (slots.previous != Slot::None) writer.AppendSlot("previous=", slots.previous, newline);
                if (slots.trial != Slot::None) writer.AppendSlot("trial=", slots.trial, newline);
                if (slots.trialId) writer.AppendTrialId(slots.trialId, newline);
            }
        } else if (!inSlots || !rewrite_detail::SlotField(line)) {
            writer.Append({input + start, pos - start});
        }
    }
    Config rewritten{};
    if (writer.full || ParseConfig(scratch, writer.size, rewritten).status != Status::Valid ||
        !rewrite_detail::SamePolicy(old, rewritten) || rewritten.slots.confirmed != slots.confirmed ||
        rewritten.slots.previous != slots.previous || rewritten.slots.trial != slots.trial ||
        rewritten.slots.trialId != slots.trialId) return 0;
    return writer.size;
}

} // namespace brook::install_boot::esp_update
