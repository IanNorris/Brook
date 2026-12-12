#include "../../shared/update/install_recovery_storage.h"

#include <cassert>
#include <cstdio>
#include <cstring>

using namespace brook;
using namespace brook::install_boot;

namespace {
constexpr uint64_t Epoch = 23;
constexpr uint64_t Sector = 512;
constexpr uintptr_t Boot = 11, Usb = 22, Unknown = 33;
constexpr uintptr_t Owner = 123;
constexpr uint64_t Token = 9;
constexpr PartUuid Id(uint8_t x) { return {{x}}; }

struct Fixture {
    GptDiskCandidate disks[3]{
        {Boot, 1200, 34, 1100, Sector, VolumeTransport::Internal},
        {Usb, 1200, 34, 1100, Sector, VolumeTransport::Removable},
        {Unknown, 1200, 34, 1100, Sector, VolumeTransport::Unknown},
    };
    GptPartitionCandidate parts[5]{
        {Boot, 1, 128, 100, Id(1), EfiSystemType, VolumeFilesystem::Fat, "EFI"},
        {Boot, 2, 228, 200, Id(2), Id(20), VolumeFilesystem::Ext2, "DATA"},
        {Boot, 3, 428, 100, Id(3), Id(21), VolumeFilesystem::Other, "Backup"},
        {Usb, 1, 128, 150, Id(4), Id(22), VolumeFilesystem::Fat, "Evidence"},
        {Unknown, 1, 128, 100, Id(5), Id(23), VolumeFilesystem::Other, "Unknown"},
    };
    InstallEspAnchor esp{Boot, Id(1), 128, 100, Sector, 1};
    Config config{};
    RecoveryVolumeAdmission result{};

    Fixture()
    {
        const char* text =
            "version=1\n[volumes]\n"
            "esp=partuuid:00000001-0000-0000-0000-000000000000\n"
            "data=partuuid:00000002-0000-0000-0000-000000000000\n"
            "[slots]\nconfirmed=A\n";
        assert(ParseConfig(text, std::strlen(text), config).status == Status::Valid);
    }

    ResolveError Prepare(const Config* cfg = nullptr, const CheckedRecoveryData* data = nullptr,
                         uint64_t epoch = Epoch)
    {
        return result.Prepare(epoch, esp, cfg, data, disks, 3, parts, 5);
    }

    RecoveryPartitionPin Pin(size_t i, uint64_t epoch = Epoch) const
    {
        const auto& part = parts[i];
        return {{epoch, part.parent, part.entry}, part.uuid,
                {part.first * Sector, part.blocks * Sector}};
    }

    ActiveRecoveryWriteLease Lease(size_t i, RecoveryWritePurpose purpose, uint64_t epoch = Epoch) const
    {
        return {{Owner, Token, purpose}, Pin(i, epoch)};
    }

    RecoveryWriteResult Write(const ActiveRecoveryWriteLease& lease, uint64_t offset = 0, uint64_t bytes = 1) const
    {
        return result.CheckWrite(lease.target.alias, offset, bytes, lease.holder, &lease);
    }
};

void ReadOnlyBaselineAndConfigRepair()
{
    Fixture f;
    // No normal config was published. ESP config repair is independently
    // anchored, and selecting an ext2 partition is not automatic permission.
    assert(f.Prepare() == ResolveError::None);
    assert(f.result.Esp() && f.result.EspStatus() == ResolveError::None);
    assert(!f.result.RepairData());
    for (size_t i = 0; i < 5; ++i) {
        const auto p = f.Pin(i);
        assert(f.result.Partition(i)->mode == VolumeMode::ReadOnly);
        assert(f.result.CheckRead(p.alias, 0, 1) == SpanResult::Eligible);
        assert(f.result.CheckRead({Epoch, p.alias.parent, 0}, p.bytes.start, 1) == SpanResult::Eligible);
        assert(f.result.CheckWrite(p.alias, 0, 1) == RecoveryWriteResult::ReadOnly);
    }
    auto editor = f.Lease(0, RecoveryWritePurpose::ConfigRepair);
    assert(f.Write(editor, 3, 8) == RecoveryWriteResult::Eligible);
    assert(f.Write(editor, 100 * Sector - 1, 2) == RecoveryWriteResult::BadSpan);
    assert(f.Write(editor, 0, 0) == RecoveryWriteResult::BadSpan);
    assert(f.result.CheckWrite({Epoch, Boot, 0}, 128 * Sector, 1, editor.holder, &editor) ==
           RecoveryWriteResult::ReadOnly);
    assert(f.result.CheckWrite(editor.target.alias, 0, 1, editor.holder) == RecoveryWriteResult::LeaseMismatch);
    auto wrongOwner = editor.holder;
    ++wrongOwner.owner;
    assert(f.result.CheckWrite(editor.target.alias, 0, 1, wrongOwner, &editor) ==
           RecoveryWriteResult::LeaseMismatch);
    wrongOwner = editor.holder;
    ++wrongOwner.lease;
    assert(f.result.CheckWrite(editor.target.alias, 0, 1, wrongOwner, &editor) ==
           RecoveryWriteResult::LeaseMismatch);
    wrongOwner = editor.holder;
    wrongOwner.purpose = RecoveryWritePurpose::DataRepair;
    assert(f.result.CheckWrite(editor.target.alias, 0, 1, wrongOwner, &editor) ==
           RecoveryWriteResult::WrongOperation);
    ++editor.target.bytes.start;
    assert(f.Write(editor) == RecoveryWriteResult::LeaseMismatch);
    assert(f.Write(f.Lease(2, RecoveryWritePurpose::ConfigRepair)) == RecoveryWriteResult::RoleDenied);
}

void CheckedDataAndLeaseLoss()
{
    Fixture f;
    auto repair = f.Lease(1, RecoveryWritePurpose::DataRepair);
    assert(f.Prepare(&f.config) == ResolveError::None);
    assert(!f.result.RepairData());
    assert(f.Write(repair) == RecoveryWriteResult::RoleDenied);

    CheckedRecoveryData checked{f.Pin(1), RecoveryDataSelection::Configured};
    assert(f.Prepare(nullptr, &checked) == ResolveError::None);
    assert(!f.result.RepairData());
    assert(f.Write(repair) == RecoveryWriteResult::RoleDenied);

    // An explicitly attended checked pin remains a separate route when
    // local config can't be used.
    const char* invalid = "version=broken\n";
    Config rejected{};
    assert(ParseConfig(invalid, std::strlen(invalid), rejected).status == Status::Malformed);
    checked.selection = RecoveryDataSelection::IndependentlyAttended;
    assert(f.Prepare(nullptr, &checked) == ResolveError::None);
    assert(f.result.RepairData());
    assert(f.Write(repair) == RecoveryWriteResult::Eligible);

    checked.selection = RecoveryDataSelection::Configured;
    assert(f.Prepare(&f.config, &checked) == ResolveError::None);
    assert(f.Write(repair) == RecoveryWriteResult::Eligible);
    assert(f.result.CheckWrite(repair.target.alias, 0, 1, repair.holder) == RecoveryWriteResult::LeaseMismatch);
    assert(f.result.CheckWrite({Epoch, Boot, 0}, 228 * Sector, 1, repair.holder, &repair) ==
           RecoveryWriteResult::ReadOnly);
    assert(f.Write(repair, 200 * Sector - 1, 2) == RecoveryWriteResult::BadSpan);
    assert(f.Write(f.Lease(2, RecoveryWritePurpose::DataRepair)) == RecoveryWriteResult::RoleDenied);

    // A live lease for a second checked ext2 volume is still foreign when
    // usable config uniquely resolves a different data partition.
    f.parts[2].filesystem = VolumeFilesystem::Ext2;
    const CheckedRecoveryData foreign{f.Pin(2), RecoveryDataSelection::IndependentlyAttended};
    assert(f.Prepare(&f.config, &foreign) == ResolveError::None);
    assert(!f.result.RepairData());
    assert(f.Write(f.Lease(2, RecoveryWritePurpose::DataRepair)) == RecoveryWriteResult::RoleDenied);

    f.config.access.readOnly = {1, {Id(2)}};
    assert(f.Prepare(&f.config, &checked) == ResolveError::None);
    assert(!f.result.RepairData() && f.Write(repair) == RecoveryWriteResult::RoleDenied);
    f.config.access.readOnly = {};
    f.parts[1].filesystem = VolumeFilesystem::Other;
    assert(f.Prepare(&f.config, &checked) == ResolveError::None);
    assert(!f.result.RepairData());
    f.parts[1].filesystem = VolumeFilesystem::Ext2;
    checked.pin.alias.generation = Epoch + 1;
    assert(f.Prepare(&f.config, &checked, Epoch + 1) == ResolveError::None);
    assert(f.result.RepairData());
    assert(f.Write(repair) == RecoveryWriteResult::BadSpan);
    auto fresh = f.Pin(1, Epoch + 1);
    assert(f.result.CheckWrite(fresh.alias, 0, 1, repair.holder, &repair) == RecoveryWriteResult::LeaseMismatch);
}

void ForeignAndEvidencePolicy()
{
    Fixture f;
    assert(f.Prepare(&f.config) == ResolveError::None);
    auto evidence = f.Lease(3, RecoveryWritePurpose::EvidenceExport);
    assert(f.Write(evidence) == RecoveryWriteResult::Eligible);
    assert(f.Write(f.Lease(2, RecoveryWritePurpose::EvidenceExport)) == RecoveryWriteResult::RoleDenied);
    assert(f.Write(f.Lease(4, RecoveryWritePurpose::EvidenceExport)) == RecoveryWriteResult::RoleDenied);
    assert(f.result.CheckWrite({Epoch, Usb, 0}, 128 * Sector, 1, evidence.holder, &evidence) ==
           RecoveryWriteResult::ReadOnly);
    assert(f.result.CheckRead({Epoch, Boot, 0}, 428 * Sector - 1, 2) == SpanResult::CrossBoundary);

    // Normal policy may mention a writable foreign disk. It cannot grant
    // ordinary recovery writes or broaden the evidence operation.
    f.config.access.hasWrite = true;
    f.config.access.write = {1, {Id(3)}};
    f.config.access.none = {1, {Id(3)}};
    f.config.access.readOnly = {1, {Id(4)}};
    assert(f.Prepare(&f.config) == ResolveError::None);
    assert(f.result.CheckRead(f.Pin(2).alias, 0, 1) == SpanResult::Denied);
    assert(f.result.CheckRead({Epoch, Boot, 0}, 428 * Sector, 1) == SpanResult::Denied);
    assert(f.result.CheckRead(evidence.target.alias, 0, 1) == SpanResult::Eligible);
    assert(f.Write(evidence) == RecoveryWriteResult::RoleDenied);

    f.config.access.none = {1, {Id(4)}};
    f.config.access.readOnly = {};
    assert(f.Prepare(&f.config) == ResolveError::None);
    assert(f.Write(evidence) == RecoveryWriteResult::BadSpan);
    f.config.access.none = {};
    f.config.access.removable = VolumeMode::ReadOnly;
    assert(f.Prepare(&f.config) == ResolveError::None);
    assert(f.Write(evidence) == RecoveryWriteResult::RoleDenied);
    f.config.access.removable = VolumeMode::None;
    assert(f.Prepare(&f.config) == ResolveError::None);
    assert(f.result.CheckRead(evidence.target.alias, 0, 1) == SpanResult::Denied);

    f.config.access.removable = VolumeMode::Write;
    f.parts[3].filesystem = VolumeFilesystem::Ext2;
    f.config.volumes.dataUuid = Id(4);
    assert(f.Prepare(&f.config) == ResolveError::None);
    assert(f.Write(evidence) == RecoveryWriteResult::RoleDenied);
}

void WithholdWhenTheAnchorIsUnproved()
{
    Fixture f;
    // Only an exact-geometry clone exists at the kernel boundary.
    f.parts[0].parent = Usb;
    f.parts[3].entry = 5;
    f.parts[3].first = 300;
    assert(f.Prepare() == ResolveError::None);
    assert(f.result.EspStatus() == ResolveError::BadEspAnchor && !f.result.Esp());
    assert(f.result.PartitionCount() == 5);
    assert(f.result.CheckRead(f.Pin(0).alias, 0, 1) == SpanResult::Eligible);
    assert(f.Write(f.Lease(0, RecoveryWritePurpose::ConfigRepair)) == RecoveryWriteResult::RoleDenied);
    assert(f.Write(f.Lease(3, RecoveryWritePurpose::EvidenceExport)) == RecoveryWriteResult::RoleDenied);
    f.parts[0].parent = Boot;
    f.disks[0].transport = VolumeTransport::Unknown;
    assert(f.Prepare() == ResolveError::None);
    assert(f.Write(f.Lease(0, RecoveryWritePurpose::ConfigRepair)) == RecoveryWriteResult::RoleDenied);

    f.disks[0].transport = VolumeTransport::Internal;
    f.parts[3].uuid = Id(1);
    assert(f.Prepare() == ResolveError::DuplicateUuid);
    assert(!f.result.PartitionCount() && !f.result.Esp() && !f.result.RepairData());
    assert(f.result.CheckRead(f.Pin(0).alias, 0, 1) == SpanResult::Stale);
}
} // namespace

int main()
{
    ReadOnlyBaselineAndConfigRepair();
    CheckedDataAndLeaseLoss();
    ForeignAndEvidencePolicy();
    WithholdWhenTheAnchorIsUnproved();
    std::puts("generic recovery storage admission: ok");
}
