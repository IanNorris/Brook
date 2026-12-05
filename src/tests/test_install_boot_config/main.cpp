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
    assert(!(out.volumes.dataUuid == out.volumes.esp));
    Check("# Dell\r\n version = 1\r\n[slots]\r\nconfirmed=B\n\n[volumes]\nesp="s + Esp +
          "\ndata=label:Brook Desktop", out, Status::Valid);
    assert(out.volumes.esp == EspOnDisk && out.volumes.dataMatch == DataMatch::Label);
    assert(std::strcmp(out.volumes.dataLabel, "Brook Desktop") == 0);
    Check(VolumesPrefix + "data=label:1234567890123456\n[slots]\nconfirmed=A", out, Status::Valid);

    Check(VolumesPrefix, out, Status::Malformed, Error::MissingField);
    Check(VolumesText + "esp=" + Esp, out, Status::Malformed, Error::DuplicateField, 5);
    for (const auto value : {"label:", "label:12345678901234567", "label:  leading",
                             "path:/dev/sda2", "partuuid:00000000-0000-0000-0000-000000000000",
                             "partuuid:01234567_89ab-cdef-0123-456789abcdef",
                             "partuuid:01234567-89ab-cdef-0123-456789abcdeg"})
        Check(VolumesPrefix + "data=" + value, out, Status::Malformed, Error::InvalidValue, 4);
    Check(VolumesPrefix + "data=" + Esp, out, Status::Malformed, Error::ConflictingFields, 4);
    Check(VolumesText + "write-allow=" + Esp, out, Status::Malformed, Error::UnknownField, 5);
    assert(out.volumes.dataMatch == DataMatch::None);
}

void AccessConfig() {
    const auto a = "partuuid=11234567-89ab-cdef-0123-456789abcdef"s;
    const auto b = "partuuid=21234567-89ab-cdef-0123-456789abcdef"s;
    const auto c = "partuuid=31234567-89ab-cdef-0123-456789abcdef"s;
    auto uuid = [](const std::string& token) {
        PartUuid out{};
        assert(detail::ParseUuid({token.data() + 9, token.size() - 9}, out));
        return out;
    };
    auto check = [&](std::string text, Config& out, Status expected = Status::Valid,
                     Error error = Error::None, uint16_t line = 0) {
        Check(Basic + "[access]\n" + text, out, expected, error, line);
    };
    Config out{};
    auto expect = [&](const std::string& token, VolumeTransport transport, VolumeMode mode,
                      bool system = false, bool conflict = false) {
        const auto answer = DecideVolumeAccess(out.access, uuid(token), transport, system);
        assert(answer.mode == mode && answer.systemConflict == conflict);
    };
    Check(Basic, out, Status::Valid);
    expect(a, VolumeTransport::Internal, VolumeMode::Write);
    expect(a, VolumeTransport::Removable, VolumeMode::Write);
    expect(a, VolumeTransport::Unknown, VolumeMode::ReadOnly);
    assert(DecideVolumeAccess(out.access, {}, VolumeTransport::Internal, true).mode == VolumeMode::None);

    check("write=\n", out);
    assert(out.access.hasWrite && out.access.write.count == 0);
    expect(a, VolumeTransport::Internal, VolumeMode::ReadOnly);
    expect(a, VolumeTransport::Removable, VolumeMode::Write);

    check("none=" + a + "\nreadonly=" + a + "  " + b + "\nwrite=" + a + " " + b +
          "\nwrite=" + c + "\nremovable=readonly\n", out);
    assert(out.access.write.count == 3);
    expect(a, VolumeTransport::Internal, VolumeMode::None);
    expect(b, VolumeTransport::Internal, VolumeMode::ReadOnly);
    expect(c, VolumeTransport::Internal, VolumeMode::Write);
    expect(a, VolumeTransport::Removable, VolumeMode::None);
    expect(c, VolumeTransport::Removable, VolumeMode::ReadOnly);
    expect(c, VolumeTransport::Unknown, VolumeMode::ReadOnly);
    expect(a, VolumeTransport::Internal, VolumeMode::None, true, true);
    expect(b, VolumeTransport::Removable, VolumeMode::None, true, true);
    expect(c, VolumeTransport::Removable, VolumeMode::Write, true);
    expect(c, VolumeTransport::Unknown, VolumeMode::ReadOnly, true);
    assert(DecideVolumeAccess(out.access, out.volumes.esp, VolumeTransport::Removable, true).mode == VolumeMode::Write);
    assert(DecideVolumeAccess(out.access, out.volumes.dataUuid, VolumeTransport::Internal, true).mode == VolumeMode::Write);

    check("readonly=" + b + "\nwrite=" + c + "\nremovable=none\n", out);
    expect(a, VolumeTransport::Internal, VolumeMode::ReadOnly);
    expect(b, VolumeTransport::Removable, VolumeMode::None);
    expect(c, VolumeTransport::Removable, VolumeMode::None);
    expect(c, VolumeTransport::Removable, VolumeMode::Write, true);
    check("readonly=" + b + "\nremovable=write\n", out);
    expect(a, VolumeTransport::Internal, VolumeMode::Write);
    expect(b, VolumeTransport::Removable, VolumeMode::ReadOnly);

    check("readonly=partuuid=01234567-89AB-CDEF-0123-456789ABCDEF", out,
          Status::Malformed, Error::RestrictedSystemVolume, 8);
    assert(out.volumes.dataMatch == DataMatch::None && !out.access.hasWrite);
    Check("version=1\n[access]\nnone=partuuid=67b22f33-9b63-46f4-9b6c-8e2bdb19652f\n" +
          Basic.substr(sizeof("version=1\n") - 1), out, Status::Malformed, Error::RestrictedSystemVolume, 3);
    Check(VolumesPrefix + "data=label:Brook Desktop\n[slots]\nconfirmed=A\n[access]\nnone=" + a,
          out, Status::Valid);
    expect(a, VolumeTransport::Internal, VolumeMode::None, true, true);

    check("write=partuuid:11234567-89ab-cdef-0123-456789abcdef", out,
          Status::Malformed, Error::InvalidValue, 8);
    check("none=partuuid=00000000-0000-0000-0000-000000000000", out,
          Status::Malformed, Error::InvalidValue, 8);
    check("readonly=" + a + " " + a, out, Status::Malformed, Error::DuplicateField, 8);
    check("readonly=" + a + "\nreadonly=" + a, out, Status::Malformed, Error::DuplicateField, 9);
    check("removable=readonly\nremovable=write", out, Status::Malformed, Error::DuplicateField, 9);
    check("removable=auto", out, Status::Malformed, Error::InvalidValue, 8);
    check("write-allow=" + a, out, Status::Malformed, Error::UnknownField, 8);
    std::string many;
    for (size_t i = 0; i < MaxAccessUuids; ++i)
        many += "write=partuuid=11234567-89ab-cdef-0123-456789abcde" + std::to_string(i) + "\n";
    check(many, out);
    assert(out.access.write.count == MaxAccessUuids);
    check(many + "write=partuuid=11234567-89ab-cdef-0123-456789abcde9", out,
          Status::Malformed, Error::TooManyAccessVolumes, 8 + MaxAccessUuids);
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
    assert(!out.slots.trialId);
    Check(Basic + "trial-id=18446744073709551615\ntrial=B", out, Status::Valid);
    assert(out.slots.trialId == ~uint64_t{0});
    Check(Basic + "trial-id=1", out, Status::Malformed, Error::ConflictingFields, 7);
    Check(Basic + "trial-id=0\ntrial=B", out, Status::Malformed, Error::InvalidValue, 7);
    Check(Basic + "trial-id=01\ntrial=B", out, Status::Malformed, Error::InvalidValue, 7);
    Check(Basic + "trial-id=18446744073709551616\ntrial=B", out, Status::Malformed, Error::InvalidValue, 7);
    Check(Basic + "trial-id=1\ntrial-id=2\ntrial=B", out, Status::Malformed, Error::DuplicateField, 8);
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
    AccessConfig();
    ConfigDiagnostics();
    OperatorsAndScheduler();
    SlotPolicy();
    std::puts("install boot config: ok");
}
