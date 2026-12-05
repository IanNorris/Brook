#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <string_view>

#include "../../shared/update/install_boot_config.h"

using namespace brook::install_boot;
using namespace std::string_literals;
using namespace std::string_view_literals;

namespace {
constexpr std::string_view Esp = "partuuid:01234567-89AB-CDEF-0123-456789ABCDEF";
constexpr std::string_view Data = "partuuid:67b22f33-9b63-46f4-9b6c-8e2bdb19652f";
constexpr PartUuid EspOnDisk{{0x67, 0x45, 0x23, 0x01, 0xab, 0x89, 0xef, 0xcd,
                             0x01, 0x23, 0x45, 0x67, 0x89, 0xab, 0xcd, 0xef}};

Result VolumesFrom(std::string_view file, Volumes& out) {
    return ParseVolumes(file.data(), file.size(), out);
}
Result SlotsFrom(std::string_view file, Slots& out) {
    return ParseSlots(file.data(), file.size(), out);
}
void Check(const Result& result, Status status, Error error = Error::None, uint16_t line = 0) {
    if (result.status != status || result.error != error || result.line != line) {
        std::fprintf(stderr, "unexpected parse result status=%u error=%u line=%u, expected %u/%u/%u\n",
                     unsigned(result.status), unsigned(result.error), unsigned(result.line),
                     unsigned(status), unsigned(error), unsigned(line));
        std::abort();
    }
}

void VolumeConfig() {
    Volumes out{};
    const auto esp = "esp="s + std::string(Esp) + "\n";
    const auto prefix = "version=1\n"s + esp;
    const auto base = prefix + "data=" + std::string(Data);
    Check(VolumesFrom("# Dell\r\n  version = 1\r\n\r\n" + esp +
                      "data=label:Brook Desktop\nwrite-allow=" + std::string(Esp), out), Status::Valid);
    assert(out.esp == EspOnDisk && out.dataMatch == DataMatch::Label);
    assert(std::strcmp(out.dataLabel, "Brook Desktop") == 0);
    assert(out.writableCount == 1 && out.writable[0] == EspOnDisk);
    Check(VolumesFrom(base, out), Status::Valid);
    assert(out.dataMatch == DataMatch::PartUuid && out.dataUuid != out.esp && out.writableCount == 0);
    Check(VolumesFrom(prefix + "data=label:1234567890123456\n", out), Status::Valid);

    Check(ParseVolumes(nullptr, 0, out), Status::Absent);
    assert(out.dataMatch == DataMatch::None && out.esp == PartUuid{});
    Check(ParseVolumes(nullptr, 1, out), Status::Malformed, Error::InvalidInput);
    Check(VolumesFrom(""sv, out), Status::Malformed, Error::MissingField);
    Check(VolumesFrom(prefix, out), Status::Malformed, Error::MissingField);
    Check(VolumesFrom(base + "\nesp=" + std::string(Esp), out), Status::Malformed, Error::DuplicateField, 4);
    Check(VolumesFrom(prefix + "data=label:12345678901234567", out), Status::Malformed, Error::InvalidValue, 3);
    Check(VolumesFrom(prefix + "data=label:", out), Status::Malformed, Error::InvalidValue, 3);
    Check(VolumesFrom(prefix + "data=label:  leading", out), Status::Malformed, Error::InvalidValue, 3);
    Check(VolumesFrom(prefix + "data=label:no-inline-comment #", out), Status::Malformed, Error::InvalidValue, 3);
    Check(VolumesFrom(prefix + "data=path:/dev/sda2", out), Status::Malformed, Error::InvalidValue, 3);
    Check(VolumesFrom(prefix + "data=" + std::string(Esp), out), Status::Malformed, Error::ConflictingFields, 3);
    Check(VolumesFrom("version=1\ndata=" + std::string(Esp) + "\n" + esp, out),
          Status::Malformed, Error::ConflictingFields, 3);
    Check(VolumesFrom(prefix + "data=partuuid:00000000-0000-0000-0000-000000000000", out),
          Status::Malformed, Error::InvalidValue, 3);
    Check(VolumesFrom(prefix + "data=partuuid:01234567_89ab-cdef-0123-456789abcdef", out),
          Status::Malformed, Error::InvalidValue, 3);
    Check(VolumesFrom(prefix + "data=partuuid:01234567-89ab-cdef-0123-456789abcdeg", out),
          Status::Malformed, Error::InvalidValue, 3);
    Check(VolumesFrom(base + "\nwrite-allow=label:other", out), Status::Malformed, Error::InvalidValue, 4);
    Check(VolumesFrom(base + "\nwrite-allow=" + std::string(Esp) +
                      "\nwrite-allow=partuuid:01234567-89ab-cdef-0123-456789abcdef", out),
          Status::Malformed, Error::DuplicateField, 5);

    auto many = base;
    for (size_t i = 0; i < MaxWriteAllow; ++i)
        many += "\nwrite-allow=partuuid:01234567-89ab-cdef-0123-456789abcde" + std::to_string(i);
    Check(VolumesFrom(many, out), Status::Valid);
    assert(out.writableCount == MaxWriteAllow);
    Check(VolumesFrom(many + "\nwrite-allow=partuuid:01234567-89ab-cdef-0123-456789abcde9", out),
          Status::Malformed, Error::TooManyWriteVolumes, 4 + MaxWriteAllow);
    assert(out.dataMatch == DataMatch::None && out.writableCount == 0);
}

void ConfigDiagnostics() {
    Slots slots{};
    Check(ParseSlots(nullptr, 0, slots), Status::Absent);
    Check(SlotsFrom("", slots), Status::Malformed, Error::MissingField);
    Check(SlotsFrom("confirmed=A", slots), Status::Malformed, Error::MissingField);
    Check(SlotsFrom("version=1", slots), Status::Malformed, Error::MissingField);
    Check(SlotsFrom("version=2\nconfirmed=A", slots), Status::Malformed, Error::InvalidValue, 1);
    Check(SlotsFrom("version=1\nversion=1\nconfirmed=A", slots), Status::Malformed, Error::DuplicateField, 2);
    Check(SlotsFrom("version=1\r\n# test\r\nconfirmed=Z", slots), Status::Malformed, Error::InvalidValue, 3);
    Check(SlotsFrom("version=1\nconfirmed=a", slots), Status::Malformed, Error::InvalidValue, 2);
    Check(SlotsFrom("version=1\nconfirmed=A\nconfirmed=B", slots), Status::Malformed, Error::DuplicateField, 3);
    Check(SlotsFrom("version=1\nconfirmed=A\nkey=other", slots), Status::Malformed, Error::UnknownField, 3);
    Check(SlotsFrom("version=1\nconfirmed=A\nallow-unsigned=1", slots), Status::Malformed, Error::UnknownField, 3);
    Check(SlotsFrom("version=1\nconfirmed=A\nconfirmed B", slots), Status::Malformed, Error::ExpectedAssignment, 3);
    Check(SlotsFrom("version=1\nconfirmed=A\n =B", slots), Status::Malformed, Error::ExpectedAssignment, 3);
    Check(SlotsFrom("version=1\nconfirmed=A\t\n", slots), Status::Malformed, Error::InvalidCharacter, 2);
    Check(SlotsFrom("version=1\rconfirmed=A", slots), Status::Malformed, Error::InvalidCharacter, 1);
    Check(SlotsFrom("version=1\nconfirmed=A\r", slots), Status::Malformed, Error::InvalidCharacter, 2);
    Check(SlotsFrom("version=1\0\nconfirmed=A"s, slots), Status::Malformed, Error::InvalidCharacter, 1);
    Check(SlotsFrom("\xef\xbb\xbfversion=1\nconfirmed=A", slots), Status::Malformed, Error::InvalidCharacter, 1);
    Check(SlotsFrom("version=1\n#" + std::string(MaxLineBytes, '.') + "\nconfirmed=A", slots),
          Status::Malformed, Error::LineTooLong, 2);
    Check(SlotsFrom("version=1\n#" + std::string(MaxLineBytes - 1, '.') + "\nconfirmed=A", slots), Status::Valid);
    const std::string prefix = "version=1\nconfirmed=B\n";
    Check(SlotsFrom(prefix + std::string(MaxConfigBytes - prefix.size(), '\n'), slots), Status::Valid);
    Check(SlotsFrom(prefix + std::string(MaxConfigBytes - prefix.size() + 1, '\n'), slots),
          Status::Malformed, Error::TooLarge);
}

void SlotPolicy() {
    auto confirm = [](const BootOrder& order, Slot first, Slot next = Slot::None, Slot last = Slot::None) {
        assert(order.count == (last != Slot::None ? 3 : next != Slot::None ? 2 : 1));
        assert(order.attempts[0] == first && order.attempts[1] == next && order.attempts[2] == last);
    };
    Slots slots{};
    Check(SlotsFrom("version=1\nconfirmed=A\ntrial=B", slots), Status::Valid);
    confirm(ChooseBootOrder(slots, true), Slot::B, Slot::A, Slot::Recovery);
    confirm(ChooseBootOrder(slots, false), Slot::A, Slot::Recovery);
    Check(SlotsFrom("previous=A\nconfirmed=B\nversion=1", slots), Status::Valid);
    confirm(ChooseBootOrder(slots, true), Slot::B, Slot::A, Slot::Recovery);
    confirm(ChooseBootOrder(slots, false), Slot::B, Slot::A, Slot::Recovery);
    Check(SlotsFrom("version=1\nconfirmed=A\ntrial=B\nprevious=B", slots),
          Status::Malformed, Error::ConflictingFields, 4);
    Check(SlotsFrom("version=1\nprevious=B\nconfirmed=A\ntrial=B", slots),
          Status::Malformed, Error::ConflictingFields, 4);
    Check(SlotsFrom("version=1\ntrial=A\nconfirmed=A", slots),
          Status::Malformed, Error::ConflictingFields, 3);
    Check(SlotsFrom("version=1\nconfirmed=A\nprevious=A", slots),
          Status::Malformed, Error::ConflictingFields, 3);
    Check(SlotsFrom("version=1\nconfirmed=A\ntrial=../B", slots),
          Status::Malformed, Error::InvalidValue, 3);
    assert(slots.confirmed == Slot::None);
    confirm(ChooseBootOrder(slots, true), Slot::Recovery);
    confirm(ChooseBootOrder({Slot::A, Slot::B, Slot::B}, true), Slot::Recovery);
    confirm(ChooseBootOrder({Slot::Recovery, Slot::A, Slot::None}, false), Slot::Recovery);
}
} // namespace

int main() {
    VolumeConfig();
    ConfigDiagnostics();
    SlotPolicy();
    std::puts("install boot config: ok");
}
