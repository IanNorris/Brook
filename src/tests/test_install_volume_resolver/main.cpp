#include "../../shared/update/install_volume_resolver.h"

#include <cassert>
#include <cstdio>

using namespace brook;
using namespace brook::install_boot;

namespace {
constexpr uintptr_t BootParent = 11;
constexpr uintptr_t RemovableParent = 22;
constexpr uintptr_t UnknownParent = 33;
constexpr uint64_t Epoch = 42;
constexpr uint64_t Sector = 512;
constexpr PartUuid Id(uint8_t x) { return PartUuid{{x}}; }

struct Fixture {
    GptDiskCandidate disks[3]{
        {BootParent, 2000, 34, 1900, Sector, VolumeTransport::Internal},
        {RemovableParent, 1500, 34, 1400, Sector, VolumeTransport::Removable},
        {UnknownParent, 1000, 34, 900, Sector, VolumeTransport::Unknown}
    };
    GptPartitionCandidate parts[6]{
        {BootParent, 1, 128, 100, Id(1), EfiSystemType, VolumeFilesystem::Fat, "EFI"},
        {BootParent, 2, 228, 300, Id(2), Id(30), VolumeFilesystem::Ext2, "DATA"},
        {BootParent, 3, 528, 100, Id(3), Id(31), VolumeFilesystem::Other, "Windows"},
        {BootParent, 4, 700, 100, Id(4), Id(32), VolumeFilesystem::Other, "Backup"},
        {RemovableParent, 1, 128, 140, Id(5), Id(33), VolumeFilesystem::Fat, "External"},
        {UnknownParent, 1, 100, 100, Id(6), Id(34), VolumeFilesystem::Other, "Unknown"},
    };
    BootInstallVolumes boot{};
    AccessPolicy access{};
    VolumeResolution result{};

    Fixture()
    {
        boot.version = BootInstallVolumesVersion;
        boot.size = sizeof(boot);
        boot.flags = BootInstallVolumesEspAnchor;
        boot.espStartLba = parts[0].first;
        boot.espSectors = parts[0].blocks;
        boot.espBlockSize = Sector;
        boot.espPartitionNumber = 1;
        boot.espPartUuid[0] = 1;
        boot.dataMatch = BootInstallDataMatch::PartUuid;
        boot.dataPartUuid[0] = 2;
    }

    void Label(const char* label)
    {
        boot.dataMatch = BootInstallDataMatch::Label;
        boot.dataPartUuid[0] = 0;
        for (size_t i = 0; label[i]; ++i)
            boot.dataLabel[i] = label[i];
    }

    ResolveError Resolve(uint64_t generation = Epoch, uintptr_t parent = BootParent)
    {
        return result.Resolve(boot, access, generation, parent, disks, 3, parts, 6);
    }

    SpanResult Span(uintptr_t parent, uint32_t part, uint64_t byte, uint64_t size, SpanOperation op)
    {
        return result.CheckSpan({Epoch, parent, part}, byte, size, op);
    }
};

void CheckRolesAndAnchors()
{
    Fixture f;
    assert(f.Resolve() == ResolveError::None);
    assert(f.result.PartitionCount() == 6 && f.result.Partition(6) == nullptr);
    assert(f.result.Esp()->uuid == Id(1));
    assert(f.result.Data()->uuid == Id(2));
    assert(f.result.Esp()->bytes.start == 128 * Sector);
    assert(f.result.Data()->bytes.length == 300 * Sector);
    assert(f.result.Data()->alias.generation == Epoch && f.result.Data()->alias.parent == BootParent);

    // Sole exact-geometry candidate with the right UUID, on a different
    // disk. Resolve must not infer the loaded parent from that candidate.
    f.parts[0].parent = RemovableParent;
    f.parts[4].first = 300;
    f.parts[4].entry = 5;
    assert(f.Resolve() == ResolveError::BadEspAnchor);
    assert(!f.result.PartitionCount() && !f.result.Esp() && !f.result.Data());
    assert(f.Span(BootParent, 0, 128 * Sector, 1, SpanOperation::Read) == SpanResult::Stale);
    assert(f.Resolve(Epoch, 0) == ResolveError::BadInventory);
    f.parts[0].parent = BootParent;
    f.parts[0].first = 127;
    assert(f.Resolve() == ResolveError::BadEspAnchor);
    f.parts[0].first = 128;
    f.parts[0].entry = 5;
    assert(f.Resolve() == ResolveError::BadEspAnchor);
    f.parts[0].entry = 1;
    f.parts[0].type = Id(40);
    assert(f.Resolve() == ResolveError::BadEspAnchor);
    f.parts[0].type = EfiSystemType;
    f.parts[0].filesystem = VolumeFilesystem::Ext2;
    assert(f.Resolve() == ResolveError::BadEspAnchor);
    f.parts[0].filesystem = VolumeFilesystem::Fat;
    f.parts[0].uuid = Id(7);
    assert(f.Resolve() == ResolveError::MissingEsp);
    f.parts[0].uuid = Id(1);
    f.parts[1].uuid = Id(8);
    assert(f.Resolve() == ResolveError::MissingData);
    f.parts[1].uuid = Id(2);
    f.parts[1].filesystem = VolumeFilesystem::Other;
    assert(f.Resolve() == ResolveError::DataNotExt2);
    f.parts[1].filesystem = VolumeFilesystem::Ext2;
    f.parts[1].type = EfiSystemType;
    assert(f.Resolve() == ResolveError::DataNotExt2);

    Fixture f4;
    f4.disks[0].blockSize = 4096;
    assert(f4.Resolve() == ResolveError::BadEspAnchor);
    f4.boot.espBlockSize = 4096;
    assert(f4.Resolve() == ResolveError::None);
    assert(f4.result.Data()->bytes.start == 228 * 4096);

    Fixture split;
    split.parts[1].parent = RemovableParent;
    split.parts[1].first = 300;
    assert(split.Resolve() == ResolveError::None);
    assert(split.result.Esp()->alias.parent == BootParent);
    assert(split.result.Data()->alias.parent == RemovableParent);
    split.disks[1].transport = VolumeTransport::Unknown;
    assert(split.Resolve() == ResolveError::SystemAccessConflict);
}

void CheckUniqueLabels()
{
    Fixture f;
    f.Label("DATA");
    assert(f.Resolve() == ResolveError::None);
    assert(f.result.Data()->uuid == Id(2));
    f.parts[4].label[0] = '\0';
    assert(f.Resolve() == ResolveError::InvalidPartition); // not a canonical text field
    f.parts[4] = {RemovableParent, 1, 128, 140, Id(5), Id(33),
                  VolumeFilesystem::Fat, "DATA"};
    assert(f.Resolve() == ResolveError::AmbiguousDataLabel); // FAT on another bus still duplicates it
    f.parts[4] = {RemovableParent, 1, 128, 140, Id(5), Id(33),
                  VolumeFilesystem::Fat, "data"};
    assert(f.Resolve() == ResolveError::None);
    f.parts[4] = {RemovableParent, 1, 128, 140, Id(5), Id(33), VolumeFilesystem::Unprobed};
    assert(f.Resolve() == ResolveError::UnresolvedDataLabel);
    f.parts[4].filesystem = VolumeFilesystem::Other;
    assert(f.Resolve() == ResolveError::None);
    f.parts[1].filesystem = VolumeFilesystem::Other;
    assert(f.Resolve() == ResolveError::DataNotExt2);
    f.parts[1].filesystem = VolumeFilesystem::Ext2;
    f.access.readOnly = {1, {Id(2)}};
    assert(f.Resolve() == ResolveError::SystemAccessConflict); // selected by filesystem label
    f.access.readOnly = {};
    f.access.none = {1, {Id(1)}};
    assert(f.Resolve() == ResolveError::SystemAccessConflict);
}

void CheckSpanPolicies()
{
    Fixture f;
    assert(f.Resolve() == ResolveError::None);
    constexpr auto Read = SpanOperation::Read;
    constexpr auto Write = SpanOperation::Write;
    assert(f.Span(BootParent, 3, 0, 1, Write) == SpanResult::Eligible);
    assert(f.Span(BootParent, 0, 528 * Sector, 1, Write) == SpanResult::Eligible);
    assert(f.Span(RemovableParent, 0, 128 * Sector, 1, Write) == SpanResult::Eligible);
    assert(f.Span(UnknownParent, 1, 0, 1, Read) == SpanResult::Eligible);
    assert(f.Span(UnknownParent, 0, 100 * Sector, 1, Write) == SpanResult::ReadOnly);

    // A request never crosses a policy extent, even if both are eligible.
    assert(f.Span(BootParent, 0, 228 * Sector - 1, 2, Write) == SpanResult::CrossBoundary);
    assert(f.Span(BootParent, 0, 628 * Sector - 1, 2, Write) == SpanResult::CrossBoundary);
    assert(f.Span(BootParent, 1, 100 * Sector - 1, 2, Write) == SpanResult::OutOfBounds);
    assert(f.Span(BootParent, 0, 700 * Sector - 1, 2, Write) == SpanResult::Unresolved);
    assert(f.Span(BootParent, 0, 33 * Sector, 1, Write) == SpanResult::Metadata);
    assert(f.Span(BootParent, 0, 1999 * Sector, 1, Write) == SpanResult::Metadata);
    assert(f.Span(BootParent, 0, 128 * Sector, UINT64_MAX, Write) == SpanResult::OutOfBounds);
    assert(f.Span(BootParent, 1, UINT64_MAX, 1, Read) == SpanResult::OutOfBounds);
    assert(f.Span(BootParent, 1, 0, 0, Write) == SpanResult::Empty);
    assert(f.Span(BootParent, 1, 0, 1, static_cast<SpanOperation>(50)) == SpanResult::InvalidOperation);
    assert(f.Span(RemovableParent, 2, 0, 1, Read) == SpanResult::UnknownAlias);
    assert(f.Span(100, 0, 0, 1, Read) == SpanResult::UnknownAlias);

    f.access.hasWrite = true;
    f.access.none = {1, {Id(3)}};
    f.access.readOnly = {2, {Id(3), Id(4)}};
    f.access.write = {1, {Id(3)}};
    f.access.removable = VolumeMode::ReadOnly;
    assert(f.Resolve() == ResolveError::None);
    assert(f.Span(BootParent, 3, 1, 1, Read) == SpanResult::Denied);
    assert(f.Span(BootParent, 0, 528 * Sector + 1, 1, Read) == SpanResult::Denied);
    assert(f.Span(BootParent, 0, 700 * Sector, 1, Write) == SpanResult::ReadOnly);
    assert(f.Span(RemovableParent, 1, 0, 1, Write) == SpanResult::ReadOnly);
    assert(f.Span(BootParent, 2, 0, 1, Write) == SpanResult::Eligible);
    assert(f.Span(BootParent, 1, 0, 1, Write) == SpanResult::Eligible);

    f.access.write = {};
    f.access.removable = VolumeMode::None;
    assert(f.Resolve(Epoch + 1) == ResolveError::None);
    assert(f.Span(BootParent, 1, 0, 1, Read) == SpanResult::Stale);
    assert(f.result.CheckSpan({Epoch + 1, RemovableParent, 0}, 128 * Sector, 1, Read) == SpanResult::Denied);
}

void CheckInvalidInventory()
{
    Fixture f;
    f.parts[4].uuid = Id(1);
    assert(f.Resolve() == ResolveError::DuplicateUuid);
    f.parts[4].uuid = Id(5);
    f.parts[3].entry = 2;
    assert(f.Resolve() == ResolveError::DuplicateEntry);
    f.parts[3].entry = 4;
    f.parts[3].first = 500;
    assert(f.Resolve() == ResolveError::OverlappingExtents);
    f.parts[3].first = 33;
    assert(f.Resolve() == ResolveError::InvalidPartition);
    f.parts[3].first = UINT64_MAX;
    assert(f.Resolve() == ResolveError::InvalidPartition);
    f.parts[3].first = 700;
    f.parts[3].blocks = UINT64_MAX;
    assert(f.Resolve() == ResolveError::InvalidPartition);
    f.parts[3].blocks = 100;
    f.parts[3].parent = 0;
    assert(f.Resolve() == ResolveError::InvalidPartition);
    f.parts[3].parent = BootParent;
    f.disks[1].parent = BootParent;
    assert(f.Resolve() == ResolveError::InvalidDisk);
    f.disks[1].parent = RemovableParent;
    f.disks[1].blocks = UINT64_MAX;
    assert(f.Resolve() == ResolveError::InvalidDisk);
    f.disks[1].blocks = 1500;
    f.disks[1].lastUsable = UINT64_MAX;
    assert(f.Resolve() == ResolveError::InvalidDisk);
    f.disks[1].lastUsable = 1400;
    f.access.none.count = MaxAccessUuids + 1;
    assert(f.Resolve() == ResolveError::BadConfig);
    f.access.none = {};
    assert(f.result.Resolve(f.boot, f.access, Epoch, BootParent, f.disks, 3, f.parts,
                            MaxResolvedPartitions + 1) == ResolveError::BadInventory);
    assert(f.Resolve() == ResolveError::None);
}
}

int main()
{
    CheckRolesAndAnchors();
    CheckUniqueLabels();
    CheckSpanPolicies();
    CheckInvalidInventory();
    std::puts("generic install volume resolver: ok");
}
