#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <string_view>

#include "../../shared/update/install_boot_config.h"

using namespace brook::install_boot;
using namespace std::string_literals;

namespace {
constexpr auto Esp = "partuuid:01234567-89AB-CDEF-0123-456789ABCDEF";
constexpr auto Data = "partuuid:67b22f33-9b63-46f4-9b6c-8e2bdb19652f";
constexpr auto Key1 = "03a107bff3ce10be1d70dd18e74bc09967e4d6309ba50d5f1ddc8664125531b8";
constexpr auto Key2 = "A3a107bff3ce10be1d70dd18e74bc09967e4d6309ba50d5f1ddc8664125531b8";
constexpr PartUuid EspOnDisk{{0x67, 0x45, 0x23, 0x01, 0xab, 0x89, 0xef, 0xcd,
                             0x01, 0x23, 0x45, 0x67, 0x89, 0xab, 0xcd, 0xef}};
const auto VolumesPrefix = "version=1\n[volumes]\nesp="s + Esp + "\n";
const auto VolumesText = VolumesPrefix + "data=" + Data + "\n";
const auto Basic = VolumesText + "[slots]\nconfirmed=A\n";

void Check(std::string_view file, Config& out, Status status,
           Error error = Error::None, uint16_t line = 0) {
    const auto actual = ParseConfig(file.data(), file.size(), out);
    if (actual.status != status || actual.error != error || actual.line != line) {
        std::fprintf(stderr, "unexpected config status/error/line %u/%u/%u, expected %u/%u/%u\n",
                     unsigned(actual.status), unsigned(actual.error), unsigned(actual.line),
                     unsigned(status), unsigned(error), unsigned(line));
        std::abort();
    }
}

void VolumesConfig() {
    Config out{};
    Check(Basic, out, Status::Valid);
    assert(out.volumes.esp == EspOnDisk && out.volumes.dataMatch == DataMatch::PartUuid);
    assert(out.volumes.dataUuid != out.volumes.esp && out.volumes.writableCount == 0);
    Check("# Dell\r\n version = 1\r\n[slots]\r\nconfirmed=B\n\n[volumes]\nesp="s + Esp +
          "\ndata=label:Brook Desktop\nwrite-allow=" + Esp, out, Status::Valid);
    assert(out.volumes.esp == EspOnDisk && out.volumes.dataMatch == DataMatch::Label);
    assert(std::strcmp(out.volumes.dataLabel, "Brook Desktop") == 0);
    assert(out.volumes.writableCount == 1 && out.volumes.writable[0] == EspOnDisk);
    Check(VolumesPrefix + "data=label:1234567890123456\n[slots]\nconfirmed=A", out, Status::Valid);

    Check(VolumesPrefix, out, Status::Malformed, Error::MissingField);
    Check(VolumesText + "esp=" + Esp, out, Status::Malformed, Error::DuplicateField, 5);
    for (const auto value : {"label:", "label:12345678901234567", "label:  leading",
                             "path:/dev/sda2", "partuuid:00000000-0000-0000-0000-000000000000",
                             "partuuid:01234567_89ab-cdef-0123-456789abcdef",
                             "partuuid:01234567-89ab-cdef-0123-456789abcdeg"})
        Check(VolumesPrefix + "data=" + value, out, Status::Malformed, Error::InvalidValue, 4);
    Check(VolumesPrefix + "data=" + Esp, out, Status::Malformed, Error::ConflictingFields, 4);
    Check(VolumesText + "write-allow=label:other", out, Status::Malformed, Error::InvalidValue, 5);
    Check(VolumesText + "write-allow=" + Esp +
          "\nwrite-allow=partuuid:01234567-89ab-cdef-0123-456789abcdef", out,
          Status::Malformed, Error::DuplicateField, 6);
    auto many = VolumesText;
    for (size_t i = 0; i < MaxWriteAllow; ++i)
        many += "write-allow=partuuid:01234567-89ab-cdef-0123-456789abcde" + std::to_string(i) + "\n";
    Check(many + "[slots]\nconfirmed=A", out, Status::Valid);
    assert(out.volumes.writableCount == MaxWriteAllow);
    Check(many + "write-allow=partuuid:01234567-89ab-cdef-0123-456789abcde9", out,
          Status::Malformed, Error::TooManyWriteVolumes, 5 + MaxWriteAllow);
    assert(out.volumes.dataMatch == DataMatch::None && out.volumes.writableCount == 0);
}

void ConfigDiagnostics() {
    Config out{};
    assert(ParseConfig(nullptr, 0, out).status == Status::Absent);
    assert(ParseConfig(nullptr, 1, out).error == Error::InvalidInput);
    Check("", out, Status::Malformed, Error::MissingField);
    Check("version=1", out, Status::Malformed, Error::MissingField);
    Check("version=2", out, Status::Malformed, Error::InvalidValue, 1);
    Check("version=1\nversion=1", out, Status::Malformed, Error::DuplicateField, 2);
    Check("version=1\nconfirmed=A", out, Status::Malformed, Error::ExpectedSection, 2);
    Check("[volumes]\nversion=1", out, Status::Malformed, Error::ExpectedVersion, 1);
    Check("TARGET=KERNEL\\BROOK.ELF\nUPDATE_SLOTS=1\n", out,
          Status::Malformed, Error::ExpectedVersion, 1);
    Check(Basic + "[slots]", out, Status::Malformed, Error::DuplicateSection, 7);
    Check(Basic + "[legacy]", out, Status::Malformed, Error::UnknownSection, 7);
    Check(Basic + "allow-unsigned=1", out, Status::Malformed, Error::UnknownField, 7);
    Check(Basic + "confirmed B", out, Status::Malformed, Error::ExpectedAssignment, 7);
    Check(Basic + " =B", out, Status::Malformed, Error::ExpectedAssignment, 7);
    Check(Basic + "[boot]\t\n", out, Status::Malformed, Error::InvalidCharacter, 7);
    Check("version=1\r[slots]", out, Status::Malformed, Error::InvalidCharacter, 1);
    Check("version=1\0\n[slots]"s, out, Status::Malformed, Error::InvalidCharacter, 1);
    Check("\xef\xbb\xbfversion=1\n[slots]", out, Status::Malformed, Error::InvalidCharacter, 1);
    Check(Basic + "#" + std::string(MaxLineBytes, '.'), out, Status::Malformed, Error::LineTooLong, 7);
    Check(Basic + "#" + std::string(MaxLineBytes - 1, '.'), out, Status::Valid);
    Check(Basic + std::string(MaxConfigBytes - Basic.size(), '\n'), out, Status::Valid);
    Check(Basic + std::string(MaxConfigBytes - Basic.size() + 1, '\n'), out,
          Status::Malformed, Error::TooLarge);
}

void OperatorsAndScheduler() {
    Config out{};
    Check(Basic, out, Status::Valid);
    assert(out.operatorCount == 0 && out.scheduler == Scheduler::Eevdf);
    Check(Basic + "[operators]\n[boot]\nscheduler=eevdf", out, Status::Valid);
    assert(out.operatorCount == 0 && out.scheduler == Scheduler::Eevdf);
    Check(Basic + "[operators]\nkey=" + Key1 + "\nkey=" + Key2 + "\n[boot]\nscheduler=rr",
          out, Status::Valid);
    assert(out.operatorCount == 2 && out.scheduler == Scheduler::Rr);
    assert(out.operators[0].bytes[0] == 0x03 && out.operators[1].bytes[0] == 0xa3);
    Check(Basic + "[operators]\nkey=" + std::string(64, '0'), out, Status::Malformed, Error::InvalidValue, 8);
    Check(Basic + "[operators]\nkey=" + std::string(64, 'z'), out, Status::Malformed, Error::InvalidValue, 8);
    Check(Basic + "[operators]\nkey=abc", out, Status::Malformed, Error::InvalidValue, 8);
    Check(Basic + "[operators]\nkey=" + Key1 + "\nkey=" + Key1, out, Status::Malformed, Error::DuplicateField, 9);
    Check(Basic + "[operators]\nkey=" + Key1 + "\nkey=" + Key2 + "\nkey=" + std::string(64, '1'),
          out, Status::Malformed, Error::TooManyOperators, 10);
    Check(Basic + "[operators]\nrelease-key=" + Key1, out, Status::Malformed, Error::UnknownField, 8);
    Check(Basic + "[operators]\nkey=" + Key1 + "\n[boot]\nscheduler=unknown",
          out, Status::Malformed, Error::InvalidValue, 10);
    assert(out.operatorCount == 0 && out.operators[0] == OperatorKey{});
    Check(Basic + "[boot]\nscheduler=rr\nscheduler=eevdf", out, Status::Malformed, Error::DuplicateField, 9);
    Check(Basic + "[boot]\nscheduler=rr\n[boot]", out, Status::Malformed, Error::DuplicateSection, 9);
    Check(Basic + "[boot]\nraw=on", out, Status::Malformed, Error::UnknownField, 8);
}

void SlotPolicy() {
    auto confirm = [](const BootOrder& order, Slot first, Slot next = Slot::None, Slot last = Slot::None) {
        assert(order.count == (last != Slot::None ? 3 : next != Slot::None ? 2 : 1));
        assert(order.attempts[0] == first && order.attempts[1] == next && order.attempts[2] == last);
    };
    Config out{};
    Check(Basic + "trial=B", out, Status::Valid);
    confirm(ChooseBootOrder(out.slots, true), Slot::B, Slot::A, Slot::Recovery);
    confirm(ChooseBootOrder(out.slots, false), Slot::A, Slot::Recovery);
    Check(VolumesText + "[slots]\nprevious=A\nconfirmed=B", out, Status::Valid);
    confirm(ChooseBootOrder(out.slots, true), Slot::B, Slot::A, Slot::Recovery);
    confirm(ChooseBootOrder(out.slots, false), Slot::B, Slot::A, Slot::Recovery);
    Check(Basic + "trial=B\nprevious=B", out, Status::Malformed, Error::ConflictingFields, 8);
    Check(Basic + "previous=B\ntrial=B", out, Status::Malformed, Error::ConflictingFields, 8);
    Check(Basic + "trial=A", out, Status::Malformed, Error::ConflictingFields, 7);
    Check(Basic + "previous=A", out, Status::Malformed, Error::ConflictingFields, 7);
    Check(Basic + "trial=../B", out, Status::Malformed, Error::InvalidValue, 7);
    assert(out.slots.confirmed == Slot::None);
    confirm(ChooseBootOrder(out.slots, true), Slot::Recovery);
    confirm(ChooseBootOrder({Slot::A, Slot::B, Slot::B}, true), Slot::Recovery);
    confirm(ChooseBootOrder({Slot::Recovery, Slot::A, Slot::None}, false), Slot::Recovery);
}
} // namespace

int main() {
    VolumesConfig();
    ConfigDiagnostics();
    OperatorsAndScheduler();
    SlotPolicy();
    std::puts("install boot config: ok");
}
