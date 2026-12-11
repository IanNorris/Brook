#include <cassert>
#include <cstdio>
#include <string>
#include <string_view>

#include "../../shared/update/generic_esp_update_plan.h"

using namespace brook;
using namespace brook::install_boot;
using namespace brook::install_boot::esp_update;
using namespace std::string_literals;

namespace {

BootGuardSlot Attempt(unsigned slot, uint64_t generation) {
    BootGuardSlot result{};
    result.slot = slot;
    result.generation = generation;
    result.selectorDigest[0] = 0x42;
    result.selectorDigest[31] = 0x80;
    return result;
}

void CheckStage() {
    GuardSlotHealth journal{};
    auto plan = Stage({Slot::A}, Slot::A, journal);
    assert(plan.decision == Decision::Publish);
    assert(plan.slots.confirmed == Slot::A && plan.slots.trial == Slot::B &&
           plan.slots.previous == Slot::None && plan.slots.trialId == 1);
    assert(Stage({Slot::A}, Slot::B, journal).decision == Decision::Refused);
    assert(Stage({Slot::A}, Slot::Recovery, journal).decision == Decision::Refused);
    assert(Stage({Slot::Recovery}, Slot::Recovery, journal).decision == Decision::Refused);
    assert(Stage({Slot::A, Slot::None, Slot::A, 20}, Slot::A, journal).decision == Decision::Refused);

    assert(GuardSlotStart(journal, Attempt(0, 11)));
    assert(GuardSlotStart(journal, Attempt(1, 9)));
    plan = Stage({Slot::B, Slot::A}, Slot::B, journal);
    assert(plan.decision == Decision::Publish);
    assert(plan.slots.confirmed == Slot::B && plan.slots.trial == Slot::A &&
           plan.slots.previous == Slot::None && plan.slots.trialId == 12);
    plan = Stage({Slot::B, Slot::None, Slot::A, 14}, Slot::B, journal);
    assert(plan.slots.trialId == 15);
    plan = Stage({Slot::A, Slot::None, Slot::B}, Slot::A, journal);
    assert(plan.decision == Decision::Publish && plan.slots.trialId == 12);
    assert(GuardSlotStart(journal, Attempt(1, UINT64_MAX)));
    assert(Stage({Slot::A}, Slot::A, journal).decision == Decision::Refused);
}

void CheckConfirm() {
    const Slots trial{Slot::A, Slot::None, Slot::B, 17};
    GuardSlotHealth journal{};
    auto request = Attempt(1, 17);
    assert(Confirm(trial, Slot::B, journal, request).decision == Decision::Refused);
    assert(GuardSlotStart(journal, request));
    assert(Confirm(trial, Slot::A, journal, request).decision == Decision::Refused);
    assert(Confirm(trial, Slot::Recovery, journal, request).decision == Decision::Refused);
    assert(Confirm(trial, Slot::B, journal, Attempt(1, 18)).decision == Decision::Refused);
    assert(Confirm({Slot::A, Slot::None, Slot::B}, Slot::B, journal, request).decision == Decision::Refused);
    assert(Confirm(trial, Slot::B, journal, Attempt(2, 17)).decision == Decision::Refused);
    auto mismatch = request;
    mismatch.selectorDigest[0] ^= 1;
    assert(Confirm(trial, Slot::B, journal, mismatch).decision == Decision::Refused);
    journal.slots[1].profileRejected = true;
    assert(Confirm(trial, Slot::B, journal, request).decision == Decision::Refused);
    journal.slots[1].profileRejected = false;

    auto plan = Confirm(trial, Slot::B, journal, request);
    assert(plan.decision == Decision::Publish);
    assert(plan.slots.confirmed == Slot::B && plan.slots.previous == Slot::A &&
           plan.slots.trial == Slot::None && plan.slots.trialId == 0);
    assert(Confirm(plan.slots, Slot::B, journal, request).decision == Decision::AlreadyConfirmed);
    assert(Confirm(plan.slots, Slot::B, journal, mismatch).decision == Decision::Refused);
    assert(Confirm(plan.slots, Slot::Recovery, journal, request).decision == Decision::Refused);
}

void CheckRewrite() {
    const auto prefix =
        "# pinned recovery metadata\r\n version = 1\n[volumes]\r\n"
        "esp=partuuid:01234567-89ab-cdef-0123-456789abcdef\r\n"
        "data=label:Brook Desktop\n  [slots]  \r\n"s;
    const auto comments = "\n\r\n # retain above and below the old slot lines \n\r\n"s;
    const auto suffix =
        "[operators]\nkey=03a107bff3ce10be1d70dd18e74bc09967e4d6309ba50d5f1ddc8664125531b8\r\n"
        "[access]\r\nreadonly=partuuid=11234567-89ab-cdef-0123-456789abcdef\n"
        "[boot]\r\nscheduler=rr"s;
    const auto input = prefix + "\n\r\n previous = B \r\n"
        " # retain above and below the old slot lines \n confirmed = A \n\r\n" + suffix;
    char output[MaxConfigBytes];
    const Slots stage{Slot::A, Slot::None, Slot::B, UINT64_MAX};
    size_t size = RewriteSlots(input.data(), input.size(), stage, output, sizeof(output));
    assert(size);
    const auto expected = prefix + "confirmed=A\r\ntrial=B\r\ntrial-id=18446744073709551615\r\n" +
        comments + suffix;
    assert(std::string_view(output, size) == expected);
    assert(!RewriteSlots(input.data(), input.size(), stage, output, size - 1));
    assert(RewriteSlots(input.data(), input.size(), stage, output, size) == size);
    const auto confirmed = prefix + "confirmed=B\r\nprevious=A\r\n" + comments + suffix;
    const Slots confirm{Slot::B, Slot::A};
    size = RewriteSlots(expected.data(), expected.size(), confirm, output, sizeof(output));
    assert(std::string_view(output, size) == confirmed);

    auto malformed = input + "\n[slots]\nconfirmed=A\n";
    assert(!RewriteSlots(malformed.data(), malformed.size(), stage, output, sizeof(output)));
    auto overlap = input;
    assert(!RewriteSlots(overlap.data(), overlap.size(), stage, overlap.data() + 1, overlap.size() - 1));
    assert(!RewriteSlots(input.data(), input.size(), {Slot::Recovery}, output, sizeof(output)));
    const auto legacy = prefix + "confirmed=A\r\ntrial=B\r\n" + suffix;
    Config legacyConfig{};
    assert(ParseConfig(legacy.data(), legacy.size(), legacyConfig).status == Status::Valid);
    assert(legacyConfig.slots.trial == Slot::B && !legacyConfig.slots.trialId);
    assert(!RewriteSlots(legacy.data(), legacy.size(), legacyConfig.slots, output, sizeof(output)));
    assert(RewriteSlots(legacy.data(), legacy.size(), stage, output, sizeof(output)));
    size = RewriteSlots(prefix.data(), prefix.size(), stage, output, sizeof(output));
    assert(!size); // An incomplete file cannot have its boot policy changed.
}

} // namespace

int main() {
    CheckStage();
    CheckConfirm();
    CheckRewrite();
    std::puts("GENERIC_ESP_UPDATE_PLAN_PASS");
}
