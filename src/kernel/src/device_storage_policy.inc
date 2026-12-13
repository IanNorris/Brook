// Included inside namespace brook in device.cpp. Registry lock protects
// bindings, snapshot and I/O pins. No driver callback runs under that lock.
__attribute__((weak)) bool RamdiskUsesMemoryBacking(const Device*);

namespace {
using namespace install_boot;

bool TrustedVolatileBlock(const Device* device)
{
    return RamdiskUsesMemoryBacking && RamdiskUsesMemoryBacking(device);
}

enum class GenericMode { Unresolved, Normal, Recovery };
struct GenericBinding {
    const BlockDeviceOps* driver = nullptr;
    Device* parent = nullptr;
    uintptr_t cookie = 0;
    DeviceGptAlias partition{};
};
struct GenericDispatch {
    Device* parent = nullptr;
    const BlockDeviceOps* driver = nullptr;
    uint64_t offset = 0;
};

bool g_genericStorage = false;
GenericMode g_genericMode = GenericMode::Unresolved;
GenericBinding g_genericBindings[DEVICE_MAX]{};
VolumeResolution g_genericNormal{};
RecoveryVolumeAdmission g_genericRecovery{};
uintptr_t g_genericCookie = 0;
uint64_t g_genericInventory = 0;
uint64_t g_genericGeneration = 0;
size_t g_genericInflight = 0;
// A whole-disk registration that arrives while admitted generic I/O is in
// flight is published at once but its inventory revocation waits for the
// in-flight count to drain. Invariant: pending implies g_genericInflight > 0,
// so every transition that requires quiescence also sees the new epoch.
bool g_genericRevokePending = false;
Device* g_genericPinnedBootData = nullptr;
Device* g_genericPinnedBootParent = nullptr;
bool g_genericDataMountReady = false;
#if defined(BROOK_GENERIC_INSTALL) || defined(BROOK_HOST_TEST)
uint64_t g_genericPinnedBootEpoch = 0;
enum class GenericDirtyMarker { Reserved, Writing, Written, Flushing, Flushed, Failed };
enum class GenericBackingPhase { Absent, Starting, Live, Sealing, Clean, Failed };
struct GenericCheckedData {
    DeviceGptAlias partition{};
    uint64_t generation = 0;
    uint64_t inventoryEpoch = 0;
    PartUuid filesystemUuid{};
    uintptr_t owner = 0;
    uint64_t ownerIncarnation = 0;
    uint64_t readOnlyPublication = 0;
    bool readOnlyRetired = false;
    GenericDirtyMarker marker = GenericDirtyMarker::Reserved;
    uintptr_t parentCookie = 0;
    const void* backing = nullptr;
    GenericBackingPhase phase = GenericBackingPhase::Absent;
    LargeDataSession session{};
};
GenericCheckedData g_genericCheckedData{};
constexpr uint64_t GenericDirtyOffset = 1082, GenericDirtyBytes = 2;
#endif

// Whole USB disks released by DeviceGenericReleaseRemovable. Written under
// the registry lock; read lock-free (entries are only added on release and
// removed when that device unregisters).
constexpr size_t GenericRemovableMax = 16;
Device* g_genericRemovable[GenericRemovableMax]{};

bool GenericRemovableMatch(const Device* device)
{
    if (!device)
        return false;
    const Device* parent = PartitionPoolParent(device);
    for (auto& slot : g_genericRemovable) {
        const Device* released = __atomic_load_n(&slot, __ATOMIC_ACQUIRE);
        if (released && (released == device || released == parent))
            return true;
    }
    return false;
}

// Outside the generic dispatcher: trusted RAM disks and released sticks.
bool GenericExempt(const Device* device)
{
    return TrustedVolatileBlock(device) || GenericRemovableMatch(device);
}

int GenericBlockRead(Device*, uint64_t, void*, uint64_t);
int GenericBlockWrite(Device*, uint64_t, const void*, uint64_t);
int GenericBlockIoctl(Device*, uint32_t, void*);
uint64_t GenericBlockCount(Device*);
uint32_t GenericBlockSize(Device*);
const BlockDeviceOps GenericBlockOps{
    GenericBlockRead, GenericBlockWrite, GenericBlockIoctl, nullptr, GenericBlockCount, GenericBlockSize
};

const GenericBinding* BindingLocked(const Device* device)
{
    for (size_t i = 0; i < g_deviceCount; ++i)
        if (g_devices[i] == device && g_genericBindings[i].driver)
            return &g_genericBindings[i];
    return nullptr;
}

void RevokeGenericInventoryLocked()
{
    if (!g_genericPinnedBootParent)
        g_genericMode = GenericMode::Unresolved;
    ++g_genericInventory;
}

void ReleaseGenericInflightLocked()
{
    --g_genericInflight;
    if (!g_genericInflight && g_genericRevokePending) {
        g_genericRevokePending = false;
        RevokeGenericInventoryLocked();
    }
}

enum class GenericRegistration {
    Bound, Deferred, GenericOps, AliasRejected, CookieExhausted, InventoryExhausted
};

const char* GenericRegistrationReason(GenericRegistration result)
{
    switch (result) {
    case GenericRegistration::GenericOps: return "already uses the generic dispatcher";
    case GenericRegistration::AliasRejected: return "GPT alias has no live parent or an invalid extent";
    case GenericRegistration::CookieExhausted: return "parent identity space exhausted";
    case GenericRegistration::InventoryExhausted: return "inventory epoch exhausted";
    default: return "bound";
    }
}

GenericRegistration RegisterGenericBinding(Device* device, const DeviceGptAlias* alias)
{
    if (!g_genericStorage || device->type != DeviceType::Block || TrustedVolatileBlock(device))
        return GenericRegistration::Bound;
    // Partitions of a released removable disk keep their own ops.
    if (alias ? GenericRemovableMatch(alias->parent) : GenericRemovableMatch(device))
        return GenericRegistration::Bound;
    if (device->ops == reinterpret_cast<const DeviceOps*>(&GenericBlockOps))
        return GenericRegistration::GenericOps;
    GenericBinding binding{};
    binding.driver = reinterpret_cast<const BlockDeviceOps*>(device->ops);
    auto result = GenericRegistration::Bound;
    if (alias) {
        const auto* parent = BindingLocked(alias->parent);
        if (!parent || parent->partition.entry || !alias->entry || alias->entry > 128 ||
            (alias->bytes.start % 512) || (alias->bytes.length % 512) ||
            alias->uuid == PartUuid{} || !alias->bytes.length ||
            alias->bytes.start > (~uint64_t{0}) - alias->bytes.length)
            return GenericRegistration::AliasRejected;
        binding.parent = alias->parent;
        binding.cookie = parent->cookie;
        binding.partition = *alias;
    } else {
        if (g_genericCookie == (~uintptr_t{0}))
            return GenericRegistration::CookieExhausted;
        if (g_genericInventory == (~uint64_t{0}))
            return GenericRegistration::InventoryExhausted;
        binding.parent = device;
        binding.cookie = ++g_genericCookie;
        // A new parent gets a fresh cookie and no volume, so no admitted
        // dispatch can reach it and in-flight I/O keeps its captured parent.
        // Hotplug must not fail because unrelated I/O is in flight.
        if (g_genericInflight) {
            g_genericRevokePending = true;
            result = GenericRegistration::Deferred;
        } else {
            RevokeGenericInventoryLocked();
        }
    }
    g_genericBindings[g_deviceCount] = binding;
    device->ops = reinterpret_cast<const DeviceOps*>(&GenericBlockOps);
    return result;
}

bool UnregisterGenericBinding(size_t index)
{
    if (!g_genericStorage)
        return true;
    for (auto& slot : g_genericRemovable)
        if (slot == g_devices[index])
            __atomic_store_n(&slot, nullptr, __ATOMIC_RELEASE);
    if (g_devices[index] == g_genericPinnedBootData || g_devices[index] == g_genericPinnedBootParent)
        return false;
    const auto& existing = g_genericBindings[index];
    if (existing.driver && (g_genericInflight || g_genericInventory == (~uint64_t{0})))
        return false;
    if (existing.driver && !existing.partition.entry)
        RevokeGenericInventoryLocked();
    for (size_t i = index; i + 1 < g_deviceCount; ++i)
        g_genericBindings[i] = g_genericBindings[i + 1];
    g_genericBindings[g_deviceCount - 1] = {};
    // Keep the dispatcher on the detached descriptor so a stale reference
    // cannot dispatch straight to a driver. Re-registration needs fresh ops.
    return true;
}

const GenericBinding* ParentLocked(const GenericBinding& binding)
{
    const auto* parent = BindingLocked(binding.parent);
    return parent && parent->cookie == binding.cookie && !parent->partition.entry ? parent : nullptr;
}

const ResolvedVolume* VolumeLocked(const GenericBinding& binding)
{
    if (!binding.partition.entry || !ParentLocked(binding) || g_genericMode == GenericMode::Unresolved)
        return nullptr;
    const bool recovery = g_genericMode == GenericMode::Recovery;
    const size_t count = recovery ? g_genericRecovery.PartitionCount() : g_genericNormal.PartitionCount();
    for (size_t i = 0; i < count; ++i) {
        const auto* part = recovery ? g_genericRecovery.Partition(i) : g_genericNormal.Partition(i);
        if (part->alias.parent == binding.cookie && part->alias.entry == binding.partition.entry)
            return part->uuid == binding.partition.uuid && part->bytes == binding.partition.bytes ? part : nullptr;
    }
    return nullptr;
}

bool PlanDispatchLocked(Device* device, uint64_t offset, uint64_t bytes, SpanOperation operation,
                        GenericDispatch& out, RecoveryWriteRequest request = {},
                        const ActiveRecoveryWriteLease* active = nullptr)
{
    const auto* binding = BindingLocked(device);
    if (!binding || g_genericMode == GenericMode::Unresolved)
        return false;
    const auto* parent = ParentLocked(*binding);
    if (!parent || (binding->partition.entry && !VolumeLocked(*binding)))
        return false;
    const VolumeAlias alias{g_genericGeneration, binding->cookie, binding->partition.entry};
    bool allowed = false;
    if (g_genericMode == GenericMode::Normal && !active) {
        allowed = g_genericNormal.CheckSpan(alias, offset, bytes, operation) == SpanResult::Eligible;
    } else if (g_genericMode == GenericMode::Recovery && operation == SpanOperation::Read) {
        allowed = g_genericRecovery.CheckRead(alias, offset, bytes) == SpanResult::Eligible;
    } else if (g_genericMode == GenericMode::Recovery && active) {
        allowed = g_genericRecovery.CheckWrite(alias, offset, bytes, request, active) == RecoveryWriteResult::Eligible;
    }
    if (!allowed)
        return false;
    out = {binding->parent, parent->driver, binding->partition.bytes.start + offset};
    return true;
}

bool BeginDispatch(Device* device, uint64_t offset, uint64_t bytes, SpanOperation operation,
                   GenericDispatch& out, RecoveryWriteRequest request = {},
                   const ActiveRecoveryWriteLease* active = nullptr)
{
    SpinLockAcquire(&g_deviceLock);
    const bool admitted = PlanDispatchLocked(device, offset, bytes, operation, out, request, active);
    if (admitted)
        ++g_genericInflight;
    SpinLockRelease(&g_deviceLock);
    return admitted;
}

bool BeginParentControl(Device* device, GenericDispatch& out, bool requireVolume, bool& readOnly)
{
    SpinLockAcquire(&g_deviceLock);
    const auto* binding = BindingLocked(device);
    const auto* parent = binding ? ParentLocked(*binding) : nullptr;
    const auto* volume = binding ? VolumeLocked(*binding) : nullptr;
    const bool admitted = parent && (!requireVolume || (volume && volume->mode != VolumeMode::None));
    if (admitted) {
        out = {binding->parent, parent->driver, 0};
        readOnly |= !volume || volume->mode != VolumeMode::Write;
        ++g_genericInflight;
    }
    SpinLockRelease(&g_deviceLock);
    return admitted;
}

void EndDispatch()
{
    SpinLockAcquire(&g_deviceLock);
    ReleaseGenericInflightLocked();
    SpinLockRelease(&g_deviceLock);
}

DeviceWriteAdmission ReserveGenericWrite(Device* original, const GenericDispatch& planned, Device* owner,
                         uint64_t originalOffset, uint64_t bytes)
{
    const auto caller = WriteCaller();
    const auto parent = reinterpret_cast<uintptr_t>(planned.parent);
    SpinLockAcquire(&g_writeLock);
    const bool ordinary = !owner && g_blockLeases.AllowOrdinary(parent, planned.offset, bytes) &&
        (original == planned.parent || g_blockLeases.AllowOrdinary(
            reinterpret_cast<uintptr_t>(original), originalOffset, bytes));
    const bool leased = owner && g_blockLeases.AllowOwner(parent, reinterpret_cast<uintptr_t>(owner),
                                                         planned.offset, bytes);
    const bool rangeAllowed = ordinary || leased;
    const bool admitted = rangeAllowed && g_writes.Enter(caller);
    SpinLockRelease(&g_writeLock);
    if (admitted)
        return DeviceWriteAdmission::Admitted;
    return rangeAllowed ? DeviceWriteAdmission::ShutdownBarrier : DeviceWriteAdmission::ExtentLease;
}

void EndGenericWrite()
{
    SpinLockAcquire(&g_writeLock);
    g_writes.Leave();
    SpinLockRelease(&g_writeLock);
}

DeviceWriteResult GenericWrite(Device* device, Device* leaseOwner, uint64_t offset, const void* data,
                               uint64_t bytes, RecoveryWriteRequest request,
                               const ActiveRecoveryWriteLease* active)
{
    using Admission = DeviceWriteAdmission;
    GenericDispatch dispatch{};
    if (!bytes)
        return {0, Admission::Admitted};
    if (!BeginDispatch(device, offset, bytes, SpanOperation::Write, dispatch, request, active))
        return {-30, Admission::ExtentLease};
    DeviceWriteResult result{-19, Admission::NoDevice};
    if (dispatch.driver->write) {
        const auto admission = ReserveGenericWrite(device, dispatch, leaseOwner, offset, bytes);
        if (admission == Admission::Admitted) {
            result = {dispatch.driver->write(dispatch.parent, dispatch.offset, data, bytes), Admission::Admitted};
            EndGenericWrite();
        } else {
            result = {-30, admission};
        }
    }
    EndDispatch();
    return result;
}

int GenericUnmapLeased(Device* parent, Device* owner, UsbUnmapBatch& batch)
{
    if (!owner)
        return -30;
    const uint32_t count = batch.count;
    const auto* source = batch.ranges;
    if (!count || count > UsbUnmapMaxRanges || !source)
        return -22;
    DeviceWriteWindow requested[UsbUnmapMaxRanges];
    for (size_t i = 0; i < count; ++i)
        requested[i] = source[i];
    GenericDispatch dispatch{};
    SpinLockAcquire(&g_deviceLock);
    bool allowed = true;
    for (size_t i = 0; i < count && allowed; ++i) {
        const auto& range = requested[i];
        allowed = PlanDispatchLocked(parent, range.start, range.length, SpanOperation::Write, dispatch) &&
                  dispatch.parent == parent;
    }
    if (allowed)
        ++g_genericInflight;
    SpinLockRelease(&g_deviceLock);
    if (!allowed)
        return -30;

    const auto caller = WriteCaller();
    SpinLockAcquire(&g_writeLock);
    for (size_t i = 0; i < count && allowed; ++i) {
        const auto& range = requested[i];
        allowed = g_blockLeases.AllowOwner(reinterpret_cast<uintptr_t>(parent), reinterpret_cast<uintptr_t>(owner),
                                           range.start, range.length);
    }
    allowed = allowed && g_writes.Enter(caller);
    SpinLockRelease(&g_writeLock);
    int result = -30;
    if (allowed) {
        UsbUnmapBatch pinned{requested, count};
        result = dispatch.driver->ioctl ? dispatch.driver->ioctl(parent, DEVICE_IOCTL_USB_UNMAP, &pinned) : -95;
        EndGenericWrite();
    }
    EndDispatch();
    return result;
}

int GenericBlockRead(Device* device, uint64_t offset, void* data, uint64_t bytes)
{
    if (!bytes)
        return 0;
    GenericDispatch dispatch{};
    if (!BeginDispatch(device, offset, bytes, SpanOperation::Read, dispatch))
        return -13;
    const int result = dispatch.driver->read ? dispatch.driver->read(dispatch.parent, dispatch.offset, data, bytes) : -19;
    EndDispatch();
    return result;
}

int GenericBlockWrite(Device* device, uint64_t offset, const void* data, uint64_t bytes)
{
    return DeviceWrite(device, offset, data, bytes);
}

bool GenericVolumeReadOnly(Device* device, bool& readOnly)
{
    GenericDispatch dispatch{};
    if (!BeginParentControl(device, dispatch, true, readOnly))
        return false;
    const int reported = dispatch.driver->ioctl ? dispatch.driver->ioctl(dispatch.parent, DEVICE_IOCTL_READ_ONLY, nullptr) : -95;
    readOnly |= reported != 0;
    EndDispatch();
    return true;
}

bool BeginGenericFlush(Device* device, GenericDispatch& dispatch)
{
    SpinLockAcquire(&g_deviceLock);
    const auto* binding = BindingLocked(device);
    const auto* parent = binding ? ParentLocked(*binding) : nullptr;
    bool allowed = false;
    if (parent && g_genericMode != GenericMode::Unresolved) {
        if (binding->partition.entry) {
            const auto* partition = VolumeLocked(*binding);
            allowed = partition && partition->mode != VolumeMode::None;
        } else {
            const bool recovery = g_genericMode == GenericMode::Recovery;
            const size_t count = recovery ? g_genericRecovery.PartitionCount() : g_genericNormal.PartitionCount();
            for (size_t i = 0; i < count && !allowed; ++i) {
                const auto* part = recovery ? g_genericRecovery.Partition(i) : g_genericNormal.Partition(i);
                allowed = part->alias.parent == binding->cookie && part->mode != VolumeMode::None;
            }
        }
        if (allowed) {
            dispatch = {binding->parent, parent->driver, 0};
            ++g_genericInflight;
        }
    }
    SpinLockRelease(&g_deviceLock);
    return allowed;
}

int GenericBlockIoctl(Device* device, uint32_t request, void* argument)
{
    if (request == DEVICE_IOCTL_READ_ONLY) {
        bool readOnly = false;
        return !GenericVolumeReadOnly(device, readOnly) || readOnly ? 1 : 0;
    }
    if (request == DEVICE_IOCTL_USB_TAGGED_READ) {
        if (!argument)
            return -22;
        UsbTaggedRead read = *static_cast<const UsbTaggedRead*>(argument);
        GenericDispatch dispatch{};
        if (!BeginDispatch(device, read.offset, read.bytes, SpanOperation::Read, dispatch))
            return -13;
        read.offset = dispatch.offset;
        const int result = dispatch.driver->ioctl ? dispatch.driver->ioctl(dispatch.parent, request, &read) : -95;
        EndDispatch();
        return result;
    }

    // No legacy write windows, direct UNMAP, physical DMA pointers or
    // unknown operation codes are forwarded by the generic policy.
    if (request != DEVICE_IOCTL_FLUSH && request != DEVICE_IOCTL_WRITE_FENCED &&
        request != DEVICE_IOCTL_PREFERRED_READ_BYTES && request != DEVICE_IOCTL_EXT2_STREAM_IO &&
        request != DEVICE_IOCTL_USB_STORAGE_TIMING && request != DEVICE_IOCTL_USB_UNMAP_LIMITS)
        return -95;
    GenericDispatch dispatch{};
    bool readOnly = false;
    const bool admitted = request == DEVICE_IOCTL_FLUSH ? BeginGenericFlush(device, dispatch) :
                          BeginParentControl(device, dispatch, true, readOnly);
    if (!admitted)
        return -13;
    const int result = dispatch.driver->ioctl ? dispatch.driver->ioctl(dispatch.parent, request, argument) : -95;
    EndDispatch();
    return result;
}

uint64_t GenericBlockCount(Device* device)
{
    SpinLockAcquire(&g_deviceLock);
    const auto* binding = BindingLocked(device);
    const bool alias = binding && binding->partition.entry;
    const auto* volume = alias ? VolumeLocked(*binding) : nullptr;
    const uint64_t extentBlocks = volume && volume->mode != VolumeMode::None ? volume->bytes.length / 512 : 0;
    const bool known = binding && ParentLocked(*binding);
    SpinLockRelease(&g_deviceLock);
    if (!known || alias)
        return extentBlocks;
    GenericDispatch dispatch{};
    bool readOnly = false;
    if (!BeginParentControl(device, dispatch, false, readOnly))
        return 0;
    const auto result = dispatch.driver->block_count ? dispatch.driver->block_count(dispatch.parent) : 0;
    EndDispatch();
    return result;
}

uint32_t GenericBlockSize(Device* device)
{
    GenericDispatch dispatch{};
    bool readOnly = false;
    if (!BeginParentControl(device, dispatch, false, readOnly))
        return 0;
    const auto result = device == dispatch.parent ?
        (dispatch.driver->block_size ? dispatch.driver->block_size(dispatch.parent) : 0) : 512;
    EndDispatch();
    return result;
}

template <typename Resolution>
bool PublishableLocked(const Resolution& resolution, uint64_t inventoryEpoch)
{
    if (!g_genericStorage || g_genericInflight || g_genericPinnedBootParent || inventoryEpoch != g_genericInventory ||
        resolution.Generation() <= g_genericGeneration || !resolution.PartitionCount())
        return false;
    for (size_t i = 0; i < resolution.PartitionCount(); ++i) {
        const auto* part = resolution.Partition(i);
        bool physical = false;
        for (size_t d = 0; d < g_deviceCount && !physical; ++d) {
            const auto& binding = g_genericBindings[d];
            physical = binding.driver && !binding.partition.entry && binding.cookie == part->alias.parent;
        }
        if (!physical)
            return false;
    }
    return true;
}
} // namespace

bool DeviceEnableGenericStorage()
{
    SpinLockAcquire(&g_deviceLock);
    if (g_genericStorage) {
        SpinLockRelease(&g_deviceLock);
        return true;
    }
    for (size_t i = 0; i < g_deviceCount; ++i) {
        if (g_devices[i]->type == DeviceType::Block && !TrustedVolatileBlock(g_devices[i])) {
            SpinLockRelease(&g_deviceLock);
            return false;
        }
    }
    g_genericInventory = 1;
    __atomic_store_n(&g_genericStorage, true, __ATOMIC_RELEASE);
    SpinLockRelease(&g_deviceLock);
    return true;
}

bool DeviceGenericStorageEnabled() { return __atomic_load_n(&g_genericStorage, __ATOMIC_ACQUIRE); }

bool DeviceGenericRemovable(const Device* device) { return GenericRemovableMatch(device); }

bool DeviceGenericReleaseRemovable(Device* disk)
{
    if (!DeviceGenericStorageEnabled() || !disk || !disk->name || disk->type != DeviceType::Block ||
        disk->name[0] != 'u' || disk->name[1] != 's' || disk->name[2] != 'b')
        return false;
    const char* reason = "not a registered generic whole disk";
    bool released = false;
    SpinLockAcquire(&g_deviceLock);
    for (size_t i = 0; i < g_deviceCount; ++i) {
        if (g_devices[i] != disk)
            continue;
        if (GenericRemovableMatch(disk)) { released = true; reason = nullptr; break; }
        auto& binding = g_genericBindings[i];
        if (!binding.driver || binding.partition.entry || binding.parent != disk)
            break;
        // The boot disk must be identified and pinned first, and is never released.
        if (!g_genericPinnedBootParent || g_genericMode == GenericMode::Unresolved) {
            reason = "boot disk not pinned yet";
            break;
        }
        if (disk == g_genericPinnedBootParent || disk == g_genericPinnedBootData) {
            reason = "the pinned boot disk";
            break;
        }
        bool referenced = false;
        for (size_t v = 0; v < g_genericNormal.PartitionCount() && !referenced; ++v)
            referenced = g_genericNormal.Partition(v)->alias.parent == binding.cookie;
        for (size_t v = 0; v < g_genericRecovery.PartitionCount() && !referenced; ++v)
            referenced = g_genericRecovery.Partition(v)->alias.parent == binding.cookie;
        for (size_t j = 0; j < g_deviceCount && !referenced; ++j)
            referenced = g_genericBindings[j].driver && g_genericBindings[j].partition.entry &&
                         g_genericBindings[j].parent == disk;
        if (referenced) {
            reason = "holds a checked generic volume or alias";
            break;
        }
        Device** slot = nullptr;
        for (auto& candidate : g_genericRemovable)
            if (!candidate) { slot = &candidate; break; }
        if (!slot) {
            reason = "removable table full";
            break;
        }
        disk->ops = reinterpret_cast<const DeviceOps*>(binding.driver);
        binding = {};
        __atomic_store_n(slot, disk, __ATOMIC_RELEASE);
        released = true;
        reason = nullptr;
        break;
    }
    SpinLockRelease(&g_deviceLock);
    if (reason)
        SerialPrintf("device: %s stays under generic storage policy: %s\n", disk->name, reason);
    else
        SerialPrintf("device: %s released from generic storage as a removable disk\n", disk->name);
    return released;
}

bool DeviceIsRegisteredGptAlias(Device* device)
{
    SpinLockAcquire(&g_deviceLock);
    const auto* binding = BindingLocked(device);
    const auto* volume = binding ? VolumeLocked(*binding) : nullptr;
    const bool found = volume && volume->mode != VolumeMode::None;
    SpinLockRelease(&g_deviceLock);
    return found;
}

uintptr_t DeviceGenericParentIdentity(Device* device)
{
    SpinLockAcquire(&g_deviceLock);
    const auto* binding = BindingLocked(device);
    const auto identity = binding && !binding->partition.entry ? binding->cookie : 0;
    SpinLockRelease(&g_deviceLock);
    return identity;
}

bool DeviceIsOnlyGenericParent(Device* parent, uint64_t inventoryEpoch)
{
    SpinLockAcquire(&g_deviceLock);
    const auto* pinned = BindingLocked(parent);
    bool only = pinned && !pinned->partition.entry && inventoryEpoch == g_genericInventory;
    for (size_t i = 0; i < g_deviceCount && only; ++i) {
        const auto& binding = g_genericBindings[i];
        if (binding.driver && !binding.partition.entry && g_devices[i] != parent)
            only = false;
    }
    SpinLockRelease(&g_deviceLock);
    return only;
}

uint64_t DeviceGenericInventoryEpoch()
{
    SpinLockAcquire(&g_deviceLock);
    const auto epoch = g_genericInventory;
    SpinLockRelease(&g_deviceLock);
    return epoch;
}

bool DevicePublishGenericStorage(const VolumeResolution& resolution, uint64_t inventoryEpoch)
{
    SpinLockAcquire(&g_deviceLock);
    const bool admitted = PublishableLocked(resolution, inventoryEpoch);
    if (admitted) {
        g_genericNormal = resolution;
        g_genericGeneration = resolution.Generation();
        g_genericMode = GenericMode::Normal;
    }
    SpinLockRelease(&g_deviceLock);
    return admitted;
}

bool DevicePinGenericBootReadOnly(Device* data, uint64_t inventoryEpoch)
{
    SpinLockAcquire(&g_deviceLock);
    const auto* binding = BindingLocked(data);
    const auto* volume = binding ? VolumeLocked(*binding) : nullptr;
    bool guarded = g_genericMode == GenericMode::Normal && volume &&
        volume == g_genericNormal.Data() && volume->mode == VolumeMode::ReadOnly &&
        inventoryEpoch == g_genericInventory && !g_genericPinnedBootParent &&
        !g_genericInflight;
    for (size_t i = 0; i < g_genericNormal.PartitionCount() && guarded; ++i)
        guarded = g_genericNormal.Partition(i)->mode != VolumeMode::Write;
    if (guarded) {
        g_genericPinnedBootData = data;
        g_genericPinnedBootParent = binding->parent;
#if defined(BROOK_GENERIC_INSTALL) || defined(BROOK_HOST_TEST)
        g_genericPinnedBootEpoch = inventoryEpoch;
#endif
    }
    SpinLockRelease(&g_deviceLock);
    return guarded;
}

#if defined(BROOK_GENERIC_INSTALL) || defined(BROOK_HOST_TEST)
bool DeviceReserveCheckedGenericData(Device* data, uint64_t inventoryEpoch,
                                     uint64_t bytes, const uint8_t (&filesystemUuid)[16],
                                     uint64_t readOnlyPublication)
{
#if !defined(BROOK_HOST_TEST)
    if (!readOnlyPublication) return false;
#endif
    PartUuid uuid{};
    for (unsigned i = 0; i < sizeof(filesystemUuid); ++i) uuid.bytes[i] = filesystemUuid[i];
    const auto caller = WriteCaller();
    if (!data || bytes < GenericDirtyOffset + GenericDirtyBytes || uuid == PartUuid{} || !caller) return false;
    const auto* owner = reinterpret_cast<const Process*>(caller);
    if (!owner->isKernelThread || !owner->incarnation) return false;

    SpinLockAcquire(&g_deviceLock);
    const auto* binding = BindingLocked(data);
    const auto* volume = binding ? VolumeLocked(*binding) : nullptr;
    bool admitted = !g_genericCheckedData.generation && !g_genericInflight &&
        g_genericMode == GenericMode::Normal && inventoryEpoch == g_genericPinnedBootEpoch &&
        inventoryEpoch == g_genericInventory && data == g_genericPinnedBootData &&
        g_genericDataMountReady == bool(readOnlyPublication) && volume && volume == g_genericNormal.Data() &&
        volume->mode == VolumeMode::ReadOnly && binding->parent == g_genericPinnedBootParent &&
        volume->bytes.length == bytes;
    if (admitted) {
        const BlockWriteLease lease{reinterpret_cast<uintptr_t>(binding->parent),
                                    reinterpret_cast<uintptr_t>(data), volume->bytes.start, bytes};
        SpinLockAcquire(&g_writeLock);
        admitted = !g_privateBootWrite.parent && !g_writes.Closed() && !g_writes.Active() &&
                   g_blockLeases.Install(&lease, 1, true);
        if (admitted) {
            g_genericCheckedData = {binding->partition, g_genericGeneration, inventoryEpoch, uuid,
                                    caller, owner->incarnation, readOnlyPublication};
            g_genericCheckedData.parentCookie = binding->cookie;
        }
        SpinLockRelease(&g_writeLock);
    }
    SpinLockRelease(&g_deviceLock);
    return admitted;
}

namespace {
bool CheckedGenericProfileMatchesLocked(Device* data, uint64_t publication)
{
    const auto& grant = g_genericCheckedData;
    const auto caller = WriteCaller();
    const auto* worker = reinterpret_cast<const Process*>(caller);
    return publication && publication == grant.readOnlyPublication && !grant.readOnlyRetired &&
        g_genericDataMountReady && data && data == g_genericPinnedBootData &&
        g_genericMode == GenericMode::Normal && grant.generation == g_genericGeneration &&
        grant.inventoryEpoch == g_genericInventory && caller && caller == grant.owner &&
        worker->isKernelThread && worker->incarnation == grant.ownerIncarnation;
}

// Parent registration and the data alias are pinned for this boot. After
// activation, a foreign USB disk may change the inventory epoch without
// replacing either registration or gaining access to the selected volume.
bool CheckedGenericBackingIdentityLocked(Device* data)
{
    const auto& grant = g_genericCheckedData;
    const auto* binding = BindingLocked(data);
    const auto* volume = binding ? VolumeLocked(*binding) : nullptr;
    return data && data == g_genericPinnedBootData && g_genericMode == GenericMode::Normal &&
        grant.generation == g_genericGeneration && volume && volume == g_genericNormal.Data() &&
        binding->cookie == grant.parentCookie && binding->parent == g_genericPinnedBootParent &&
        binding->parent == grant.partition.parent && binding->partition.entry == grant.partition.entry &&
        volume->uuid == grant.partition.uuid && volume->bytes == grant.partition.bytes &&
        volume->mode == VolumeMode::ReadOnly;
}

bool CheckedGenericLeaseLocked(Device* data)
{
    const auto& range = g_genericCheckedData.partition;
    return g_blockLeases.AllowOwner(reinterpret_cast<uintptr_t>(range.parent),
                                    reinterpret_cast<uintptr_t>(data), range.bytes.start, range.bytes.length);
}

bool BeginGenericDirtyMarker(Device* data, const uint8_t (&filesystemUuid)[16], GenericDirtyMarker expected,
                             GenericDirtyMarker running, DeviceGptAlias& scope)
{
    PartUuid uuid{};
    for (unsigned i = 0; i < sizeof(filesystemUuid); ++i) uuid.bytes[i] = filesystemUuid[i];
    const auto caller = WriteCaller();
    SpinLockAcquire(&g_deviceLock);
    auto& grant = g_genericCheckedData;
    const auto* worker = reinterpret_cast<const Process*>(caller);
    bool admitted = caller && caller == grant.owner && uuid == grant.filesystemUuid &&
        worker->isKernelThread && worker->incarnation == grant.ownerIncarnation &&
        (!grant.readOnlyPublication || grant.readOnlyRetired) &&
        grant.marker == expected && !g_genericDataMountReady && CheckedGenericBackingIdentityLocked(data) &&
        (grant.phase == GenericBackingPhase::Starting
#if defined(BROOK_HOST_TEST)
         || (grant.phase == GenericBackingPhase::Absent && !grant.readOnlyPublication &&
             grant.inventoryEpoch == g_genericInventory)
#endif
        );
    if (admitted) {
        SpinLockAcquire(&g_writeLock);
        admitted = !g_writes.Closed() && CheckedGenericLeaseLocked(data) && g_writes.Enter(caller);
        if (admitted) {
            grant.marker = running;
            scope = grant.partition;
            ++g_genericInflight;
        }
        SpinLockRelease(&g_writeLock);
    }
    SpinLockRelease(&g_deviceLock);
    return admitted;
}

void EndGenericDirtyMarker(GenericDirtyMarker completed, bool success)
{
    SpinLockAcquire(&g_deviceLock);
    SpinLockAcquire(&g_writeLock);
    g_genericCheckedData.marker = success ? completed : GenericDirtyMarker::Failed;
    g_writes.Leave();
    ReleaseGenericInflightLocked();
    SpinLockRelease(&g_writeLock);
    SpinLockRelease(&g_deviceLock);
}
} // namespace

bool DeviceMayRetireCheckedGenericProfile(Device* data, uint64_t publication)
{
    SpinLockAcquire(&g_deviceLock);
    const bool matches = CheckedGenericProfileMatchesLocked(data, publication);
    SpinLockRelease(&g_deviceLock);
    return matches;
}

bool DeviceFinishCheckedGenericProfileRetirement(const GenericDataProfileRetirement& retired)
{
    SpinLockAcquire(&g_deviceLock);
    const bool matches = CheckedGenericProfileMatchesLocked(retired.Data(), retired.Publication());
    if (matches) {
        g_genericCheckedData.readOnlyRetired = true;
        g_genericDataMountReady = false;
    }
    SpinLockRelease(&g_deviceLock);
    return matches;
}

int DeviceWriteCheckedGenericDataDirty(Device* data, const uint8_t (&filesystemUuid)[16])
{
    DeviceGptAlias scope{};
    if (!BeginGenericDirtyMarker(data, filesystemUuid, GenericDirtyMarker::Reserved,
                                 GenericDirtyMarker::Writing, scope)) return -30;
    constexpr uint8_t marker[GenericDirtyBytes]{};
    const int result = AhciGenericDataWrite({scope.parent, scope.bytes}, scope.bytes.start + GenericDirtyOffset,
                                            marker, sizeof(marker));
    EndGenericDirtyMarker(GenericDirtyMarker::Written, result == int(sizeof(marker)));
    return result == int(sizeof(marker)) || result < 0 ? result : -5;
}

int DeviceFlushCheckedGenericDataDirty(Device* data, const uint8_t (&filesystemUuid)[16])
{
    DeviceGptAlias scope{};
    if (!BeginGenericDirtyMarker(data, filesystemUuid, GenericDirtyMarker::Written,
                                 GenericDirtyMarker::Flushing, scope)) return -30;
    const int result = AhciGenericDataFlush({scope.parent, scope.bytes});
    EndGenericDirtyMarker(GenericDirtyMarker::Flushed, !result);
    return result < 0 ? result : result ? -5 : 0;
}
namespace {
bool BeginCheckedBackingIo(Device* data, const void* backing, bool finalMarker, DeviceGptAlias& scope,
                           uint64_t offset = 0, uint64_t length = 0)
{
    const auto caller = WriteCaller();
    SpinLockAcquire(&g_deviceLock);
    const auto& grant = g_genericCheckedData;
    const auto phase = finalMarker ? GenericBackingPhase::Sealing : GenericBackingPhase::Live;
    bool admitted = backing && backing == grant.backing && grant.phase == phase &&
        CheckedGenericBackingIdentityLocked(data) && offset <= grant.partition.bytes.length &&
        length <= grant.partition.bytes.length - offset;
    if (admitted) {
        SpinLockAcquire(&g_writeLock);
        admitted = (!finalMarker || g_writes.OwnedBy(caller)) &&
            CheckedGenericLeaseLocked(data) && g_writes.Enter(caller);
        if (admitted) {
            scope = grant.partition;
            ++g_genericInflight;
        }
        SpinLockRelease(&g_writeLock);
    }
    SpinLockRelease(&g_deviceLock);
    return admitted;
}

struct CheckedBackingIo {
    Device* data;
    const void* backing;
    const uint8_t (&uuid)[16];
};
int CheckedBackingRead(void* context, uint64_t offset, void* out, uint32_t bytes)
{
    auto* data = static_cast<CheckedBackingIo*>(context)->data;
    return data->ops->read(data, offset, out, bytes);
}
}

bool DeviceCheckedGenericBackingWritable(Device* data, const void* backing)
{
    const auto caller = WriteCaller();
    SpinLockAcquire(&g_deviceLock);
    SpinLockAcquire(&g_writeLock);
    const bool admitted = backing && backing == g_genericCheckedData.backing &&
        g_genericCheckedData.phase == GenericBackingPhase::Live &&
        CheckedGenericBackingIdentityLocked(data) && CheckedGenericLeaseLocked(data) &&
        (!g_writes.Closed() || g_writes.OwnedBy(caller));
    SpinLockRelease(&g_writeLock);
    SpinLockRelease(&g_deviceLock);
    return admitted;
}

int DeviceActivateCheckedGenericBacking(Device* data, const void* backing, uint8_t* scratch, uint32_t capacity)
{
    const auto caller = WriteCaller();
    const auto* worker = reinterpret_cast<const Process*>(caller);
    auto& grant = g_genericCheckedData;
    SpinLockAcquire(&g_deviceLock);
    SpinLockAcquire(&g_writeLock);
    const bool admitted = backing && worker && caller == grant.owner && worker->isKernelThread &&
        worker->incarnation == grant.ownerIncarnation && grant.readOnlyRetired &&
        grant.phase == GenericBackingPhase::Absent && grant.marker == GenericDirtyMarker::Reserved &&
        grant.inventoryEpoch == g_genericInventory && CheckedGenericBackingIdentityLocked(data) &&
        !g_writes.Closed() && CheckedGenericLeaseLocked(data) && g_writes.Enter(caller);
    const auto bytes = grant.partition.bytes.length;
    if (admitted) {
        grant.backing = backing;
        grant.phase = GenericBackingPhase::Starting;
    }
    SpinLockRelease(&g_writeLock);
    SpinLockRelease(&g_deviceLock);
    if (!admitted) return -30;

    CheckedBackingIo context{data, backing, grant.filesystemUuid.bytes};
    const WritableDesktopIo io{&context, CheckedBackingRead,
        [](void* p, uint64_t offset, const void* source, uint32_t size) {
            auto& owner = *static_cast<CheckedBackingIo*>(p);
            const auto* mark = static_cast<const uint8_t*>(source);
            return offset == GenericDirtyOffset && size == GenericDirtyBytes && !mark[0] && !mark[1]
                ? DeviceWriteCheckedGenericDataDirty(owner.data, owner.uuid) : -22;
        },
        [](void* p) {
            auto& owner = *static_cast<CheckedBackingIo*>(p);
            return DeviceFlushCheckedGenericDataDirty(owner.data, owner.uuid);
        }};
    int error = grant.session.Begin(io, bytes, context.uuid, scratch, capacity);
    SpinLockAcquire(&g_deviceLock);
    SpinLockAcquire(&g_writeLock);
    if (!error && (grant.marker != GenericDirtyMarker::Flushed || !CheckedGenericBackingIdentityLocked(data) ||
                   !CheckedGenericLeaseLocked(data) || !grant.session.Arm())) error = -5;
    grant.phase = error ? GenericBackingPhase::Failed : GenericBackingPhase::Live;
    if (error) grant.backing = nullptr;
    g_writes.Leave();
    SpinLockRelease(&g_writeLock);
    SpinLockRelease(&g_deviceLock);
    return error;
}

int DeviceWriteCheckedGenericBacking(Device* data, const void* backing, uint64_t at, const void* input, uint64_t length)
{
    DeviceGptAlias scope{};
    // Only the dirty/clean marker transactions may change this field.
    if (!input || !length || (at < GenericDirtyOffset + GenericDirtyBytes &&
        length > (at < GenericDirtyOffset ? GenericDirtyOffset - at : 0)) ||
        !BeginCheckedBackingIo(data, backing, false, scope, at, length)) return -30;
    const int result = AhciGenericDataWrite({scope.parent, scope.bytes}, scope.bytes.start + at, input, length);
    EndGenericWrite();
    EndDispatch();
    return result;
}

int DeviceFlushCheckedGenericBacking(Device* data, const void* backing)
{
    DeviceGptAlias scope{};
    if (!BeginCheckedBackingIo(data, backing, false, scope)) return -30;
    const int result = AhciGenericDataFlush({scope.parent, scope.bytes});
    EndGenericWrite();
    EndDispatch();
    return result;
}

int DeviceWriteCheckedGenericClean(Device* data, const void* backing, const void* marker)
{
    DeviceGptAlias scope{};
    if (!BeginCheckedBackingIo(data, backing, true, scope, GenericDirtyOffset, GenericDirtyBytes)) return -30;
    const int result = AhciGenericDataWrite({scope.parent, scope.bytes}, scope.bytes.start + GenericDirtyOffset,
                                            marker, GenericDirtyBytes);
    EndGenericWrite();
    EndDispatch();
    return result;
}

int DeviceFlushCheckedGenericClean(Device* data, const void* backing)
{
    DeviceGptAlias scope{};
    if (!BeginCheckedBackingIo(data, backing, true, scope)) return -30;
    const int result = AhciGenericDataFlush({scope.parent, scope.bytes});
    EndGenericWrite();
    EndDispatch();
    return result;
}

int DeviceFinishCheckedGenericBacking(const void* backing)
{
    const auto caller = WriteCaller();
    SpinLockAcquire(&g_deviceLock);
    SpinLockAcquire(&g_writeLock);
    auto& grant = g_genericCheckedData;
    auto* data = g_genericPinnedBootData;
    const bool same = backing && backing == grant.backing && g_writes.OwnedBy(caller);
    const bool clean = same && grant.phase == GenericBackingPhase::Clean;
    const bool admitted = same && grant.phase == GenericBackingPhase::Live && !g_writes.Active() &&
        CheckedGenericBackingIdentityLocked(data) && CheckedGenericLeaseLocked(data) && g_writes.Enter(caller);
    if (admitted) grant.phase = GenericBackingPhase::Sealing;
    SpinLockRelease(&g_writeLock);
    SpinLockRelease(&g_deviceLock);
    if (!admitted) return clean ? 0 : -30;

    CheckedBackingIo context{data, backing, grant.filesystemUuid.bytes};
    const WritableDesktopIo io{&context, CheckedBackingRead,
        [](void* p, uint64_t offset, const void* marker, uint32_t size) {
            auto& owner = *static_cast<CheckedBackingIo*>(p);
            const auto* state = static_cast<const uint8_t*>(marker);
            return offset == GenericDirtyOffset && size == GenericDirtyBytes && state[0] == 1 && !state[1]
                ? DeviceWriteCheckedGenericClean(owner.data, owner.backing, marker) : -22;
        },
        [](void* p) {
            auto& owner = *static_cast<CheckedBackingIo*>(p);
            return DeviceFlushCheckedGenericClean(owner.data, owner.backing);
        }};
    const int error = grant.session.Finish(io, true);
    SpinLockAcquire(&g_deviceLock);
    SpinLockAcquire(&g_writeLock);
    grant.phase = error ? GenericBackingPhase::Failed : GenericBackingPhase::Clean;
    g_writes.Leave();
    SpinLockRelease(&g_writeLock);
    SpinLockRelease(&g_deviceLock);
    return error;
}
#endif

#if defined(BROOK_GENERIC_INSTALL) || defined(BROOK_GENERIC_ESP_TEST)
namespace {
struct EspWriteLease {
    Device* alias;
    DeviceGptAlias partition;
    const Process* owner;
    uint64_t incarnation, epoch, serial;
    bool inIo;
};
EspWriteLease g_espWriter{};
uint64_t g_espSerial = 0;

struct EspAnchor {
    Device* parent;
    uint32_t entry;
    PartUuid uuid;
    VolumeExtent bytes;
};

bool ReadGenericEspAnchor(EspAnchor& out)
{
    BootInstallStorage storage{};
    BootInstallVolumes volumes{};
    BootInstallAccess access{};
    BootInstallPolicy policy{};
    // The frozen generic loader authenticates a normal pair before making
    // these records. It does not emit BootTimingVerifiedKernel.
    constexpr uint32_t required = BootTimingValid | BootTimingInstallStorage |
        BootTimingInstallVolumes | BootTimingInstallAccess | BootTimingInstallPolicy;
    const auto flags = BootTimingHandoffFlags();
    if ((flags & required) != required || (flags & BootTimingRecovery) ||
        !BootTimingHandoffInstallStorage(&storage) || !BootTimingHandoffInstallVolumes(&volumes) ||
        !BootTimingHandoffInstallAccess(&access) || !BootTimingHandoffInstallPolicy(&policy) ||
        !BootInstallPolicyValid(policy) || !GenericSataVolumeHandoffMatches(storage, volumes, access))
        return false;
    auto* parent = AhciGenericBootParent(storage);
    if (!parent || storage.espBlockSize != 512) return false;
    const auto status = AhciReadOnlyGetStatus();
    const auto physical = status.physicalSectorBytes;
    const VolumeExtent bytes{storage.espStartLba * 512, storage.espSectors * 512};
    if (!status.ready || status.quarantined || status.logicalSectorBytes != 512 || physical < 512 ||
        (physical & (physical - 1)) || bytes.start % physical || bytes.length % physical ||
        storage.espStartLba > status.sectors || storage.espSectors > status.sectors - storage.espStartLba)
        return false;
    out = {parent, storage.espPartitionNumber, GenericPartUuid(storage.espPartUuid), bytes};
    return true;
}

Device* GenericEspAliasLocked(const EspAnchor& anchor, uint64_t epoch)
{
    const auto* esp = g_genericNormal.Esp();
    // Hotplug can advance the inventory epoch while the boot parent stays pinned.
    // A new transaction uses the current epoch and must still match the boot ESP.
    if (g_genericMode != GenericMode::Normal || !epoch || epoch != g_genericInventory ||
        anchor.parent != g_genericPinnedBootParent ||
        !esp || esp->mode != VolumeMode::ReadOnly || esp->alias.entry != anchor.entry ||
        !(esp->uuid == anchor.uuid) || !(esp->bytes == anchor.bytes))
        return nullptr;

    Device* alias = nullptr;
    for (size_t i = 0; i < g_deviceCount; ++i) {
        const auto& binding = g_genericBindings[i];
        if (binding.parent != anchor.parent || VolumeLocked(binding) != esp) continue;
        if (alias) return nullptr;
        alias = g_devices[i];
    }
    return alias;
}

bool OwnsGenericEspLocked(Device* esp, uint64_t serial, const Process* caller)
{
    const auto& lease = g_espWriter;
    return caller && serial && lease.serial == serial && lease.alias == esp &&
        lease.owner == caller && lease.incarnation == caller->incarnation;
}

bool BeginGenericEspIo(Device* esp, uint64_t serial, uint64_t offset, uint64_t length,
                       DeviceGptAlias& out)
{
    const auto* caller = reinterpret_cast<const Process*>(WriteCaller());
    SpinLockAcquire(&g_deviceLock);
    SpinLockAcquire(&g_writeLock);
    auto& lease = g_espWriter;
    const auto& range = lease.partition.bytes;
    const bool admitted = OwnsGenericEspLocked(esp, serial, caller) && !lease.inIo &&
        lease.epoch == g_genericInventory && !g_writes.Closed() &&
        offset <= range.length && length <= range.length - offset &&
        g_writes.Enter(reinterpret_cast<uintptr_t>(caller));
    if (admitted) {
        lease.inIo = true;
        out = lease.partition;
    }
    SpinLockRelease(&g_writeLock);
    SpinLockRelease(&g_deviceLock);
    return admitted;
}
void EndGenericEspIo()
{
    SpinLockAcquire(&g_writeLock);
    g_espWriter.inIo = false;
    g_writes.Leave();
    SpinLockRelease(&g_writeLock);
}
} // namespace

Device* DeviceGenericEspAlias(uint64_t inventoryEpoch)
{
    EspAnchor anchor{};
    if (!ReadGenericEspAnchor(anchor)) return nullptr;
    SpinLockAcquire(&g_deviceLock);
    auto* result = GenericEspAliasLocked(anchor, inventoryEpoch);
    SpinLockRelease(&g_deviceLock);
    return result;
}

uint64_t DeviceBeginGenericEspWriter(Device* esp, uint64_t inventoryEpoch)
{
    const auto* caller = reinterpret_cast<const Process*>(WriteCaller());
    EspAnchor anchor{};
    if (!esp || !caller || !caller->incarnation || !ReadGenericEspAnchor(anchor)) return 0;
    SpinLockAcquire(&g_deviceLock);
    const auto* binding = BindingLocked(esp);
    SpinLockAcquire(&g_writeLock);
    const bool admitted = binding && GenericEspAliasLocked(anchor, inventoryEpoch) == esp &&
        !g_espWriter.serial && g_espSerial != ~uint64_t{0} && !g_privateBootWrite.parent &&
        !g_writes.Closed() && g_blockLeases.AllowOrdinary(reinterpret_cast<uintptr_t>(anchor.parent),
                anchor.bytes.start, anchor.bytes.length) &&
        g_blockLeases.AllowOrdinary(reinterpret_cast<uintptr_t>(esp), 0, anchor.bytes.length) &&
        g_writes.Enter(reinterpret_cast<uintptr_t>(caller));
    uint64_t serial = 0;
    if (admitted) {
        serial = ++g_espSerial;
        g_espWriter = {esp, binding->partition, caller, caller->incarnation, inventoryEpoch, serial, false};
        ++g_genericInflight;
    }
    SpinLockRelease(&g_writeLock);
    SpinLockRelease(&g_deviceLock);
    return serial;
}

bool DeviceOwnsGenericEspWriter(Device* esp, uint64_t writer)
{
    const auto* caller = reinterpret_cast<const Process*>(WriteCaller());
    SpinLockAcquire(&g_writeLock);
    const bool owned = OwnsGenericEspLocked(esp, writer, caller);
    SpinLockRelease(&g_writeLock);
    return owned;
}

int DeviceWriteGenericEsp(Device* esp, uint64_t writer, uint64_t offset, const void* input, uint64_t length)
{
    if (!input || !length || offset % 512 || length % 512 || length > uint64_t{0x7fffffff}) return -22;
    DeviceGptAlias scope{};
    if (!BeginGenericEspIo(esp, writer, offset, length, scope)) return -30;
    const int result = AhciGenericDataWrite({scope.parent, scope.bytes}, scope.bytes.start + offset, input, length);
    EndGenericEspIo();
    return result;
}

int DeviceFlushGenericEsp(Device* esp, uint64_t writer)
{
    DeviceGptAlias scope{};
    if (!BeginGenericEspIo(esp, writer, 0, 0, scope)) return -30;
    const int result = AhciGenericDataFlush({scope.parent, scope.bytes});
    EndGenericEspIo();
    return result;
}

bool DeviceEndGenericEspWriter(Device* esp, uint64_t writer)
{
    const auto* caller = reinterpret_cast<const Process*>(WriteCaller());
    SpinLockAcquire(&g_deviceLock);
    SpinLockAcquire(&g_writeLock);
    const bool owned = OwnsGenericEspLocked(esp, writer, caller) && !g_espWriter.inIo;
    if (owned) {
        g_espWriter = {};
        ReleaseGenericInflightLocked();
        g_writes.Leave();
    }
    SpinLockRelease(&g_writeLock);
    SpinLockRelease(&g_deviceLock);
    return owned;
}
#endif

bool DeviceGenericBootCheckView(Device* data)
{
    SpinLockAcquire(&g_deviceLock);
    bool admitted = data && data == g_genericPinnedBootData && !g_genericDataMountReady;
#if defined(BROOK_GENERIC_INSTALL) || defined(BROOK_HOST_TEST)
    admitted &= !g_genericCheckedData.generation;
#endif
    SpinLockRelease(&g_deviceLock);
    return admitted;
}

bool DeviceAdmitCheckedGenericBootMount(Device* data, bool admitted)
{
    SpinLockAcquire(&g_deviceLock);
    bool pinned = data && data == g_genericPinnedBootData;
#if defined(BROOK_GENERIC_INSTALL) || defined(BROOK_HOST_TEST)
    pinned &= !admitted || !g_genericCheckedData.readOnlyRetired;
#endif
    if (pinned)
        g_genericDataMountReady = admitted;
    SpinLockRelease(&g_deviceLock);
    return pinned;
}

bool DevicePublishGenericRecoveryStorage(const RecoveryVolumeAdmission& recovery, uint64_t inventoryEpoch)
{
    SpinLockAcquire(&g_deviceLock);
    const bool admitted = PublishableLocked(recovery, inventoryEpoch);
    if (admitted) {
        g_genericRecovery = recovery;
        g_genericGeneration = recovery.Generation();
        g_genericMode = GenericMode::Recovery;
    }
    SpinLockRelease(&g_deviceLock);
    return admitted;
}

int DeviceGenericDiscoveryRead(Device* parent, uint64_t inventoryEpoch, uint64_t offset,
                               void* output, uint32_t bytes)
{
    if (!output || !bytes || bytes > 1024 * 1024)
        return -22;
    SpinLockAcquire(&g_deviceLock);
    const auto* binding = BindingLocked(parent);
    const auto* driver = binding && !binding->partition.entry && g_genericMode == GenericMode::Unresolved &&
                         inventoryEpoch == g_genericInventory ? binding->driver : nullptr;
    if (driver)
        ++g_genericInflight;
    SpinLockRelease(&g_deviceLock);
    if (!driver)
        return -13;
    const uint64_t count = driver->block_count ? driver->block_count(parent) : 0;
    const uint32_t size = driver->block_size ? driver->block_size(parent) : 0;
    int result = -22;
    if (size && count <= (~uint64_t{0}) / size && offset <= count * size && bytes <= count * size - offset)
        result = driver->read ? driver->read(parent, offset, output, bytes) : -19;
    EndDispatch();
    return result;
}

bool DeviceAdmitStorageMount(Device* device, bool& readOnly)
{
    if (!DeviceGenericStorageEnabled())
        return true;
    if (GenericExempt(device))
        return true;
    SpinLockAcquire(&g_deviceLock);
    const auto* binding = BindingLocked(device);
    const auto* volume = binding ? VolumeLocked(*binding) : nullptr;
    const bool checked = g_genericMode != GenericMode::Normal || !volume ||
        volume != g_genericNormal.Data() || (device == g_genericPinnedBootData && g_genericDataMountReady);
    SpinLockRelease(&g_deviceLock);
    return checked && GenericVolumeReadOnly(device, readOnly);
}

int DeviceRecoveryWriteLeased(Device* partition, Device* extentOwner, uint64_t offset,
                              const void* data, uint64_t bytes, RecoveryWriteRequest request,
                              const ActiveRecoveryWriteLease& active)
{
    if (!DeviceGenericStorageEnabled() || !partition || !request.owner || request.owner != WriteCaller() ||
        (request.purpose == RecoveryWritePurpose::DataRepair && !extentOwner))
        return -30;
    return GenericWrite(partition, extentOwner, offset, data, bytes, request, &active).count;
}
