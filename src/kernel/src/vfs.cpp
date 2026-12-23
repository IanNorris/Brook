#include "vfs.h"
#include "device.h"
#include "device_storage_policy.h"
#include "ext2_vfs.h"
#if defined(BROOK_GENERIC_INSTALL)
#include "large_ext2_geometry.h"
#endif
#include "vfs_object.h"
#include "vfs_path.h"
#include "mount_namespace.h"
#include "fs_context.h"
#include "process.h"
#include "process_user_namespace.h"
#include "mount_namespace_state.h"
#if defined(BROOK_HOST_TEST) && !defined(BROOK_STANDALONE_TEST)
#include <new>
#else
inline void* operator new(__SIZE_TYPE__,void* pointer) noexcept { return pointer; }
#endif
#include "retained_path_walk.h"
#include "memory/file_object.h"
#include "memory/mapping_pin_registry.h"
#include "panic.h"
#include "procfs.h"
#include "memory/heap.h"
#include "serial.h"
#include "memory/virtual_memory.h"
#include "user_copy.h"
#ifndef BROOK_HOST_TEST
#include "memory/physical_memory.h"
#include "scheduler.h"
#endif
#include "sync/krwlock.h"
#include "path_walk.h"
#include "spinlock.h"
#ifndef BROOK_HOST_TEST
#include "module.h"
#else
namespace brook {
bool ModuleRetainAddresses(const uintptr_t*,uint32_t) __attribute__((weak));
Process* ProcessCurrent() __attribute__((weak));
bool ProcessCapable(Process*,UserNamespace*,unsigned) __attribute__((weak));
}
#endif

// Forward-declare SchedulerYield — weak so test builds link without the scheduler.
namespace brook { __attribute__((weak)) void SchedulerYield();
__attribute__((weak)) void WakeVfsCleanupWorker();
__attribute__((weak)) bool CompressedVfsCleanupPending();
__attribute__((weak)) void CompressedVfsCollectRetired(); }
#include "inotify.h"
#include "inotify_core.h"
// Weak so host tests that link vfs.cpp without inotify.cpp still link.
namespace brook {
__attribute__((weak)) bool InotifyMayWatch(const InotifyKey&);
__attribute__((weak)) void InotifyNotify(const InotifyKey&,const InotifyKey&,const char*,uint32_t,uint32_t);
__attribute__((weak)) void InotifyObjectRemoved(const InotifyKey&);
__attribute__((weak)) void InotifyBackingGone(const void*);
__attribute__((weak)) uint32_t InotifyNextCookie();
__attribute__((weak)) bool InotifyActive();
}

namespace brook {

// Namespace changes, initial mapping registration and resize are serialized.
// Fork/split/unmap only touch the short registry spinlock below.
static KRwLock g_fileMutationLock;
struct FileMutationGuard {
    bool write;
    explicit FileMutationGuard(bool mutation = true) : write(mutation) {
        if (write) KRwLockWriteLock(&g_fileMutationLock);
        else KRwLockReadLock(&g_fileMutationLock);
    }
    ~FileMutationGuard() {
        if (write) KRwLockWriteUnlock(&g_fileMutationLock);
        else KRwLockReadUnlock(&g_fileMutationLock);
    }
};
static bool VfsMappedPathBusy(const char* path);
static int VfsTruncateLocked(Vnode* vn, uint64_t size);

// ---- Filesystem driver registry ----

static constexpr uint32_t VFS_MAX_FS_DRIVERS = 8;

struct FsDriverEntry {
    const char*      name;
    const VfsFsOps*  ops;
    bool             used;
};

static FsDriverEntry g_fsDrivers[VFS_MAX_FS_DRIVERS];

static const VfsFsOps* FindFsDriver(const char* name)
{
    for (uint32_t i = 0; i < VFS_MAX_FS_DRIVERS; ++i)
    {
        if (!g_fsDrivers[i].used) continue;
        const char* a = g_fsDrivers[i].name;
        const char* b = name;
        while (*a && *b) { if (*a != *b) goto next; ++a; ++b; }
        if (*a == *b) return g_fsDrivers[i].ops;
    next:;
    }
    return nullptr;
}

static bool VfsPinProvider(const uintptr_t* addresses,uint32_t count)
{
#ifdef BROOK_HOST_TEST
    if(!ModuleRetainAddresses)return true; // hosted backends have process lifetime
#endif
    return ModuleRetainAddresses(addresses,count);
}

bool VfsRegisterFs(const char* name, const VfsFsOps* ops)
{
    if (!name || !ops) return false;
    FileMutationGuard mutation;
    // Pin the table before reading it, then pin every callback/name owner.
    // Retention is permanent, as for scheduler providers; unregistering a name
    // cannot unload callbacks still referenced by backing or backend objects.
    const uintptr_t table=reinterpret_cast<uintptr_t>(ops);
    if(!VfsPinProvider(&table,1))return false;
    uintptr_t addresses[25];uint32_t count=0;
    addresses[count++]=reinterpret_cast<uintptr_t>(name);
#define VFS_PIN_CALLBACK(field) if(ops->field)addresses[count++]=reinterpret_cast<uintptr_t>(ops->field)
    VFS_PIN_CALLBACK(mount);VFS_PIN_CALLBACK(unmount);VFS_PIN_CALLBACK(open);
    VFS_PIN_CALLBACK(stat_path);VFS_PIN_CALLBACK(lstat_path);VFS_PIN_CALLBACK(unlink);
    VFS_PIN_CALLBACK(mkdir);VFS_PIN_CALLBACK(rename);VFS_PIN_CALLBACK(symlink);
    VFS_PIN_CALLBACK(readlink);VFS_PIN_CALLBACK(sync);VFS_PIN_CALLBACK(set_times);
    VFS_PIN_CALLBACK(open_mode);VFS_PIN_CALLBACK(chmod);VFS_PIN_CALLBACK(remove_path);
    VFS_PIN_CALLBACK(can_unmount);VFS_PIN_CALLBACK(chown);VFS_PIN_CALLBACK(open_mode_checked);
    VFS_PIN_CALLBACK(check_access);VFS_PIN_CALLBACK(check_access_real);VFS_PIN_CALLBACK(create_socket);
    VFS_PIN_CALLBACK(root_object);VFS_PIN_CALLBACK(vnode_object);
#undef VFS_PIN_CALLBACK
    if(!VfsPinProvider(addresses,count) || !ops->mount)return false;
    for (uint32_t i = 0; i < VFS_MAX_FS_DRIVERS; ++i)
    {
        if (!g_fsDrivers[i].used)
        {
            g_fsDrivers[i].name = name;
            g_fsDrivers[i].ops  = ops;
            g_fsDrivers[i].used = true;
            SerialPrintf("VFS: registered filesystem '%s'\n", name);
            return true;
        }
    }
    SerialPrintf("VFS: fs driver table full, cannot register '%s'\n", name);
    return false;
}

bool VfsUnregisterFs(const char* name)
{
    if (!name) return false;
    FileMutationGuard mutation;
    for (uint32_t i = 0; i < VFS_MAX_FS_DRIVERS; ++i)
    {
        if (!g_fsDrivers[i].used) continue;
        const char* a = g_fsDrivers[i].name;
        const char* b = name;
        while (*a && *b) { if (*a != *b) goto next2; ++a; ++b; }
        if (*a == *b) { g_fsDrivers[i].used = false; return true; }
    next2:;
    }
    return false;
}

// ---- Mount table ----

// Traversal safety bound, independent of the number of allocated attachments.
static constexpr uint32_t VFS_MAX_MOUNT_DEPTH = 4096;

// A driver mount is backing, not a namespace attachment. Copies and binds
// retain this object instead of calling the driver's mount callback again.
struct MountBacking {
    const VfsFsOps* fsOps;
    void* mountPriv;
    uint8_t pdrv;
    uint64_t references;
    uint64_t ownerIncarnation;
    int ownerCloseError; // failed teardown after release of an exclusive write window
    bool systemInternal;
    bool volatileBacking;
    bool independent; // fresh instances never participate in legacy device coalescing
#if defined(BROOK_GENERIC_INSTALL)
    bool checkedBootBacking; // pinned through the final sync transaction
#endif
    MountBacking* next;
    void RetainLocked() {
        if(!references || references==~uint64_t{0})__builtin_trap();
        ++references;
    }
};
static MountBacking* g_backings;
#if defined(BROOK_GENERIC_INSTALL)
static void* g_checkedGenericWritableBacking;
static bool g_checkedBackingDrained;
#endif
static bool BootBackingPinned(const MountBacking* backing)
{
#if defined(BROOK_GENERIC_INSTALL)
    return backing->systemInternal || backing->checkedBootBacking;
#else
    return backing->systemInternal;
#endif
}

struct MountEntry;
struct MountNamespace {
    MountNamespaceState life;
    MountEntry* root=nullptr;
    uint64_t identity=1; // initial namespace; private IDs never reused
    MountNamespace* retireNext=nullptr;
    bool initial=false;
    UserNamespace* userOwner=nullptr; // owned; immutable after activation
};
static MountNamespace g_initialNamespace;
static IrqSpinLock g_namespaceRetirementLock;
static MountNamespace* g_namespaceRetirements;
static bool g_mountCleanupPending;
static constexpr uint64_t MOUNT_DETACHED=uint64_t{1}<<63;

struct MountEntry {
    MountEntry* next;
    MountNamespace* owner; // borrowed only while registered; namespace registry lease pins storage
    uint64_t referenceState; // publication + path/vnode holds; high bit marks detach
    VfsObject* rootObject; // retained root for fresh and bind mounts
    char             mountPoint[PathMax];
    char             fsType[16];     // filesystem type name (e.g. "fatfs", "ext2")
    MountBacking*    backing;     // owned driver-mount reference
    bool             used;
    uint64_t         vnodeHolds;
    uint64_t         nonDirectoryHolds; // data/exec/read handles, including pending writeback
    uint64_t         pathHolds;
    uint64_t         publication;
    VfsPath          covered;
    VfsPath          coveredParent; // owned exact parent for a unique regular-file mountpoint
    char             coveredName[256];
    bool             rootFileUnlinked; // historical source label, never rebound to a replacement
    uint64_t         rootIdentity;
    const VfsObjectOps* rootObjectOps;
    bool             rootIdentityKnown;
    bool             linked;
    bool             detachSelected;
    bool             bindAttachment;
    bool             lockedInherited;
    // Conservative, transaction-protected lookup hints. Once set they stay
    // true for this attachment's lifetime; a stale true only costs a scan.
    bool             mayHaveCoveredMounts;
    bool             mayHaveVirtualMountAncestors;
    // Reporting metadata, never lookup authority. Prepared under the VFS
    // transaction and copied/updated atomically under the metadata view lock.
    char             physicalRoot[PathMax];
    uint64_t         rootDevice;
    uint64_t         attributes;
    uint64_t         lockedAttributes;
};
static uint64_t VfsMountAttributes(const MountEntry* mount) {
    const auto attributes=__atomic_load_n(&mount->attributes,__ATOMIC_ACQUIRE);
    const auto* backing=mount->backing;
    return backing && backing->fsOps->write_fenced && backing->fsOps->write_fenced(backing->mountPriv)
        ?attributes|MountReadOnly:attributes;
}
static bool VfsReadOnly(const MountEntry* mount) { return mount && (VfsMountAttributes(mount)&MountReadOnly); }
static bool VfsNoExec(const MountEntry* mount) { return mount && (VfsMountAttributes(mount)&MountNoExec); }

bool VfsCanAccessSystemFiles()
{
#if defined(BROOK_HOST_TEST)
    if(!ProcessCurrent)return true;
#endif
    auto* caller=ProcessCurrent();
    if(!caller || caller->isKernelThread)return true;
#if defined(BROOK_HOST_TEST)
    if(!ProcessCapable)return false;
#endif
    return ProcessCapable(caller,nullptr,CapSysAdmin);
}

static bool VfsBackingOwnerDenied(const MountBacking* backing)
{
    if(!backing->ownerIncarnation)return false;
#if defined(BROOK_HOST_TEST)
    if(!ProcessCurrent)return true;
#endif
    const auto* caller=ProcessCurrent();
    return !caller || caller->incarnation!=backing->ownerIncarnation;
}

static bool VfsSystemMountDenied(const MountEntry* mount)
{
    if(!mount)return false;
    if(VfsBackingOwnerDenied(mount->backing))return true;
    return __atomic_load_n(&mount->backing->systemInternal,__ATOMIC_ACQUIRE) &&
        !VfsCanAccessSystemFiles();
}
static bool VfsSystemVnodeDenied(const Vnode* node)
{
    return node && VfsSystemMountDenied(static_cast<MountEntry*>(node->mountOwner));
}
bool VfsMountNoExec(const Vnode* vn) { return vn && VfsNoExec(static_cast<MountEntry*>(vn->mountOwner)); }
bool VfsMountReadOnly(const Vnode* vn) { return vn && VfsReadOnly(static_cast<MountEntry*>(vn->mountOwner)); }
static bool VfsNodevDenied(const MountEntry* mount,const VnodeStat& stat,int flags)
{
    const uint16_t type=stat.mode&0170000;
    return (VfsMountAttributes(mount)&MountNoDev) && !(flags&VFS_O_METADATA) && (type==0020000 || type==0060000);
}

// Membership is protected by the sleeping VFS transaction. Short metadata
// readers (including procfs callbacks already in that transaction) use viewLock
// so they never recursively acquire the sleeping lock or observe freed nodes.
static IrqSpinLock g_mountViewLock;
static uint64_t g_mountTableGeneration;
static void VfsMountTableChanged() { __atomic_add_fetch(&g_mountTableGeneration,1,__ATOMIC_RELEASE); }
uint64_t VfsMountTableGeneration() { return __atomic_load_n(&g_mountTableGeneration,__ATOMIC_ACQUIRE); }
static void VfsNoteMountLookupEdgesLocked(const VfsPath& covered);
struct MountRegistry {
    MountEntry* head=nullptr;
    uint32_t count=0;
    struct Iterator {
        MountEntry* value;
        MountEntry& operator*() const { return *value; }
        Iterator& operator++() { value=value->next;return *this; }
        bool operator!=(Iterator other) const { return value!=other.value; }
    };
    Iterator begin() const { return {head}; }
    Iterator end() const { return {nullptr}; }
    MountEntry* At(uint32_t index) const {
        auto* node=head;while(node && index--)node=node->next;return node;
    }
    void Publish(MountEntry* node,bool isRoot=false) {
        VfsNoteMountLookupEdgesLocked(node->covered);
        auto flags=IrqSpinLockAcquire(&g_mountViewLock);
        node->next=head;head=node;++count;
        if(isRoot)node->owner->root=node;
        IrqSpinLockRelease(&g_mountViewLock,flags);
        VfsMountTableChanged();
    }
#if defined(BROOK_GENERIC_INSTALL)
    void PublishPair(MountEntry* first, MountEntry* second) {
        VfsNoteMountLookupEdgesLocked(first->covered);
        VfsNoteMountLookupEdgesLocked(second->covered);
        auto flags = IrqSpinLockAcquire(&g_mountViewLock);
        second->next = head;
        first->next = second;
        head = first;
        count += 2;
        IrqSpinLockRelease(&g_mountViewLock, flags);
        VfsMountTableChanged();
    }
#endif
    void Remove(MountEntry* node) {
        auto flags=IrqSpinLockAcquire(&g_mountViewLock);
        auto** entry=&head;while(*entry && *entry!=node)entry=&(*entry)->next;
        if(!*entry || !count)__builtin_trap();
        *entry=node->next;node->next=nullptr;node->used=false;--count;
        if(node->owner && node->owner->root==node)node->owner->root=nullptr;
        IrqSpinLockRelease(&g_mountViewLock,flags);
        VfsMountTableChanged();
    }
};
static MountRegistry g_mounts;
struct MountViewGuard {
    uint64_t flags;
    MountViewGuard():flags(IrqSpinLockAcquire(&g_mountViewLock)) {}
    ~MountViewGuard() { IrqSpinLockRelease(&g_mountViewLock,flags); }
};
static MountEntry*& g_rootMount=g_initialNamespace.root;
static MountEntry* g_retiredMounts;
static bool VfsMountPublished(const MountEntry& mount) {
    return mount.used && mount.owner && mount.owner->life.Published();
}
static void VfsMountHold(MountEntry* mount) {
    const uint64_t before=__atomic_fetch_add(&mount->referenceState,uint64_t{1},__ATOMIC_RELAXED);
    if(!(before&~MOUNT_DETACHED) || (before&~MOUNT_DETACHED)==MOUNT_DETACHED-1)__builtin_trap();
}
void VfsWakeMountCleanup() { if(WakeVfsCleanupWorker)WakeVfsCleanupWorker(); }
static void VfsRequestMountCleanup(bool wake=true) {
    __atomic_store_n(&g_mountCleanupPending,true,__ATOMIC_RELEASE);
    if(wake)VfsWakeMountCleanup();
}
bool VfsMountCleanupPending() { return __atomic_load_n(&g_mountCleanupPending,__ATOMIC_ACQUIRE) || (CompressedVfsCleanupPending && CompressedVfsCleanupPending()); }
static void VfsMountDrop(MountEntry* mount) {
    const uint64_t before=__atomic_fetch_sub(&mount->referenceState,uint64_t{1},__ATOMIC_ACQ_REL);
    if(!(before&~MOUNT_DETACHED))__builtin_trap();
    // No pointer dereference after dropping the last hold: a collector may
    // already have freed this record. Work notification owns no record pointer.
    if(before==(MOUNT_DETACHED|1))VfsRequestMountCleanup();
}
static void VfsCollectRetiredMountsLocked();
static uint64_t g_mountPublication;

// All backing registry/reference changes occur in a sleeping VFS mutation
// transaction. Zero-reference backings remain registered if final teardown
// fails; global sync reaches them and retries retirement without losing data.
static int VfsBackingUnmountLocked(MountBacking* backing)
{
    if(backing->fsOps->can_unmount && !backing->fsOps->can_unmount(backing->mountPriv))return -16;
    int error=backing->fsOps->unmount?backing->fsOps->unmount(backing->mountPriv):0;
    return error>0?-5:error;
}
static void VfsBackingFreeLocked(MountBacking* backing)
{
    auto** link=&g_backings;
    while(*link && *link!=backing)link=&(*link)->next;
    if(!*link || backing->references)__builtin_trap();
    *link=backing->next;
    if(InotifyBackingGone)InotifyBackingGone(backing); // before the address can be reused
    kfree(backing);
}
static int VfsBackingDropLocked(MountBacking* backing,bool deferFailure=false)
{
    if(!backing || !backing->references)__builtin_trap();
    if(backing->references>1) { --backing->references;return 0; }
    int error=VfsBackingUnmountLocked(backing);
    // Explicit unmount keeps its attachment and reference on failure. Private
    // construction rollback instead leaves an unreachable registry entry for
    // checked sync to flush/retry, with no borrowed stack or attachment pointer.
    if(error && !deferFailure)return error;
    backing->references=0;
    if(!error)VfsBackingFreeLocked(backing);
    return error;
}

// Called under the namespace lock before a newly opened vnode is published.
// Final close drops the hold only after the backend has finished using it.
// ---- inotify identities and event delivery ----
// Bits of Vnode::inotifyFlags.
static constexpr uint8_t VfsInotifyKeys=1,VfsInotifyWrite=2,VfsInotifySilent=4,VfsInotifyOwnsName=8;
static bool VfsInotifyActive() { return InotifyActive && InotifyActive(); }
static bool VfsInotifyMay(const InotifyKey& key) { return InotifyMayWatch && InotifyMayWatch(key); }
static InotifyKey VfsInotifyKey(const void* attachment,const VfsObject* object)
{
    if(!attachment || !object)return {};
    return {static_cast<const MountEntry*>(attachment)->backing,object->ops,object->identity};
}
// Deliver mask to the object's watches and, with name, to the parent's.
static void VfsInotifyEvent(const InotifyKey& object,const InotifyKey& parent,const char* name,uint32_t mask,uint32_t cookie=0)
{
    if(!InotifyNotify || (!VfsInotifyMay(object) && !(name && name[0] && VfsInotifyMay(parent))))return;
    InotifyNotify(object,parent,name && name[0]?name:nullptr,mask,cookie);
}
// Directory-entry event (create/delete/move) in parent.
static void VfsInotifyEntry(const void* attachment,const VfsObject* parent,const char* name,uint32_t mask,uint32_t cookie=0)
{
    VfsInotifyEvent({},VfsInotifyKey(attachment,parent),name,mask,cookie);
}
// The object lost a link: its last (or a directory) reports IN_DELETE_SELF
// and IN_IGNORED; a remaining hard link reports the link-count IN_ATTRIB.
static void VfsInotifyLinkDropped(const void* attachment,const VfsObject* object,const VnodeStat& stat)
{
    const InotifyKey key=VfsInotifyKey(attachment,object);
    if(!VfsInotifyMay(key))return;
    if(!stat.isDir)InotifyNotify(key,{},nullptr,InotifyAttrib,0);
    if((stat.isDir || stat.nlink<=1) && InotifyObjectRemoved)InotifyObjectRemoved(key);
}
static InotifyKey VfsInotifyVnodeKey(const Vnode* node)
{
    if(node->inotifyFlags&VfsInotifyKeys)return node->inotifyObject;
    return VfsInotifyKey(node->mountOwner,node->backendObject);
}
// Events on an open description: modify, attrib, open and close. Only
// VFS-admitted vnodes (mountOwner set) have initialized inotify fields.
static void VfsInotifyVnodeEvent(Vnode* node,uint32_t mask)
{
    if(!node || !node->mountOwner || (node->inotifyFlags&VfsInotifySilent))return;
    if(node->type==VnodeType::Dir)mask|=InotifyIsDir;
    VfsInotifyEvent(VfsInotifyVnodeKey(node),node->inotifyParent,node->inotifyName,mask);
}
static void VfsInotifyForgetName(Vnode* node)
{
    if(node->inotifyFlags&VfsInotifyOwnsName)kfree(const_cast<char*>(node->inotifyName));
    node->inotifyName=nullptr;node->inotifyFlags&=static_cast<uint8_t>(~VfsInotifyOwnsName);
}
// Record the opened object and, for regular files, its entry so later
// IN_MODIFY/IN_CLOSE_* also reach watches on the containing directory.
static void VfsInotifyRecordOpen(Vnode* node,const void* attachment,const VfsObject* object,
                                 const void* parentAttachment,const VfsObject* parent,const char* leaf)
{
    if(!node || !node->mountOwner)return;
    node->inotifyObject=VfsInotifyKey(attachment,object);
    node->inotifyFlags|=VfsInotifyKeys;
    VfsInotifyForgetName(node);node->inotifyParent={};
    if(node->type!=VnodeType::File || !parent || !leaf || !leaf[0])return;
    node->inotifyParent=VfsInotifyKey(parentAttachment,parent);
    uint32_t length=0;while(leaf[length])++length;
    // Share the remembered opening path's final component when it matches.
    if(const char* path=node->directoryPath) {
        uint32_t total=0;while(path[total])++total;
        if(total>length && path[total-length-1]=='/') {
            bool same=true;for(uint32_t i=0;i<length && same;++i)same=path[total-length+i]==leaf[i];
            if(same){node->inotifyName=path+total-length;return;}
        }
    }
    auto* copy=static_cast<char*>(kmalloc(length+1));
    if(!copy)return;
    for(uint32_t i=0;i<=length;++i)copy[i]=leaf[i];
    node->inotifyName=copy;node->inotifyFlags|=VfsInotifyOwnsName;
}
InotifyKey VfsPathInotifyKey(const VfsPath& path) { return VfsInotifyKey(path.attachment,path.object); }

static void VfsAttachMount(Vnode* vnode, MountEntry* mount,int flags)
{
    vnode->streamPipe=nullptr;vnode->streamOwner=nullptr;vnode->streamRelease=nullptr;
    vnode->inotifyObject={};vnode->inotifyParent={};vnode->inotifyName=nullptr;
    vnode->inotifyFlags=static_cast<uint8_t>(((flags&VFS_O_WRITE)?VfsInotifyWrite:0)|((flags&VFS_O_METADATA)?VfsInotifySilent:0));
    VfsMountHold(mount);vnode->mountOwner=mount;
    vnode->mountDataHold=vnode->type!=VnodeType::Dir && !(flags&VFS_O_METADATA);
    if(vnode->mountDataHold && __atomic_fetch_add(&mount->nonDirectoryHolds,uint64_t{1},__ATOMIC_ACQ_REL)==~uint64_t{0})__builtin_trap();
    __atomic_fetch_add(&mount->vnodeHolds,uint64_t{1},__ATOMIC_RELAXED);
}

// ---- String helpers ----

static uint32_t StrLen(const char* s)
{
    uint32_t n = 0;
    while (s && s[n]) ++n;
    return n;
}

static void StrCopy(char* dst, const char* src, uint32_t maxLen)
{
    uint32_t i = 0;
    while (i + 1 < maxLen && src[i]) { dst[i] = src[i]; ++i; }
    dst[i] = '\0';
}

static bool StrEq(const char* a, const char* b)
{
    while (*a && *b) { if (*a != *b) return false; ++a; ++b; }
    return *a == *b;
}

struct VfsRenameLabels {
    struct Change { Change* next;MountEntry* mount;char label[PathMax];char physicalRoot[PathMax]; };
    Change* head=nullptr;
    ~VfsRenameLabels() { while(head) { auto* next=head->next;kfree(head);head=next; } }
    int Add(MountEntry* mount,const char* prefix,const char* suffix,const char* physicalRoot=nullptr) {
        if(!mount || !prefix || !suffix)return -22;
        const auto prefixLength=StrLen(prefix),suffixLength=StrLen(suffix);
        if(prefixLength>=sizeof(Change::label) || suffixLength>=sizeof(Change::label)-prefixLength ||
           StrLen(physicalRoot?physicalRoot:mount->physicalRoot)>=sizeof(Change::physicalRoot))return -36;
        auto* change=static_cast<Change*>(kmalloc(sizeof(Change)));
        if(!change)return -12;
        change->mount=mount;StrCopy(change->label,prefix,sizeof(change->label));
        const uint32_t length=StrLen(prefix);
        StrCopy(change->label+length,suffix,sizeof(change->label)-length);
        StrCopy(change->physicalRoot,physicalRoot?physicalRoot:mount->physicalRoot,sizeof(change->physicalRoot));
        change->next=head;head=change;return 0;
    }
    void Apply() {
        MountViewGuard held;
        for(auto* change=head;change;change=change->next) {
            StrCopy(change->mount->mountPoint,change->label,sizeof(change->mount->mountPoint));
            StrCopy(change->mount->physicalRoot,change->physicalRoot,sizeof(change->mount->physicalRoot));
        }
    }
};
static int VfsPrepareBackingRenameLabelsLocked(MountBacking* backing,const char* oldPhysical,
                                               const char* newPhysical,VfsRenameLabels& labels,uint64_t exactFileInode=0);

static bool VfsHasFileRootsLocked(MountBacking* backing,uint64_t inode)
{
    for(const auto& mount:g_mounts)
        if(VfsMountPublished(mount) && mount.coveredParent.object && mount.backing==backing && mount.rootIdentity==inode)return true;
    return false;
}
static void VfsMarkFileRootsUnlinkedLocked(MountBacking* backing,uint64_t inode,const char* exactPath=nullptr)
{
    if(!inode)return;
    MountViewGuard held;
    for(auto& mount:g_mounts)
        if(VfsMountPublished(mount) && mount.coveredParent.object && mount.backing==backing && mount.rootIdentity==inode) {
            const char* label=mount.physicalRoot;while(*label=='/')++label;
            const char* path=exactPath;while(path && *path=='/')++path;
            if(!path || StrEq(label,path))mount.rootFileUnlinked=true;
        }
}

// Legacy kernel/driver path callbacks address the filesystem backing root.
// A directory bind has a different attachment root: project the visible suffix
// onto its retained object's current physical name inside the same transaction.
// Caller-owned storage avoids shared per-CPU buffers across sleeping callbacks.
static MountEntry* VfsLegacyMountPathLocked(MountEntry* mount,const char* suffix,
                                           const char** out,char* physical)
{
    if(!mount || !out)return mount;
    if(!suffix[0])suffix="/";
    if(!mount->rootObject) {*out=suffix;return mount;}
    if(!physical || !mount->rootObject->ops->directory_path)return nullptr;
    if(mount->rootObject->ops->directory_path(mount->rootObject,physical,PathMax))return nullptr;
    if(physical[0]!='/')return nullptr;
    uint32_t prefix=StrLen(physical),length=StrLen(suffix);
    if(length==1 && suffix[0]=='/') {*out=physical;return mount;}
    if(prefix==1)prefix=0;
    const bool slash=suffix[0]!='/';
    if(prefix+length+unsigned(slash)>=PathMax)return nullptr;
    if(slash)physical[prefix++]='/';
    StrCopy(physical+prefix,suffix,PathMax-prefix);*out=physical;return mount;
}

// Find the best (longest-prefix) mount for a given absolute path.
// Returns the mount entry and sets *relPath to the path within the mount.
static bool VfsLegacyMountAliasMatchesLocked(const char* path,uint32_t length,MountEntry* mount);
static MountEntry* FindMount(const char* absPath, const char** relPath,char* physical=nullptr)
{
    MountEntry* best      = nullptr;
    uint32_t    bestLen   = 0;
    if(g_rootMount && g_rootMount->rootIdentityKnown) {
        // A longest-prefix scan can resurrect descendants hidden by an
        // overmount. Follow visible attachment edges from the current root.
        best=g_rootMount;
        for(uint32_t step=0;step<VFS_MAX_MOUNT_DEPTH;++step) {
            MountEntry* next=nullptr;uint32_t nextLength=~uint32_t{0};
            for(auto& mount:g_mounts) {
                if(!VfsMountPublished(mount) || !mount.linked || mount.covered.attachment!=best)continue;
                const uint32_t length=StrLen(mount.mountPoint);bool match=true;
                for(uint32_t i=0;i<length;++i)if(absPath[i]!=mount.mountPoint[i]) { match=false;break; }
                if(!match) {
                    // The label is only a report from the underlying backend.
                    // FAT may report an uppercase short name for an originally
                    // lowercase mountpoint. Confirm any ASCII case alias by
                    // walking actual object identities, never by folding paths
                    // on a case-sensitive filesystem.
                    bool folded=true;
                    for(uint32_t i=0;i<length;++i) {
                        char a=absPath[i],b=mount.mountPoint[i];
                        if(!a) {folded=false;break;}
                        if(a>='A' && a<='Z')a+=32;
                        if(b>='A' && b<='Z')b+=32;
                        if(a!=b) {folded=false;break;}
                    }
                    if(!folded || (absPath[length] && absPath[length]!='/') ||
                       !VfsLegacyMountAliasMatchesLocked(absPath,length,&mount))continue;
                } else if(absPath[length] && absPath[length]!='/')continue;
                if(length<nextLength) { next=&mount;nextLength=length; }
            }
            if(!next)break;
            best=next;
        }
        bestLen=StrLen(best->mountPoint);
        return VfsLegacyMountPathLocked(best,absPath+bestLen,relPath,physical);
    }

    for(auto& candidate:g_mounts)
    {
        if (!VfsMountPublished(candidate) || candidate.owner!=&g_initialNamespace) continue;
        uint32_t mpLen = StrLen(candidate.mountPoint);
        bool match = true;
        for (uint32_t j = 0; j < mpLen; ++j) {
            if (absPath[j] != candidate.mountPoint[j]) { match = false; break; }
        }
        if (!match) continue;
        if (mpLen > 1 && absPath[mpLen] != '\0' && absPath[mpLen] != '/') continue;
        if (mpLen > bestLen || (mpLen==bestLen && best && candidate.publication>best->publication)) { bestLen = mpLen; best = &candidate; }
    }

    return VfsLegacyMountPathLocked(best,absPath+bestLen,relPath,physical);
}

static int VfsLstatPathRaw(const char* path, VnodeStat* st)
{
    if (!path || !st) return -1;
    *st = {};

    PathBuffer physicalRelative;if(!physicalRelative.allocate()){ return -12; }
    const char* relPath = nullptr;
    MountEntry* mount   = FindMount(path, &relPath,physicalRelative);
    if (!mount || !mount->backing->fsOps) return -2;
    if(VfsSystemMountDenied(mount))return -13;

    int result = -2;
    if (mount->backing->fsOps->lstat_path)
        result = mount->backing->fsOps->lstat_path(mount->backing->mountPriv, mount->backing->pdrv, relPath, st);
    else if (mount->backing->fsOps->stat_path)
        result = mount->backing->fsOps->stat_path(mount->backing->mountPriv, mount->backing->pdrv, relPath, st);
    // Legacy stat callbacks use -1 for missing entries, not authorization.
    if (result == -1) result = -2;
    if (result == -2) {
        // Mounts can have virtual ancestors (the boot probe uses /mnt/probe
        // without a physical /mnt). Do not fabricate ordinary missing paths or
        // replace a backing error/file: only an absent ancestor of a live mount.
        uint32_t length = StrLen(path);
        for (const auto& candidate : g_mounts) {
            if (!candidate.used || StrLen(candidate.mountPoint) <= length) continue;
            if(g_rootMount && g_rootMount->rootIdentityKnown && FindMount(candidate.mountPoint,nullptr)!=&candidate)continue;
            bool match = true;
            for (uint32_t i = 0; i < length; ++i)
                if (path[i] != candidate.mountPoint[i]) { match = false; break; }
            if (match && candidate.mountPoint[length] == '/') {
                *st = {}; st->isDir = true; st->mode = 0040555; return 0;
            }
        }
    }
    return result;
}

static int VfsReadlinkRaw(const char* path, char* buf, uint64_t bufsiz)
{
    if (!path || !buf || bufsiz == 0) return -22;
    PathBuffer physicalRelative;if(!physicalRelative.allocate()){ return -12; }
    const char* relPath = nullptr;
    MountEntry* mount = FindMount(path, &relPath,physicalRelative);
    if (!mount || !mount->backing->fsOps) return -2;
    if(VfsSystemMountDenied(mount))return -13;
    // A filesystem root is a directory, including when reached through a
    // mountpoint like /data. Backend parent/name lookup cannot represent it.
    if (relPath[0]=='/' && !relPath[1]) return -22;
    if (!mount->backing->fsOps->readlink) {
        VnodeStat stat{};
        const int result=VfsLstatPathRaw(path,&stat);
        return result ? (result==-1?-2:result) : -22;
    }
    return mount->backing->fsOps->readlink(mount->backing->mountPriv, mount->backing->pdrv, relPath, buf, bufsiz);
}

static int VfsCheckAccessRaw(const char* path, const VnodeStat& st, uint8_t required, bool realIds = false)
{
    MountEntry* mount = FindMount(path, nullptr);
    if (!mount || !mount->backing->fsOps) return -2;
    auto policy = realIds ? mount->backing->fsOps->check_access_real : mount->backing->fsOps->check_access;
    if (policy) return policy(mount->backing->mountPriv, &st, required);
    // Never substitute effective-ID authorization for a real-ID inquiry.
    if (realIds && mount->backing->fsOps->check_access) return -95;
    return 0; // Backends without a policy retain their explicit legacy behavior.
}
struct VfsPathProvider {
    bool realIds;
    int Stat(const char* p, VnodeStat& st) {
        int error=VfsLstatPathRaw(p,&st);
        MountEntry* mount=FindMount(p,nullptr);
        // The walk cannot turn procfs FD objects into textual symlink targets.
        // Only its internal node is opaque; final stat/lstat keep backend data.
        if (!error && mount && mount->backing->fsOps->opaque_symlinks) st.isSymlink=false;
        return error;
    }
    int Search(const char* p, const VnodeStat& st) { return VfsCheckAccessRaw(p,st,1,realIds); }
    int Readlink(const char* p,char* buf,uint32_t size) { return VfsReadlinkRaw(p,buf,size); }
};
// Caller holds the namespace lock, shared for lookups and exclusive for changes.
static int VfsResolvePath(const char* path,char* out,uint32_t size,PathWalkOptions options={},bool realIds=false)
{
    VfsPathProvider provider{realIds};
    return WalkPath<VnodeStat>(path,out,size,provider,options);
}
static bool VfsTrailingSlash(const char* path) { uint32_t n=StrLen(path);return n>1 && path[n-1]=='/'; }

static int VfsAppendLeaf(char* path,uint32_t capacity,const char* leaf);

// Object traversal shares the namespace transaction used by legacy mutations.
#include "vfs_retained.inc"

static bool VfsLegacyMountAliasMatchesLocked(const char* path,uint32_t length,MountEntry* mount)
{
    if(!g_rootMount || length>=PathMax)return false;
    PathBuffer prefix;if(!prefix.allocate()){ return false; }for(uint32_t i=0;i<length;++i)prefix[i]=path[i];prefix[length]=0;
    VfsPath root{};if(VfsMountRootLocked(g_rootMount,&root))return false;
    VfsRetainedProvider provider{false,false};RetainedWalkResult<VfsPath> result{};
    const int error=WalkRetainedPath(root,root,prefix,&result,provider);
    const bool matches=!error && result.object.attachment==mount;
    VfsPathRelease(result.parent);VfsPathRelease(result.object);VfsPathRelease(root);
    return matches;
}

// ---- Public API ----

void VfsInit()
{
    if(g_canonicalDeviceAnchor.object || g_canonicalDrmDeviceAnchor.object || g_canonicalDrmSysAnchor.object)__builtin_trap(); // boot-only anchors
    KRwLockInit(&g_fileMutationLock);
    g_initialNamespace.~MountNamespace();::new(&g_initialNamespace)MountNamespace();
    g_initialNamespace.initial=true;
    if(!g_initialNamespace.life.ActivatePrepared())__builtin_trap();
    g_rootMount=nullptr;g_retiredMounts=nullptr;g_namespaceRetirements=nullptr;
    g_mountCleanupPending=false;g_namespaceRetirementLock={};
    g_backings=nullptr;
    g_mountPublication=0;
    g_mountViewLock={};g_mounts={};
    for (uint32_t i = 0; i < VFS_MAX_FS_DRIVERS; ++i) g_fsDrivers[i].used = false;
    SerialPuts("VFS: initialised\n");
}

bool VfsMount(const char* mountPoint, const char* fsName, uint8_t pdrv)
{ return VfsMountConfigured(mountPoint,fsName,pdrv,0); }
bool VfsMountConfigured(const char* mountPoint,const char* fsName,uint8_t pdrv,uint64_t attributes)
{ return VfsMountConfiguredWithPublication(mountPoint,fsName,pdrv,attributes,nullptr); }
// Some RAM-only host VFS fixtures do not link block drivers.
__attribute__((weak)) bool DeviceGenericStorageEnabled();
__attribute__((weak)) bool DeviceAdmitStorageMount(Device*, bool&);
__attribute__((weak)) Device* FatFsBoundDevice(uint8_t);
extern "C" __attribute__((weak)) Device* Ext2BoundDevice(uint8_t);
__attribute__((weak)) Device* NtfsBoundDevice(uint8_t);

static bool VfsApplyStoragePolicy(const char* fsName, uint8_t pdrv, uint64_t& attributes,
                                  bool* forcedReadOnly = nullptr)
{
    if (!DeviceGenericStorageEnabled || !DeviceGenericStorageEnabled())
        return true;
    if (StrEq(fsName, "tmpfs") || StrEq(fsName, "devpts") ||
        StrEq(fsName, "procfs") || StrEq(fsName, "mqueue"))
        return true;
    Device* device = nullptr;
    if (StrEq(fsName, "fatfs") && FatFsBoundDevice)
        device = FatFsBoundDevice(pdrv);
    if (StrEq(fsName, "ext2") && Ext2BoundDevice)
        device = Ext2BoundDevice(pdrv);
    if (StrEq(fsName, "ntfs") && NtfsBoundDevice)
        device = NtfsBoundDevice(pdrv);
    bool readOnly = false;
    if (!device || !DeviceAdmitStorageMount || !DeviceAdmitStorageMount(device, readOnly))
        return false;
    if (readOnly)
        attributes |= MountReadOnly;
    if (forcedReadOnly)
        *forcedReadOnly = readOnly;
    return true;
}

static bool VfsMountConfigureAs(const char* mountPoint,const char* fsName,uint8_t pdrv,
                                uint64_t attributes,uint64_t* publication,uint64_t ownerIncarnation)
{
    if(publication)*publication=0;
    const bool systemInternal=(attributes&MountSystemInternal)!=0;
    const bool volatileBacking=(attributes&MountVolatileBacking)!=0;
    attributes&=~(MountSystemInternal|MountVolatileBacking);
    if(attributes&~MountRestrictionMask)return false;
    FileMutationGuard mutation;
    if (!mountPoint || mountPoint[0]!='/' || !fsName ||
        StrLen(mountPoint)>=sizeof(MountEntry::mountPoint)) return false;
    if (!VfsApplyStoragePolicy(fsName, pdrv, attributes)) return false;
    const bool isRoot=StrEq(mountPoint,"/");
    // Root replacement and unresolved object attachments are deliberately not
    // supported. Production boot installs the root before any child mounts.
    if(isRoot && g_rootMount)return false;
    if(isRoot)for(const auto& mount:g_mounts)if(mount.used && mount.owner==&g_initialNamespace)return false;

    const VfsFsOps* ops = FindFsDriver(fsName);
    if (!ops)
    {
        SerialPrintf("VFS: unknown filesystem '%s'\n", fsName);
        return false;
    }

    if(g_mounts.count==~uint32_t{0})return false;
    auto* slot=static_cast<MountEntry*>(kmalloc(sizeof(MountEntry)));
    if(!slot)return false;
    *slot={};
    MountBacking* backing=nullptr;
    for(auto* candidate=g_backings;candidate;candidate=candidate->next)
        if(!candidate->independent && candidate->fsOps==ops && candidate->pdrv==pdrv) { backing=candidate;break; }
    if(backing) {
        // FAT's drive slots are global to its driver. Do not remount over a
        // failed retirement: its later unmount could unregister the new mount.
        if(!backing->references || backing->ownerIncarnation!=ownerIncarnation ||
           (systemInternal && !backing->systemInternal) ||
           (volatileBacking && !backing->volatileBacking)) { kfree(slot);return false; }
        backing->RetainLocked();
    } else {
        backing=static_cast<MountBacking*>(kmalloc(sizeof(MountBacking)));
        if(!backing) { kfree(slot);return false; }
        *backing={};backing->fsOps=ops;backing->pdrv=pdrv;backing->references=1;
        backing->ownerIncarnation=ownerIncarnation;
        backing->systemInternal=systemInternal;
        backing->volatileBacking=volatileBacking;
        void* privateData=nullptr;
        if(!ops->mount(pdrv,&privateData)) {
            SerialPrintf("VFS: mount failed for '%s' at '%s'\n",fsName,mountPoint);
            kfree(backing);kfree(slot);return false;
        }
        backing->mountPriv=privateData;backing->next=g_backings;g_backings=backing;
    }
    void* priv=backing->mountPriv;
    *slot={};slot->backing=backing;slot->owner=&g_initialNamespace;slot->referenceState=1;
    StrCopy(slot->mountPoint,mountPoint,sizeof(slot->mountPoint));
    StrCopy(slot->fsType,fsName,sizeof(slot->fsType));
    int error=0;
    if(ops->root_object) {
        VfsObject* object=nullptr;
        error=ops->root_object(priv,pdrv,&object);
        if(!error && (!object || !object->ops || !object->ops->stat))error=-5;
        VnodeStat stat{};
        if(!error)error=object->ops->stat(object,&stat);
        if(!error && !stat.isDir)error=-20;
        if(!error) { slot->rootIdentity=object->identity;slot->rootObjectOps=object->ops;slot->rootIdentityKnown=true;slot->rootDevice=stat.dev;StrCopy(slot->physicalRoot,"/",sizeof(slot->physicalRoot)); }
        VfsObjectRelease(object);
    }
    if(!error && !isRoot && g_rootMount && g_rootMount->rootIdentityKnown)
        error=VfsPrepareMountpointLocked(mountPoint,&slot->covered);
    if(error) {
        VfsPathRelease(slot->covered);*slot={};
        // Rollback is private: no path or vnode has observed this mount.
        VfsBackingDropLocked(backing,true);
        kfree(slot);return false;
    }
    slot->attributes=slot->lockedAttributes=attributes;
    slot->linked=isRoot || slot->covered.object;
    slot->publication=++g_mountPublication;
    slot->used=true;
    g_mounts.Publish(slot,isRoot);
    if(publication)*publication=slot->publication;

    DbgPrintf("VFS: mounted '%s' at '%s' (pdrv=%u)\n", fsName, mountPoint, pdrv);
    return true;
}

bool VfsMountConfiguredWithPublication(const char* mountPoint,const char* fsName,uint8_t pdrv,uint64_t attributes,uint64_t* publication)
{
    return VfsMountConfigureAs(mountPoint,fsName,pdrv,attributes,publication,0);
}

bool VfsMountConfiguredForOwner(const char* mountPoint,const char* fsName,uint8_t pdrv,
                                uint64_t attributes,uint64_t ownerIncarnation)
{
    return ownerIncarnation && VfsMountConfigureAs(mountPoint,fsName,pdrv,attributes,nullptr,ownerIncarnation);
}

#ifdef BROOK_HOST_TEST
static void (*g_vfsUnmountViewTest)(const MountEntry&,bool);
#endif
static bool UnmountPathLocked(const char* mountPoint, VfsPath& covered, uint64_t closingOwner = 0,
                              int closeError = 0, uint64_t publication = 0, uint8_t drive = 0)
{
    if(!mountPoint)return false;
    MountEntry* selected=nullptr;
    // Stacked attachments are removed top-first, identified by their edge
    // rather than mount-table slot ordering.
    for(auto& mount:g_mounts) {
        if(!VfsMountPublished(mount) || mount.owner!=&g_initialNamespace || !StrEq(mount.mountPoint,mountPoint))continue;
        bool coveredByChild=false;
        for(const auto& child:g_mounts)
            if(child.used && child.covered.attachment==&mount)coveredByChild=true;
        if(!coveredByChild)selected=&mount;
    }
    if(!selected || BootBackingPinned(selected->backing))return false;
    auto& mount=*selected;
    auto* backing=mount.backing;
    if(closingOwner && backing->ownerIncarnation!=closingOwner)return false;
    if(publication && (mount.publication!=publication || backing->pdrv!=drive ||
       backing->references!=1 || !StrEq(mount.fsType,"ext2") || !VfsReadOnly(&mount)))
        return false;
    const auto failed = [&](int error) {
        if(closingOwner)backing->ownerCloseError=closeError?closeError:error;
        return false;
    };
    if(__atomic_load_n(&mount.vnodeHolds,__ATOMIC_ACQUIRE) ||
       __atomic_load_n(&mount.pathHolds,__ATOMIC_ACQUIRE))return failed(-16);
    // Final releases clear their diagnostic counter before dropping the
    // combined lease. Only the combined count proves backing teardown safe.
    if(__atomic_load_n(&mount.referenceState,__ATOMIC_ACQUIRE)!=1)return failed(-16);
    if(mount.rootObject)return failed(-16); // arbitrary bind roots use namespace detach
    if(!backing->references)__builtin_trap();
    if(closingOwner && backing->references!=1)return failed(-16);
    // Finish the fallible backend operation while the attachment still
    // owns its backing. The short view readers only inspect metadata;
    // lookups and backend operations wait on the mutation transaction.
    if(backing->references==1) {
        if(const int error=VfsBackingUnmountLocked(backing))return failed(error);
    }
#ifdef BROOK_HOST_TEST
    if(g_vfsUnmountViewTest)g_vfsUnmountViewTest(mount,true);
#endif
    g_mounts.Remove(selected);
#ifdef BROOK_HOST_TEST
    if(g_vfsUnmountViewTest)g_vfsUnmountViewTest(mount,false);
#endif
    covered=mount.covered;
    if(!--backing->references)VfsBackingFreeLocked(backing);
    kfree(selected);
    return true;
}

static bool VfsUnmountInternal(const char* mountPoint, uint64_t closingOwner, int closeError)
{
    VfsPath covered{};
    {
        FileMutationGuard mutation;
        if (!UnmountPathLocked(mountPoint, covered, closingOwner, closeError)) return false;
    }
    // Namespace edge is unpublished before its parent/object holds are dropped.
    VfsPathRelease(covered);
    SerialPrintf("VFS: unmounted '%s'\n",mountPoint);
    return true;
}

bool VfsUnmount(const char* mountPoint)
{
    return VfsUnmountInternal(mountPoint, 0, 0);
}

bool VfsUnmountClosingOwner(const char* mountPoint, uint64_t ownerIncarnation, int closeError)
{
    return ownerIncarnation && VfsUnmountInternal(mountPoint, ownerIncarnation, closeError);
}

#if defined(BROOK_GENERIC_INSTALL)
GenericProfileRetire RetireCheckedProfileLocked(Device* data, uint8_t drive, uint64_t publication)
{
    VfsPath covered{};
    if (!data || !publication || Ext2BoundDevice(drive) != data ||
        !DeviceMayRetireCheckedGenericProfile(data, publication) ||
        !UnmountPathLocked("/nix", covered, 0, 0, publication, drive)) return GenericProfileRetire::Retained;
    const bool admitted = DeviceFinishCheckedGenericProfileRetirement({data, publication});
    VfsPathRelease(covered);
    return admitted ? GenericProfileRetire::Retired : GenericProfileRetire::AdmissionLost;
}

#if defined(BROOK_HOST_TEST)
GenericProfileRetire VfsRetireCheckedGenericProfile(Device* data, uint8_t drive, uint64_t publication)
{
    FileMutationGuard mutation;
    return RetireCheckedProfileLocked(data, drive, publication);
}
#endif
#endif

uint32_t VfsRootMountCount()
{
    MountViewGuard held;
    uint32_t count = 0;
    for(const auto& mount:g_mounts)
    {
        if (!VfsMountPublished(mount) || mount.owner!=&g_initialNamespace) continue;
        const char* mp = mount.mountPoint;
        if (mp[0] != '/' || mp[1] == '\0') continue;

        bool nested = false;
        for (uint32_t j = 1; mp[j]; ++j)
        {
            if (mp[j] == '/') { nested = true; break; }
        }
        if (!nested) ++count;
    }
    return count;
}

bool VfsRootMountNameAt(uint32_t index, char* out, uint32_t outSize)
{
    MountViewGuard held;
    if (!out || outSize == 0) return false;

    uint32_t seen = 0;
    for(const auto& mount:g_mounts)
    {
        if (!VfsMountPublished(mount) || mount.owner!=&g_initialNamespace) continue;
        const char* mp = mount.mountPoint;
        if (mp[0] != '/' || mp[1] == '\0') continue;

        bool nested = false;
        uint32_t nameLen = 0;
        for (uint32_t j = 1; mp[j]; ++j)
        {
            if (mp[j] == '/') { nested = true; break; }
            ++nameLen;
        }
        if (nested || nameLen == 0) continue;

        if (seen++ != index) continue;

        uint32_t copyLen = (nameLen < outSize - 1) ? nameLen : outSize - 1;
        for (uint32_t j = 0; j < copyLen; ++j)
            out[j] = mp[j + 1];
        out[copyLen] = '\0';
        return true;
    }
    return false;
}

uint32_t VfsMountNamespaceCount(MountNamespace* ns) { MountViewGuard held;uint32_t count=0;
    for(const auto& mount:g_mounts)if(VfsMountPublished(mount) && mount.owner==ns)++count;return count; }
uint32_t VfsMountMaxSlots() {return VfsMountNamespaceCount(&g_initialNamespace);}

VfsMountSnapshot VfsMountSnapshotAt(uint32_t idx)
{
    return VfsMountNamespaceSnapshotAt(&g_initialNamespace,idx);
}
VfsMountSnapshot VfsMountNamespaceSnapshotAt(MountNamespace* ns,uint32_t idx)
{
    VfsMountSnapshot snap = {};
    MountViewGuard held;MountEntry* entry=nullptr;
    for(auto& mount:g_mounts)if(VfsMountPublished(mount) && mount.owner==ns) { if(!idx--) { entry=&mount;break; } }
    if (!entry) return snap;
    const auto& m = *entry;
    snap.used = m.used;
    if (!m.used) return snap;
    snap.systemInternal = m.backing->systemInternal;
    snap.publication = m.publication;
    snap.drive = m.backing->pdrv;
    snap.readOnly = VfsReadOnly(&m);
    StrCopy(snap.mountPoint, m.mountPoint, sizeof(snap.mountPoint));
    StrCopy(snap.fsType, m.fsType, sizeof(snap.fsType));
    return snap;
}

bool VfsUserVolumeStillPublished(const VfsMountSnapshot& expected)
{
    if (!expected.used || expected.systemInternal || !expected.publication || expected.mountPoint[0] != '/') return false;
    FileMutationGuard lookup(false);
    const char* relative = nullptr;
    PathBuffer physical;if(!physical.allocate()){ return false; }
    auto* mount = FindMount(expected.mountPoint, &relative, physical);
    return mount && mount->publication == expected.publication && mount->backing &&
           !mount->backing->systemInternal && mount->backing->pdrv == expected.drive &&
           StrEq(mount->mountPoint, expected.mountPoint);
}

uint32_t VfsFsMaxSlots() { return VFS_MAX_FS_DRIVERS; }

VfsFsSnapshot VfsFsSnapshotAt(uint32_t idx)
{
    VfsFsSnapshot snap = {};
    if (idx >= VFS_MAX_FS_DRIVERS) return snap;
    snap.used = g_fsDrivers[idx].used;
    if (!snap.used) return snap;
    const char* src = g_fsDrivers[idx].name;
    uint32_t j = 0;
    for (; j < 15 && src && src[j]; ++j) snap.name[j] = src[j];
    snap.name[j] = '\0';
    return snap;
}

int VfsAccessPath(const char* path,uint8_t required,bool realIds,bool nofollow)
{
    if (required & ~7u) return -22;
    FileMutationGuard lookup(false);
    PathBuffer resolved;if(!resolved.allocate()){ return -12; }
    if (int error=VfsResolvePath(path,resolved,resolved.capacity(),{!nofollow},realIds)) return error;
    const char* relative=nullptr;PathBuffer physical;if(!physical.allocate()){ return -12; }
    if((required&2) && VfsReadOnly(FindMount(resolved,&relative,physical)))return -30;
    VnodeStat st{};
    if (int error=VfsLstatPathRaw(resolved,&st)) return error;
    return VfsCheckAccessRaw(resolved,st,required,realIds);
}

int VfsAccess(Vnode* vn,uint8_t required,bool realIds)
{
    if(VfsSystemVnodeDenied(vn))return -13;
    if (!vn) return -9;
    if (required & ~7u) return -22;
    FileMutationGuard lookup(false);
    if((required&2) && VfsMountReadOnly(vn)) {
        VnodeStat stat{};if(int error=VfsStat(vn,&stat))return error;
        // Connecting sends data to the listener, without modifying its inode.
        const uint16_t type=stat.mode&0170000;
        if(type!=0140000 && type!=0010000 && type!=0020000)return -30;
    }
    if (vn->ops && vn->ops->access) return vn->ops->access(vn,required,realIds);
    return required ? -95 : 0;
}

int VfsResolveDirectory(const char* path,char* resolved,uint32_t size)
{
    FileMutationGuard lookup(false);
    if (int error=VfsResolvePath(path,resolved,size)) return error;
    VnodeStat st{};
    if (int error=VfsLstatPathRaw(resolved,&st)) return error;
    if (!st.isDir) return -20;
    return VfsCheckAccessRaw(resolved,st,1);
}

int VfsOpenExecutable(const char* path, Vnode** vnode, char* resolved, uint32_t size)
{
    if (!vnode || !resolved || size<2) return -22;
    *vnode=nullptr;resolved[0]=0;
    if (!path || path[0]!='/') return -2;
    // Retained/object-only filesystems (notably tmpfs) intentionally have no
    // legacy pathname open callback. Use the same executable access checks as
    // execve; do not fall back to a legacy open after a retained denial.
    VfsPath root{};
    const int retainedRoot=VfsPathRoot(&root);
    if(!retainedRoot) {
        const int error=VfsOpenExecutableAt(root,root,path,vnode,resolved,size);
        VfsPathRelease(root);return error;
    }
    if(retainedRoot!=-95)return retainedRoot;
    FileMutationGuard lookup(false);
    if (int error=VfsResolvePath(path,resolved,size)) return error;
    PathBuffer physicalRelative;if(!physicalRelative.allocate()){ return -12; }
    const char* relative=nullptr;
    MountEntry* mount=FindMount(resolved,&relative,physicalRelative);
    if (!mount || !mount->backing->fsOps) return -2;
    if(VfsNoExec(mount))return -13;
    if(VfsMountAttributes(mount)&MountNoDev) {
        VnodeStat stat{};int result=VfsLstatPathRaw(resolved,&stat);
        if(result)return result;if(VfsNodevDenied(mount,stat,VFS_O_EXEC))return -13;
    }
    int error=0;
    Vnode* opened=mount->backing->fsOps->open_mode_checked ?
        mount->backing->fsOps->open_mode_checked(mount->backing->mountPriv,mount->backing->pdrv,relative,VFS_O_EXEC,0666,&error) :
        mount->backing->fsOps->open_mode ? mount->backing->fsOps->open_mode(mount->backing->mountPriv,mount->backing->pdrv,relative,VFS_O_EXEC,0666) :
        mount->backing->fsOps->open ? mount->backing->fsOps->open(mount->backing->mountPriv,mount->backing->pdrv,relative,VFS_O_EXEC) : nullptr;
    if (!opened) return error?error:-2;
    VfsAttachMount(opened,mount,VFS_O_EXEC);
    if (opened->type==VnodeType::Dir) { VfsClose(opened);return -13; }
    *vnode=opened;return 0;
}

Vnode* VfsOpen(const char* path, int flags)
{
    return VfsOpenMode(path, flags, 0666);
}

Vnode* VfsOpenMode(const char* path, int flags, uint16_t mode)
{
    return VfsOpenModeChecked(path, flags, mode, nullptr);
}

// Kernel-internal pathname opens (e.g. the /etc/resolv.conf writer) bypass the
// retained walk. While watches exist, recover the same identities so their
// modify/close events reach watchers like any descriptor open.
static void VfsInotifyLegacyOpenLocked(Vnode* vn,const char* resolved,int flags)
{
    if(!vn || !VfsInotifyActive() || !g_rootMount || !g_rootMount->rootIdentityKnown)return;
    VfsPath root{};if(VfsMountRootLocked(g_rootMount,&root))return;
    VfsRetainedProvider provider;
    RetainedWalkResult<VfsPath> result{};
    const int error=WalkRetainedPath(root,root,resolved,&result,provider,{true});
    VfsPathRelease(root);
    if(!error && result.object.object) {
        VfsInotifyRecordOpen(vn,result.object.attachment,result.object.object,
                             result.parent.attachment,result.parent.object,result.leaf);
        if(flags&VFS_O_TRUNC)VfsInotifyVnodeEvent(vn,InotifyModify);
        if(!(flags&VFS_O_METADATA))VfsInotifyVnodeEvent(vn,InotifyOpen);
    }
    VfsPathRelease(result.object);VfsPathRelease(result.parent);
}

Vnode* VfsOpenModeChecked(const char* path, int flags, uint16_t mode, int* error)
{
    if (error) *error = 0;
    if ((flags & VFS_O_STREAM) && flags != VFS_O_STREAM) { if(error)*error=-22;return nullptr; }
    if ((flags & VFS_O_METADATA) &&
        (flags & (VFS_O_WRITE | VFS_O_CREATE | VFS_O_TRUNC | VFS_O_READWRITE | VFS_O_APPEND))) {
        if (error) *error = -22;
        return nullptr;
    }
    FileMutationGuard mutation((flags & (VFS_O_TRUNC | VFS_O_CREATE)) != 0);
    if(flags & VFS_O_CREATE)if(int result=VfsReservedMutationLocked(path)) {
        if(error)*error=result;return nullptr;
    }
    if (!path || !path[0]) return nullptr;

    PathBuffer resolved;if(!resolved.allocate()){ if(error)*error=-12;return nullptr; }
    const bool exclusive=(flags & (VFS_O_CREATE | VFS_O_EXCL))==(VFS_O_CREATE | VFS_O_EXCL);
    PathWalkOptions options{!exclusive, bool(flags & VFS_O_CREATE), false, -21};
    if (int result=VfsResolvePath(path,resolved,resolved.capacity(),options)) {
        if (error) *error=result;
        return nullptr;
    }
    const char* lookup=resolved;
    if (exclusive) {
        VnodeStat st{};
        int result=VfsLstatPathRaw(lookup,&st);
        if (!result || result!=-2) {
            if (error) *error=result?result:-17;
            return nullptr;
        }
    }

    PathBuffer physicalRelative;if(!physicalRelative.allocate()){ if(error)*error=-12;return nullptr; }
    const char* relPath = nullptr;
    MountEntry* mount   = FindMount(lookup, &relPath,physicalRelative);
    if (!mount)
    {
        SerialPrintf("VFS: no mount for '%s'\n", lookup);
        return nullptr;
    }

    if (!mount->backing->fsOps) return nullptr;
    if(VfsSystemMountDenied(mount)) {if(error)*error=-13;return nullptr;}
    if(VfsReadOnly(mount)) {
        bool deny=flags&(VFS_O_WRITE|VFS_O_TRUNC);
        if(!deny && (flags&VFS_O_CREATE)) {
            VnodeStat existing{};int status=VfsLstatPathRaw(lookup,&existing);
            if(status==-2)deny=true;
            else if(status) {if(error)*error=status;return nullptr;}
            else flags&=~VFS_O_CREATE;
        }
        if(deny) {if(error)*error=-30;return nullptr;}
    }
    if((VfsMountAttributes(mount)&MountNoDev) && !(flags&VFS_O_METADATA)) {
        VnodeStat stat{};int result=VfsLstatPathRaw(lookup,&stat);
        if(result!=-2 || !(flags&VFS_O_CREATE)) {
            if(!result && VfsNodevDenied(mount,stat,flags))result=-13;
            if(result) {if(error)*error=result;return nullptr;}
        }
    }
    // O_TRUNC must use the same resize gate and alias invalidation as truncate.
    int openFlags = flags & ~(VFS_O_TRUNC | VFS_O_EXCL);
    if (flags & VFS_O_TRUNC) {
        if (!(openFlags & VFS_O_WRITE)) openFlags |= VFS_O_READWRITE;
        openFlags |= VFS_O_WRITE;
    }
    Vnode* vn = nullptr;
    if (mount->backing->fsOps->open_mode_checked)
        vn = mount->backing->fsOps->open_mode_checked(mount->backing->mountPriv, mount->backing->pdrv,
                                              relPath, openFlags, mode, error);
    else if (mount->backing->fsOps->open_mode)
        vn = mount->backing->fsOps->open_mode(mount->backing->mountPriv, mount->backing->pdrv, relPath, openFlags, mode);
    else if (mount->backing->fsOps->open)
        vn = mount->backing->fsOps->open(mount->backing->mountPriv, mount->backing->pdrv, relPath, openFlags);
    if (vn) VfsAttachMount(vn,mount,flags);
    if (vn && (flags & VFS_O_TRUNC)) {
        int result = VfsTruncateLocked(vn, 0);
        if (result) {
            if (error) *error = result;
            VfsClose(vn);
            return nullptr;
        }
    }
    if (vn && (vn->type==VnodeType::Dir || vn->type==VnodeType::File) && !vn->directoryPath) {
        const uint32_t length=StrLen(resolved);
        vn->directoryPath=static_cast<char*>(kmalloc(length+1));
        if(!vn->directoryPath) {
            if(vn->type==VnodeType::File)return vn; // diagnostic name only
            if(error)*error=-12;
            VfsClose(vn);return nullptr;
        }
        for(uint32_t i=0;i<=length;++i)vn->directoryPath[i]=resolved[i];
    }
    if(vn)VfsInotifyLegacyOpenLocked(vn,resolved,flags);
    return vn;
}

int VfsDirectoryPath(Vnode* vn,char* out,uint32_t capacity)
{
    if(!vn || vn->type!=VnodeType::Dir)return -20;
    if(!out || !capacity)return -22;
    FileMutationGuard lookup(false);
    auto* actual=static_cast<MountEntry*>(vn->mountOwner);
    if(actual && (actual->backing->fsOps->vnode_object ||
                  (vn->backendObject && vn->backendObject->ops==&g_virtualDirectoryOps))) {
        VfsPath retained{};int error=VfsPathFromVnodeLocked(vn,&retained);
        if(!error)error=VfsGlobalDirectoryLocked(retained,out,capacity);
        VfsPathRelease(retained);return error;
    }
    if(!vn->directoryPath)return -9;
    const char* path=vn->directoryPath;
    if(vn->ops && vn->ops->directory_path) {
        PathBuffer current; if(!current.allocate())return -12;
        // The opening name can now resolve through a different overmount.
        // The retained mount, not that name, owns this backend directory.
        auto* mount=static_cast<MountEntry*>(vn->mountOwner);
        if(!mount || !mount->used)return -9;
        int error=vn->ops->directory_path(vn,current,current.capacity());
        if(error)return error;
        const uint32_t prefix=StrLen(mount->mountPoint),relative=StrLen(current);
        const bool root=prefix==1 && mount->mountPoint[0]=='/';
        const bool relativeRoot=relative==1 && current[0]=='/';
        const uint32_t length=root?relative:prefix+(relativeRoot?0:relative);
        if(length>=capacity)return -36;
        if(root)StrCopy(out,current,capacity);
        else {
            for(uint32_t i=0;i<prefix;++i)out[i]=mount->mountPoint[i];
            if(!relativeRoot)for(uint32_t i=0;i<relative;++i)out[prefix+i]=current[i];
            out[length]=0;
        }
        return 0;
    }
    if(StrLen(path)>=capacity)return -36;
    StrCopy(out,path,capacity);return 0;
}

int VfsChmod(Vnode* vn, uint16_t mode)
{
    if(VfsSystemVnodeDenied(vn))return -13;
    FileMutationGuard mutation;
    if(VfsMountReadOnly(vn))return -30;
    if (!vn) return -9;
    if (!vn->ops || !vn->ops->chmod) return -95;
    const int result=vn->ops->chmod(vn, mode);
    if(!result)VfsInotifyVnodeEvent(vn,InotifyAttrib);
    return result;
}

int VfsChmodPath(const char* path, uint16_t mode)
{
    if (!path || !path[0]) return -2;
    FileMutationGuard mutation;
    PathBuffer resolved;if(!resolved.allocate()){ return -12; }
    if (int error=VfsResolvePath(path,resolved,resolved.capacity(),{true})) return error;
    const char* lookup=resolved;
    PathBuffer physicalRelative;if(!physicalRelative.allocate()){ return -12; }
    const char* relPath = nullptr;
    MountEntry* mount = FindMount(lookup, &relPath,physicalRelative);
    if (!mount) return -2;
    if(VfsReadOnly(mount))return -30;
    if (!mount->backing->fsOps || !mount->backing->fsOps->chmod) return -95;
    return mount->backing->fsOps->chmod(mount->backing->mountPriv, mount->backing->pdrv, relPath, mode);
}

int VfsChown(Vnode* vn, uint32_t uid, uint32_t gid)
{
    if(VfsSystemVnodeDenied(vn))return -13;
    FileMutationGuard mutation;
    if(VfsMountReadOnly(vn))return -30;
    if (!vn) return -9;
    if (!vn->ops || !vn->ops->chown) return -95;
    const int result=vn->ops->chown(vn, uid, gid);
    if(!result)VfsInotifyVnodeEvent(vn,InotifyAttrib);
    return result;
}

int VfsChownPath(const char* path, uint32_t uid, uint32_t gid, bool nofollow)
{
    if (!path || !path[0]) return -2;
    FileMutationGuard mutation;
    PathBuffer resolved;if(!resolved.allocate()){ return -12; }
    if (int error=VfsResolvePath(path,resolved,resolved.capacity(),{!nofollow})) return error;
    const char* lookup=resolved;
    PathBuffer physicalRelative;if(!physicalRelative.allocate()){ return -12; }
    const char* relPath = nullptr;
    MountEntry* mount = FindMount(lookup, &relPath,physicalRelative);
    if (!mount) return -2;
    if(VfsReadOnly(mount))return -30;
    if (!mount->backing->fsOps || !mount->backing->fsOps->chown) return -95;
    return mount->backing->fsOps->chown(mount->backing->mountPriv, mount->backing->pdrv, relPath, uid, gid, nofollow);
}

// Most backends copy with plain memory operations, often while they hold a
// filesystem lock. The program can unmap its buffer after the system call
// checked it, and that copy then faults in the kernel. So a program's address
// never reaches such a backend: the bytes go through kernel memory here.
// Files with a FileObject (ext2, tmpfs) already do the same in file_object.cpp.
#if !defined(BROOK_HOST_TEST) || defined(BROOK_HOST_VFS_USER_COPY_TEST)
#define BROOK_VFS_STAGES_USER_BUFFERS
#endif
#ifdef BROOK_VFS_STAGES_USER_BUFFERS
#ifdef BROOK_HOST_VFS_USER_COPY_TEST
bool VfsHostUserPointer(const void* pointer); // host addresses are all low
static bool IsUserPointer(const void* pointer) { return VfsHostUserPointer(pointer); }
#else
static bool IsUserPointer(const void* pointer)
{
    constexpr uint64_t UserAddressLimit = uint64_t{1} << 47;
    return reinterpret_cast<uint64_t>(pointer) < UserAddressLimit;
}
#endif

// Kernel memory for one backend call. Large transfers use 1 MiB, the largest
// single device request of the NTFS reader, so staging does not split them
// further. NTFS reads user buffers through a 1 MiB buffer of its own and reads
// kernel buffers directly, so a large read is still copied exactly once.
class UserTransferStage {
public:
    explicit UserTransferStage(uint64_t length)
    {
#ifndef BROOK_HOST_TEST
        actor_ = ProcessCurrent();
        if (actor_) SchedulerKernelRegionEnter(actor_); // a kill must not leak the stage
        if (length > HeapBytes) {
            const uint64_t wanted = length < LargeBytes ? length : LargeBytes;
            pages_ = (wanted + PageBytes - 1) / PageBytes;
            physical_ = PmmAllocPagesAccounted(pages_, MemTag::KernelData, KernelPid, PmmOwner::FsBuffers);
            if (physical_) {
                bytes_ = reinterpret_cast<uint8_t*>(PhysToVirt(physical_).raw());
                capacity_ = wanted;
                return;
            }
        }
#endif
        capacity_ = length < HeapBytes ? length : HeapBytes;
        bytes_ = static_cast<uint8_t*>(kmalloc(capacity_));
    }
    ~UserTransferStage()
    {
#ifndef BROOK_HOST_TEST
        if (physical_) for (uint64_t i = 0; i < pages_; ++i) PmmUnrefPage(physical_ + i * PageBytes);
        else kfree(bytes_);
        if (actor_) SchedulerKernelRegionLeave(actor_);
#else
        kfree(bytes_);
#endif
    }
    UserTransferStage(const UserTransferStage&) = delete;
    UserTransferStage& operator=(const UserTransferStage&) = delete;
    uint8_t* bytes() const { return bytes_; }
    uint64_t capacity() const { return capacity_; }
private:
    static constexpr uint64_t HeapBytes = 64 * 1024, LargeBytes = 1024 * 1024;
    uint8_t* bytes_ = nullptr;
    uint64_t capacity_ = 0;
#ifndef BROOK_HOST_TEST
    static constexpr uint64_t PageBytes = 4096;
    PhysicalAddress physical_{};
    uint64_t pages_ = 0;
    Process* actor_ = nullptr;
#endif
};

static int ReadBackendToUser(Vnode* vn, void* buffer, uint64_t length, uint64_t* offset)
{
    UserTransferStage stage(length);
    if (!stage.bytes()) return -12;
    uint64_t done = 0;
    int result = 0;
    while (done < length) {
        const uint64_t count = length - done < stage.capacity() ? length - done : stage.capacity();
        uint64_t position = *offset;
        result = vn->ops->read(vn, stage.bytes(), count, &position);
        if (result <= 0) break;
        const uint64_t produced = static_cast<uint64_t>(result);
        const uint64_t copied = CopyToUserBytes(reinterpret_cast<uint64_t>(buffer) + done, stage.bytes(), produced);
        done += copied;
        if (copied < produced) { *offset += copied; result = -14; break; }
        *offset = position;
        if (produced < count) break; // end of file, or nothing more ready
    }
    return done ? static_cast<int>(done) : result;
}

static int WriteBackendFromUser(Vnode* vn, const void* buffer, uint64_t length, uint64_t* offset)
{
    UserTransferStage stage(length);
    if (!stage.bytes()) return -12;
    uint64_t done = 0;
    int result = 0;
    while (done < length) {
        const uint64_t count = length - done < stage.capacity() ? length - done : stage.capacity();
        // Whole chunks only: a procfs setting cut short by a fault would be a
        // different, valid value.
        if (!CopyFromUser(stage.bytes(), reinterpret_cast<uint64_t>(buffer) + done, count)) { result = -14; break; }
        result = vn->ops->write(vn, stage.bytes(), count, offset);
        if (result <= 0) break;
        done += static_cast<uint64_t>(result);
        if (static_cast<uint64_t>(result) < count) break;
    }
    return done ? static_cast<int>(done) : result;
}
#endif

static int ReadBackend(Vnode* vn, void* buffer, uint64_t length, uint64_t* offset)
{
#ifdef BROOK_VFS_STAGES_USER_BUFFERS
    if (length && IsUserPointer(buffer)) return ReadBackendToUser(vn, buffer, length, offset);
#endif
    return vn->ops->read(vn, buffer, length, offset);
}

static int WriteBackend(Vnode* vn, const void* buffer, uint64_t length, uint64_t* offset)
{
#ifdef BROOK_VFS_STAGES_USER_BUFFERS
    if (length && IsUserPointer(buffer)) return WriteBackendFromUser(vn, buffer, length, offset);
#endif
    return vn->ops->write(vn, buffer, length, offset);
}

static int VfsReadWithSource(Vnode* vn,void* buf,uint64_t len,uint64_t* offset,bool executable)
{
    if (!vn) return -1;
    // Detect use-after-free: kfree fills with 0xDF
    uintptr_t opsVal = reinterpret_cast<uintptr_t>(vn->ops);
    if (opsVal == 0xdfdfdfdfdfdfdfdfULL) {
        SerialPrintf("BUG: VfsRead on freed vnode %p (ops=POISON refCount=%u)\n",
                     vn, vn->refCount);
        return -1;
    }
    if(VfsSystemVnodeDenied(vn))return -13;
    if (!vn->ops->read) return -1;
    if(vn->ops->file_object) {
        auto* object=vn->ops->file_object(vn);
        if(executable)return FileObjectReadTagged(object,vn,buf,len,offset,UsbReadSource::Exec);
        return FileObjectRead(object,vn,buf,len,offset);
    }
    return ReadBackend(vn, buf, len, offset);
}

int VfsRead(Vnode* vn,void* buf,uint64_t len,uint64_t* offset) {
    return VfsReadWithSource(vn,buf,len,offset,false);
}
int VfsReadExec(Vnode* vn,void* buf,uint64_t len,uint64_t* offset) {
    return VfsReadWithSource(vn,buf,len,offset,true);
}
uint32_t VfsExecReadBurst(Vnode* vn) {
    if(vn && vn->ops->file_object) {
        auto* object=vn->ops->file_object(vn);
        if(object && object->readBurst>65536 && object->readBurst<=1024*1024)
            return object->readBurst;
    }
    return 65536;
}

static bool g_logicalWriteAccounting;

void VfsConfigureLogicalWriteAccounting(bool enabled)
{
    __atomic_store_n(&g_logicalWriteAccounting, enabled, __ATOMIC_RELAXED);
}

bool VfsLogicalWriteAccountingEnabled()
{
    return __atomic_load_n(&g_logicalWriteAccounting, __ATOMIC_RELAXED);
}

static void AccountLogicalWrite(Process* writer, const Vnode* vn, int result)
{
    if (!writer || result <= 0 || !VfsLogicalWriteAccountingEnabled() || writer->isKernelThread ||
        vn->type != VnodeType::File || !vn->mountDataHold || vn->streamPipe || !vn->mountOwner)
        return;

    // The open vnode pins its backing. Bind mounts and namespace clones
    // preserve fsType, so aliases and renames do not change the classification.
    const auto* mount = static_cast<const MountEntry*>(vn->mountOwner);
    const bool ext2 = StrEq(mount->fsType, "ext2");
    if (!ext2 && !StrEq(mount->fsType, "fatfs") && !StrEq(mount->fsType, "tmpfs")) return;

    // The running thread holds its leader through the scheduler's unreaped
    // thread count, even after the leader exits. Reject an invalid group link.
    Process* leader = writer->isThread ? writer->threadLeader : writer;
    const uint64_t incarnation = writer->isThread ? writer->leaderIncarnation : writer->incarnation;
    if (!incarnation || !leader || leader->pid != writer->tgid ||
        leader->incarnation != incarnation) return;
    auto* bytes = ext2 ? &leader->ext2LogicalWriteBytes : &leader->otherLogicalWriteBytes;
    __atomic_fetch_add(bytes, static_cast<uint64_t>(result), __ATOMIC_RELAXED);
}

int VfsWriteFromProcess(Process* writer, Vnode* vn, const void* buf, uint64_t len, uint64_t* offset)
{
    if(VfsSystemVnodeDenied(vn))return -13;
    if(VfsMountReadOnly(vn))return -30;
    if (!vn || !vn->ops->write) return -1;
    const int result=vn->ops->file_object ? FileObjectWrite(vn->ops->file_object(vn),vn,buf,len,offset) :
                                            WriteBackend(vn, buf, len, offset);
    AccountLogicalWrite(writer, vn, result);
    if(result>0)VfsInotifyVnodeEvent(vn,InotifyModify);
    return result;
}

int VfsWrite(Vnode* vn, const void* buf, uint64_t len, uint64_t* offset)
{
    return VfsWriteFromProcess(nullptr, vn, buf, len, offset);
}

int VfsAppendFromProcess(Process* writer, Vnode* vn, const void* buf, uint64_t len, uint64_t* offset)
{
    if(VfsSystemVnodeDenied(vn))return -13;
    if(VfsMountReadOnly(vn))return -30;
    if (!vn || vn->type != VnodeType::File || !vn->ops->write) return -22;
    int result=-95; // A stat followed by write would race other opens/truncation.
    if (vn->ops->file_object)
        result=FileObjectAppend(vn->ops->file_object(vn), vn, buf, len, offset);
    else if (vn->ops->append) result=vn->ops->append(vn, buf, len, offset);
    AccountLogicalWrite(writer, vn, result);
    if(result>0)VfsInotifyVnodeEvent(vn,InotifyModify);
    return result;
}

int VfsAppend(Vnode* vn, const void* buf, uint64_t len, uint64_t* offset)
{
    return VfsAppendFromProcess(nullptr, vn, buf, len, offset);
}

// Mapping descriptors retain their vnode. Dynamic bindings aggregate separate
// opens by stable identity without a fixed number of simultaneous mappings.
static MappingPinRegistry g_mappingPins;

int VfsFileMapPin(Vnode* vn)
{
    if(VfsSystemVnodeDenied(vn))return -13;
    const auto* mount=vn?static_cast<MountEntry*>(vn->mountOwner):nullptr;
    // Shared address spaces and inherited mappings outlive a credential
    // change. System storage uses checked descriptor I/O instead.
    if(mount && __atomic_load_n(&mount->backing->systemInternal,__ATOMIC_ACQUIRE))return -95;
    if(vn && vn->ops && vn->ops->deny_mapping)return -95;
    if (g_mappingPins.RetainIfPinned(vn)) return 0;
    FileMutationGuard mutation;
    VnodeStat st;
    int result = VfsStat(vn, &st);
    if (result) return result;
    return g_mappingPins.Pin(vn,st.dev,st.ino);
}

// Existing descriptor pin required; no allocation, filesystem I/O or mutex.
void VfsFileMapClone(Vnode* vn)
{
    if (!g_mappingPins.RetainIfPinned(vn)) KernelPanic("VFS: cloning absent mapping pin");
}

void VfsFileMapUnpin(Vnode* vn)
{
    g_mappingPins.Unpin(vn);
}

static int VfsTruncateLocked(Vnode* vn, uint64_t size)
{
    if(VfsSystemVnodeDenied(vn))return -13;
    if(VfsMountReadOnly(vn))return -30;
    if (!vn) return -9;
    if (size > 0x7fffffffffffffffULL) return -22;
    if (vn->type == VnodeType::Dir) return -21;
    if (!vn->ops || !vn->ops->truncate) return -95;
    VnodeStat st;
    int result = VfsStat(vn, &st);
    if (result) return result;
    // FileMutationGuard excludes first-pin publication through backend resize.
    // The allocation-free fast path can only retain an already pinned binding,
    // which would make this identity busy. No resize placeholder is necessary.
    if (g_mappingPins.Busy(st.dev,st.ino)) {
        auto* object=vn->ops->file_object ? vn->ops->file_object(vn) : nullptr;
        return object ? FileObjectGrowMapped(object,vn,size) : -16;
    }
    result = vn->ops->file_object ?
        FileObjectTruncateUnmapped(vn->ops->file_object(vn),vn,size) : vn->ops->truncate(vn,size);
    return result;
}

int VfsTruncate(Vnode* vn, uint64_t size)
{
    FileMutationGuard mutation;
    const int result=VfsTruncateLocked(vn, size);
    if(!result)VfsInotifyVnodeEvent(vn,InotifyModify);
    return result;
}

int VfsFallocate(Vnode* vn, uint32_t mode, uint64_t offset, uint64_t length)
{
    if(VfsSystemVnodeDenied(vn))return -13;
    if(VfsMountReadOnly(vn))return -30;
    if (!vn) return -9;
    if (vn->type == VnodeType::Dir) return -21;
    if (vn->type != VnodeType::File) return -19;
    if (!vn->ops || !vn->ops->fallocate || !vn->ops->truncate) return -95;
    if (mode & ~1u) return -95;
    if (!length || offset > 0x7fffffffffffffffULL - length) return -22;
    FileMutationGuard mutation;
    VnodeStat st;
    int result = VfsStat(vn, &st);
    if (result) return result;
    const uint64_t end = offset + length;
    // Grow first through the normal resize path (page cache and mappings
    // stay coherent), then allocate inside the new size.
    const bool grow = !(mode & 1u) && end > st.size;
    if (grow && (result = VfsTruncateLocked(vn, end))) return result;
    uint64_t reached = offset;
    result = vn->ops->fallocate(vn, offset, length, &reached);
    if (result && grow) {
        // Keep the allocated prefix and drop the unallocated tail, as ext4
        // leaves i_size at the end of the extents it managed to allocate.
        const uint64_t keep = reached > st.size ? reached : st.size;
        if (keep < end) VfsTruncateLocked(vn, keep);
    }
    if(!result)VfsInotifyVnodeEvent(vn,InotifyModify);
    return result;
}

static bool VfsMappedMutationBusy(const VnodeStat& stat)
{
    // Match the established mutation policy: Ext2 open-inode holders preserve
    // orphaned/moved backing; FAT must protect the physical directory entry.
    if(((stat.dev>>8)&0xfff)!=253)return false;
    return g_mappingPins.Busy(stat.dev,stat.ino,stat.isDir);
}
static bool VfsMappedPathBusy(const char* path)
{
    VnodeStat stat{};return !VfsLstatPathRaw(path,&stat) && VfsMappedMutationBusy(stat);
}


static const VfsVirtualDirectory* VfsDirectVirtualChildLocked(const MountEntry& mount,const VfsPath& parent)
{
    if(!VfsMountPublished(mount))return nullptr;
    VfsPath current=mount.covered;
    for(uint32_t depth=0;VfsVirtualLink(current) && depth<256;++depth) {
        auto* directory=static_cast<VfsVirtualDirectory*>(current.object->priv);
        if(VfsPathSame(directory->parent,parent))return directory;
        current=directory->parent;
    }
    return nullptr;
}
static uint32_t VfsSyntheticChildrenLocked(const VfsPath& parent,uint32_t index,char* selected)
{
    uint32_t count=0;
    for(const auto& mount:g_mounts) {
        auto* child=VfsDirectVirtualChildLocked(mount,parent);if(!child)continue;
        bool duplicate=false;
        for(const auto& prior:g_mounts) {
            if(&prior==&mount)break;
            auto* previous=VfsDirectVirtualChildLocked(prior,parent);
            if(previous && StrEq(previous->name,child->name)) {duplicate=true;break;}
        }
        if(duplicate)continue;
        if(selected && count==index)StrCopy(selected,child->name,256);
        ++count;
    }
    return count;
}
int VfsReaddir(Vnode* vn, DirEntry* out, uint32_t* cookie)
{
    if(VfsSystemVnodeDenied(vn))return -13;
    if(!vn || !out || !cookie || !vn->ops)return -22;
    if(vn->type!=VnodeType::Dir)return -20;
    FileMutationGuard lookup(false);
    VfsPath path{};int error=VfsPathFromVnodeLocked(vn,&path);
    if(error)return error==-95 && vn->ops->readdir?vn->ops->readdir(vn,out,cookie):error;
    const bool virtualDirectory=VfsVirtual(path);
    char name[256]{};const uint32_t synthetic=VfsSyntheticChildrenLocked(path,*cookie,name);
    VfsPathRelease(path);
    if(*cookie<synthetic) {
        *out={};StrCopy(out->name,name,sizeof(out->name));out->isDir=true;++*cookie;return 1;
    }
    if(virtualDirectory)return 0;
    if(!vn->ops->readdir)return -95;
    uint32_t backendCookie=*cookie-synthetic;
    int result=vn->ops->readdir(vn,out,&backendCookie);
    if(result>0) {
        if(backendCookie>~uint32_t{0}-synthetic)return -75;
        *cookie=backendCookie+synthetic;
    }
    return result;
}

int VfsStat(Vnode* vn, VnodeStat* st)
{
    if(VfsSystemVnodeDenied(vn))return -13;
    if (!vn || !vn->ops->stat || !st) return -1;
    *st = {};
    int ret = vn->ops->stat(vn, st);
    if (ret == 0 && !st->ino)
        st->ino = vn->cacheId;
    return ret;
}

int VfsSpaceInfo(Vnode* vn, VfsSpace* out)
{
    if(VfsSystemVnodeDenied(vn))return -13;
    if (!vn || !out) return -22;
    *out = {};
    if (!vn->ops || !vn->ops->space) return -38; // ENOSYS, never fabricated capacity.
    int error=vn->ops->space(vn,out);
    if(!error && vn->mountOwner)out->flags|=VfsMountAttributes(static_cast<MountEntry*>(vn->mountOwner))&MountRestrictionMask;
    return error;
}

int VfsStatPath(const char* path, VnodeStat* st)
{
    if (!st) return -22;
    *st={};FileMutationGuard lookup(false);
    PathBuffer resolved;if(!resolved.allocate()){ return -12; }
    if (int error=VfsResolvePath(path,resolved,resolved.capacity())) return error;
    return VfsLstatPathRaw(resolved,st);
}

int VfsLstatPath(const char* path, VnodeStat* st)
{
    if (!st) return -22;
    *st={};FileMutationGuard lookup(false);
    PathBuffer resolved;if(!resolved.allocate()){ return -12; }
    if (int error=VfsResolvePath(path,resolved,resolved.capacity(),{false})) return error;
    return VfsLstatPathRaw(resolved,st);
}

int VfsSetTimes(Vnode* vn, const VnodeTime* times)
{
    if(VfsSystemVnodeDenied(vn))return -13;
    FileMutationGuard mutation;
    if(VfsMountReadOnly(vn))return -30;
    if (!vn || !vn->ops || !times) return -22;
    if (!vn->ops->set_times) return -95; // EOPNOTSUPP
    const int result=vn->ops->set_times(vn, times);
    if(!result)VfsInotifyVnodeEvent(vn,InotifyAttrib);
    return result;
}

int VfsSetTimesPath(const char* path, const VnodeTime* times, bool nofollow)
{
    if (!path || !path[0] || !times) return -22;
    FileMutationGuard mutation;
    PathBuffer resolved;if(!resolved.allocate()){ return -12; }
    if (int error=VfsResolvePath(path,resolved,resolved.capacity(),{!nofollow})) return error;
    const char* lookup=resolved;
    PathBuffer physicalRelative;if(!physicalRelative.allocate()){ return -12; }
    const char* relPath = nullptr;
    MountEntry* mount = FindMount(lookup, &relPath,physicalRelative);
    if (!mount || !mount->backing->fsOps) return -2;
    if(VfsReadOnly(mount))return -30;
    if (!mount->backing->fsOps->set_times) return -95;
    return mount->backing->fsOps->set_times(mount->backing->mountPriv, mount->backing->pdrv, relPath, times, nofollow);
}

// Sync failure report (stage 0 = file writeback, 1 = a backing's sync
// callback, 2 = unmount of a retired backing). The kernel's strong
// definition (shutdown.cpp) writes it to the log ring; standalone tests
// that link vfs.cpp alone keep this no-op.
__attribute__((weak)) void VfsSyncFailureLog(int, uint8_t, const void*, int, bool) {}

static bool GlobalSyncVnode(const Vnode* vn, const void* shutdown)
{
    const auto* mount=static_cast<const MountEntry*>(vn->mountOwner);
    return !mount || ((!shutdown || !mount->backing->volatileBacking) &&
                      !VfsBackingOwnerDenied(mount->backing));
}

static int ReportBackingSync(const MountBacking* backing, bool ignoreError, int error)
{
    if (!error) return 0;
    VfsSyncFailureLog(1, backing->pdrv, reinterpret_cast<const void*>(backing->fsOps->sync), error, ignoreError);
    return error < 0 ? error : -5;
}

static int SyncBacking(const MountBacking* backing, bool ignoreError)
{
    if (!backing->fsOps->sync) return 0;
    return ReportBackingSync(backing, ignoreError, backing->fsOps->sync(backing->mountPriv));
}

int VfsSyncFs(Vnode* vn)
{
    if (!vn) return -9; // EBADF
    if (VfsSystemVnodeDenied(vn)) return -13;
    const auto* mount = static_cast<const MountEntry*>(vn->mountOwner);
    if (!mount) return 0;

    // The held vnode pins this backing even after a lazy unmount. Include all
    // writable mappings of the same backing, including those through aliases.
    const auto* backing = mount->backing;
    const int writeback = FileObjectWritebackAll([](const Vnode* file, const void* selected) {
        const auto* attachment = static_cast<const MountEntry*>(file->mountOwner);
        return attachment && attachment->backing == selected;
    }, backing);
    if (writeback) VfsSyncFailureLog(0, backing->pdrv, nullptr, writeback, false);
    FileMutationGuard mutation;
    const int flush = SyncBacking(backing, false);
    return writeback ? writeback : flush;
}

static int SyncAll(bool shutdown)
{
    // Try every mount even after a failure, but never acknowledge a failed
    // filesystem/device flush as successful to sync(2) or the VM bridge.
    int result = FileObjectWritebackAll(GlobalSyncVnode, shutdown ? &shutdown : nullptr);
    // Failures go to the kernel log ring too, so a failed shutdown sync is
    // diagnosable over the bridge (the serial tail is not persisted then).
    if (result) VfsSyncFailureLog(0, 0, nullptr, result, false);
    FileMutationGuard mutation;
    VfsCollectRetiredMountsLocked();
    for(auto* backing=g_backings;backing;) {
        auto* next=backing->next;
        const bool ignoreError=shutdown && backing->volatileBacking;
        // An attached private mount can write only as the exact owner.
        // In particular, the generic worker can be here for an unrelated
        // filesystem while the boot updater has dirty FAT staging data.
        // Still surface failed owner teardown and do not skip retired backings.
        int flush;
        if(backing->references && backing->ownerCloseError)
            flush=ReportBackingSync(backing,ignoreError,backing->ownerCloseError);
        else if(backing->references && VfsBackingOwnerDenied(backing))
            flush=shutdown?ReportBackingSync(backing,ignoreError,-16):0;
        else
            flush=SyncBacking(backing,ignoreError);
        if (!result && flush && !ignoreError) result = flush;
        if(!backing->references) {
            int error=VfsBackingUnmountLocked(backing);
            if(error)VfsSyncFailureLog(2,backing->pdrv,nullptr,error,ignoreError);
            if(!error)VfsBackingFreeLocked(backing);
            else if(!result && !ignoreError)result=error;
        }
        backing=next;
    }
#if defined(BROOK_GENERIC_INSTALL)
    if (shutdown)
        g_checkedBackingDrained = g_checkedGenericWritableBacking && !result && DeviceFinalSyncOwner();
#endif
    return result;
}

int VfsSync(Vnode* vn) { return vn ? VfsFsync(vn) : SyncAll(false); }
int VfsSyncForShutdown() { return SyncAll(true); }

int VfsWriteDurability(Vnode* vn, uint32_t statusFlags)
{
    if (!vn || !vn->ops || !(statusFlags & (0x1000u | 0x400u))) return 0;
    if (!(statusFlags & 0x1000u))
        return vn->ops->write_sync ? vn->ops->write_sync(vn, VfsWriteSyncMode::Append) : 0;
    if (!vn->ops->write_sync) return VfsFsync(vn);
    // As VfsFsync: shared-mapping pages first, then the backend's sync.
    int result = 0;
    if (vn->ops->file_object) {
        if (auto* object = vn->ops->file_object(vn)) result = FileObjectWriteback(object, vn, 0, ~uint64_t{0});
    }
    const int synced = vn->ops->write_sync(vn, VfsWriteSyncMode::Sync);
    return result ? result : synced;
}

int VfsFsync(Vnode* vn)
{
    // Per-file durability: persist this file's data + on-disk directory
    // entry (size/clusters).  Used by long-lived writers (e.g. the profiler)
    // that must survive an abrupt poweroff before an explicit close.
    if (!vn || !vn->ops || !vn->ops->fsync) return -95;
    int result=0;
    if(vn->ops->file_object) {
        if(auto* object=vn->ops->file_object(vn))result=FileObjectWriteback(object,vn,0,~uint64_t{0});
    }
    const int flush=vn->ops->fsync(vn);
    return result?result:flush;
}

int VfsUnlink(const char* path) { return VfsRemovePath(path,false); }

int VfsRemovePath(const char* path, bool directory)
{
    FileMutationGuard mutation;
    if(int error=VfsReservedMutationLocked(path,directory))return error;
    PathBuffer resolved;if(!resolved.allocate()){ return -12; }
    if (int error=VfsResolvePath(path,resolved,resolved.capacity(),{false,false,true})) return error;
    if (VfsTrailingSlash(resolved)) {
        VnodeStat st{};
        if (int error=VfsLstatPathRaw(resolved,&st)) return error;
        if (!st.isDir || st.isSymlink) return -20;
    }
    if (VfsMappedPathBusy(resolved)) return -16;
    PathBuffer physicalRelative;if(!physicalRelative.allocate()){ return -12; }
    const char* relative=nullptr;MountEntry* mount=FindMount(resolved,&relative,physicalRelative);
    if (!mount || !mount->backing->fsOps) return -2;
    if(VfsReadOnly(mount))return -30;
    VnodeStat st{};
    if (int error=VfsLstatPathRaw(resolved,&st)) return error;
    if (st.isDir!=directory) return directory?-20:-21;
    int error=mount->backing->fsOps->remove_path?mount->backing->fsOps->remove_path(mount->backing->mountPriv,mount->backing->pdrv,relative,directory):
        mount->backing->fsOps->unlink?mount->backing->fsOps->unlink(mount->backing->mountPriv,mount->backing->pdrv,relative):-95;
    if(!error && !st.isDir)VfsMarkFileRootsUnlinkedLocked(mount->backing,st.ino,relative);
    return error;
}

int VfsMkdir(const char* path,uint16_t mode)
{
    FileMutationGuard mutation;
    if(int error=VfsReservedMutationLocked(path))return error;
    PathBuffer resolved;if(!resolved.allocate()){ return -12; }
    if (int error=VfsResolvePath(path,resolved,resolved.capacity(),{false,true,true})) return error;
    PathBuffer physicalRelative;if(!physicalRelative.allocate()){ return -12; }
    const char* relative=nullptr;MountEntry* mount=FindMount(resolved,&relative,physicalRelative);
    if (!mount || !mount->backing->fsOps) return -2;
    if(VfsReadOnly(mount))return -30;
    return mount->backing->fsOps->mkdir ? mount->backing->fsOps->mkdir(mount->backing->mountPriv,mount->backing->pdrv,relative,mode) : -95;
}

Vnode* VfsCreateSocket(const char* path, uint16_t mode, int* error)
{
    FileMutationGuard mutation;
    int localError = 0;
    if (!error) error = &localError;
    *error = 0;
    if((*error=VfsReservedMutationLocked(path)))return nullptr;
    PathBuffer resolved;if(!resolved.allocate()){ if(error)*error=-12;return nullptr; }
    if ((*error = VfsResolvePath(path, resolved, resolved.capacity(), {false, true, true})))
        return nullptr;
    VnodeStat existing{};
    int result = VfsLstatPathRaw(resolved, &existing);
    if (result != -2) { *error = result ? result : -98; return nullptr; }
    PathBuffer physicalRelative;if(!physicalRelative.allocate()){ if(error)*error=-12;return nullptr; }
    const char* relative = nullptr;
    MountEntry* mount = FindMount(resolved, &relative,physicalRelative);
    if (!mount || !mount->backing->fsOps) { *error = -2; return nullptr; }
    if(VfsReadOnly(mount)) { *error=-30;return nullptr; }
    if (!mount->backing->fsOps->create_socket) { *error = -95; return nullptr; }
    Vnode* node = mount->backing->fsOps->create_socket(mount->backing->mountPriv, mount->backing->pdrv,
                                             relative, mode, error);
    if (node) VfsAttachMount(node,mount,0);
    if (*error == -17) *error = -98;
    if (!node && !*error) *error = -5;
    return node;
}

int VfsRename(const char* oldPath,const char* newPath)
{
    FileMutationGuard mutation;
    if(int error=VfsReservedMutationLocked(oldPath))return error;
    if(int error=VfsReservedMutationLocked(newPath))return error;
    PathBuffer oldResolved,newResolved;if(!oldResolved.allocate() || !newResolved.allocate()){ return -12; }
    if (int error=VfsResolvePath(oldPath,oldResolved,oldResolved.capacity(),{false,false,true})) return error;
    if (int error=VfsResolvePath(newPath,newResolved,newResolved.capacity(),{false,true,true})) return error;
    if(!StrEq(oldResolved,newResolved))if(int error=VfsReservedMutationLocked(newResolved,true))return error;
    if (VfsTrailingSlash(oldResolved) || VfsTrailingSlash(newResolved)) {
        VnodeStat st{};
        if (int error=VfsLstatPathRaw(oldResolved,&st)) return error;
        if (!st.isDir || st.isSymlink) return -20;
        int error=VfsLstatPathRaw(newResolved,&st);
        if (error && error!=-2) return error;
        if (!error && (!st.isDir || st.isSymlink)) return -20;
    }
    if (VfsMappedPathBusy(oldResolved) || VfsMappedPathBusy(newResolved)) return -16;
    PathBuffer oldPhysical,newPhysical;if(!oldPhysical.allocate() || !newPhysical.allocate()){ return -12; }
    const char* oldRelative=nullptr;const char* newRelative=nullptr;
    MountEntry* oldMount=FindMount(oldResolved,&oldRelative,oldPhysical);MountEntry* newMount=FindMount(newResolved,&newRelative,newPhysical);
    if (!oldMount || !newMount || !oldMount->backing->fsOps) return -2;
    if (oldMount!=newMount) return -18;
    if(VfsReadOnly(oldMount) || VfsReadOnly(newMount))return -30;
    VfsRenameLabels labels;
    VnodeStat sourceStat{},targetStat{};
    if(int error=VfsLstatPathRaw(oldResolved,&sourceStat))return error;
    const int targetError=VfsLstatPathRaw(newResolved,&targetStat);
    if(targetError && targetError!=-2)return targetError;
    const bool same=!targetError && sourceStat.ino==targetStat.ino;
    if(!StrEq(oldResolved,newResolved) && (sourceStat.isDir || (sourceStat.mode&0170000)==0100000 || (sourceStat.mode&0170000)==0140000))
        if(int labelError=VfsPrepareBackingRenameLabelsLocked(oldMount->backing,oldRelative,newRelative,labels,sourceStat.isDir?0:sourceStat.ino))return labelError;
    const int error=oldMount->backing->fsOps->rename ? oldMount->backing->fsOps->rename(oldMount->backing->mountPriv,oldMount->backing->pdrv,oldRelative,newRelative) : -95;
    if(!error) {
        labels.Apply();
        if(!same && !targetError && !targetStat.isDir)
            VfsMarkFileRootsUnlinkedLocked(newMount->backing,targetStat.ino,newRelative);
    }
    return error;
}

int VfsSymlink(const char* target,const char* linkPath)
{
    if (!target || !target[0]) return -22;
    FileMutationGuard mutation;
    if(int error=VfsReservedMutationLocked(linkPath))return error;
    PathBuffer resolved;if(!resolved.allocate()){ return -12; }
    if (int error=VfsResolvePath(linkPath,resolved,resolved.capacity(),{false,true,true})) return error;
    if (VfsTrailingSlash(resolved)) {
        VnodeStat st{};
        int error=VfsLstatPathRaw(resolved,&st);
        return error?error:-17;
    }
    PathBuffer physicalRelative;if(!physicalRelative.allocate()){ return -12; }
    const char* relative=nullptr;MountEntry* mount=FindMount(resolved,&relative,physicalRelative);
    if (!mount || !mount->backing->fsOps) return -2;
    if(VfsReadOnly(mount))return -30;
    return mount->backing->fsOps->symlink ? mount->backing->fsOps->symlink(mount->backing->mountPriv,mount->backing->pdrv,target,relative) : -95;
}

int VfsReadlink(const char* path,char* buf,uint64_t bufsiz)
{
    if (!buf || !bufsiz) return -22;
    FileMutationGuard lookup(false);
    PathBuffer resolved;if(!resolved.allocate()){ return -12; }
    if (int error=VfsResolvePath(path,resolved,resolved.capacity(),{false})) return error;
    return VfsReadlinkRaw(resolved,buf,bufsiz);
}

void VfsClose(Vnode* vn)
{
    if (!vn) return;
    auto* mount=static_cast<MountEntry*>(vn->mountOwner);
    if(mount) {
        VfsInotifyVnodeEvent(vn,(vn->inotifyFlags&VfsInotifyWrite)?InotifyCloseWrite:InotifyCloseNoWrite);
        VfsInotifyForgetName(vn);
    }
    const bool dataHold=mount && vn->mountDataHold;
    VfsObject* object=vn->backendObject;
    if(vn->streamRelease)vn->streamRelease(vn);
    if (vn->ops && vn->ops->close) vn->ops->close(vn);
    kfree(vn->directoryPath);
    kfree(vn);
    VfsObjectRelease(object);
    if(dataHold && !__atomic_fetch_sub(&mount->nonDirectoryHolds,uint64_t{1},__ATOMIC_ACQ_REL))__builtin_trap();
    if (mount) { __atomic_fetch_sub(&mount->vnodeHolds,uint64_t{1},__ATOMIC_RELEASE);VfsMountDrop(mount); }
}

void VfsRelease(Vnode* vn)
{
    if (vn && __atomic_fetch_sub(&vn->refCount,uint32_t{1},__ATOMIC_ACQ_REL)==1)
        VfsClose(vn);
}

#include "vfs_retained_ops.inc"

#if defined(BROOK_GENERIC_INSTALL)
namespace {
struct CheckedGenericBacking {
    void* fs = nullptr;
    VfsObject* root = nullptr;
    VfsObject* home = nullptr;
    VfsPath nixTarget{};
    VfsPath homeTarget{};
    const VfsFsOps* ops = nullptr;

    ~CheckedGenericBacking() {
        VfsPathRelease(nixTarget);
        VfsPathRelease(homeTarget);
        VfsObjectRelease(home);
        VfsObjectRelease(root);
        Ext2DiscardUnpublishedCheckedBacking(fs);
    }
};

static int CheckedGenericDirectory(VfsObject* parent, const char* name, VfsObject** child,
                                   bool desktopOwned)
{
    if (!parent || !parent->ops->lookup) return -95;
    if (const int error = parent->ops->lookup(parent, name, child, false)) return error;
    VnodeStat stat{};
    if (const int error = VfsObjectStatLocked(*child, &stat)) return error;
    if (!stat.isDir || stat.isSymlink) return -20;
    if (desktopOwned && (stat.uid != 1000 || stat.gid != 1000 || (stat.mode & 0300) != 0300))
        return -13;
    return 0;
}

static int PrepareCheckedGenericBacking(Device* data, uint8_t drive, uint64_t publication,
                                        CheckedGenericBacking& prepared)
{
    if (!data || !publication || Ext2BoundDevice(drive) != data ||
        !DeviceMayRetireCheckedGenericProfile(data, publication)) return -13;
    VfsPath root{};
    if (const int error = VfsMountRootLocked(g_rootMount, &root)) return error;
    VfsOwnedWalk nix, ram, home;
    int error = VfsWalkAtLocked(root, root, "/nix", nix, {false});
    if (!error) error = VfsWalkAtLocked(root, root, "/data", ram, {false});
    if (!error) error = VfsWalkAtLocked(root, root, "/data/home", home, {false});
    VfsPathRelease(root);
    if (error) return error;

    const auto* previous = static_cast<const MountEntry*>(nix.value.object.attachment);
    const auto* temp = static_cast<const MountEntry*>(ram.value.object.attachment);
    if (!previous || previous->publication != publication || previous->backing->pdrv != drive ||
        !StrEq(previous->fsType, "ext2") || !VfsReadOnly(previous) || previous->backing->references != 1 ||
        previous->rootIdentity != nix.value.object.object->identity) return -13;
    if (!temp || !StrEq(temp->mountPoint, "/data") || !StrEq(temp->fsType, "tmpfs") ||
        !temp->backing->volatileBacking || VfsReadOnly(temp) || temp->rootIdentity != ram.value.object.object->identity ||
        home.value.object.attachment != temp || home.value.parent.attachment != temp ||
        !VfsPathSameObject(home.value.parent, ram.value.object)) return -18;
    VnodeStat target{};
    if ((error = VfsObjectStatLocked(home.value.object.object, &target))) return error;
    if (!target.isDir || target.isSymlink) return -20;

    if (!Ext2OpenUnpublishedCheckedBacking(drive, data, &prepared.fs)) return -5;
    const auto* ops = previous->backing->fsOps;
    if ((error = ops->root_object(prepared.fs, drive, &prepared.root))) return error;
    if (!prepared.root || prepared.root->identity != previous->rootIdentity ||
        prepared.root->ops != previous->rootObjectOps) return -5;
    VfsOwnedObject sourceParent;
    if ((error = CheckedGenericDirectory(prepared.root, "home", &sourceParent.value, false))) return error;
    if ((error = CheckedGenericDirectory(sourceParent.value, "brook", &prepared.home, true))) return error;
    prepared.ops = ops;
    prepared.nixTarget = previous->covered;
    if (!prepared.nixTarget.object) return -5;
    VfsPathRetain(prepared.nixTarget);
    prepared.homeTarget = home.value.object;
    VfsPathRetain(prepared.homeTarget);
    return DeviceMayRetireCheckedGenericProfile(data, publication) ? 0 : -13;
}
}

static void PrepareCheckedAttachment(MountEntry& mount, MountBacking* backing, VfsObject* root,
                                     const VfsPath& target, const char* label, const char* source,
                                     uint64_t rootDevice)
{
    mount = {};
    mount.owner = &g_initialNamespace;
    mount.referenceState = 1;
    mount.backing = backing;
    mount.rootObject = root;
    VfsObjectRetain(root);
    mount.rootIdentity = root->identity;
    mount.rootObjectOps = root->ops;
    mount.rootIdentityKnown = mount.linked = mount.used = true;
    mount.rootDevice = rootDevice;
    mount.attributes = mount.lockedAttributes = MountNoDev | MountNoSuid;
    mount.covered = target;
    VfsPathRetain(target);
    mount.publication = ++g_mountPublication;
    StrCopy(mount.fsType, "ext2", sizeof(mount.fsType));
    StrCopy(mount.mountPoint, label, sizeof(mount.mountPoint));
    StrCopy(mount.physicalRoot, source, sizeof(mount.physicalRoot));
}

GenericWritablePublish VfsPublishCheckedGenericBacking(Device* data, uint8_t drive, uint64_t publication)
{
    using Result = GenericWritablePublish;
    FileMutationGuard mutation;
    CheckedGenericBacking prepared;
    if (g_checkedGenericWritableBacking || g_mounts.count > ~uint32_t{0} - 2 ||
        PrepareCheckedGenericBacking(data, drive, publication, prepared)) return Result::RetainedReadOnly;

    VnodeStat stat{};
    if (VfsObjectStatLocked(prepared.root, &stat)) return Result::RetainedReadOnly;

    // Allocate everything that publication will need before unlinking the
    // checked read-only attachment. No new vnode or mount allocation is
    // possible after the first on-disk transition.
    constexpr uint32_t scratchBytes = LargeExt2MaxDescriptorBytes;
    auto* scratch = static_cast<uint8_t*>(kmalloc(scratchBytes));
    auto* backing = static_cast<MountBacking*>(kmalloc(sizeof(MountBacking)));
    auto* nix = static_cast<MountEntry*>(kmalloc(sizeof(MountEntry)));
    auto* home = static_cast<MountEntry*>(kmalloc(sizeof(MountEntry)));
    auto fail = [&](Result reason) {
        kfree(scratch); kfree(backing); kfree(nix); kfree(home);
        return reason;
    };
    if (!scratch || !backing || !nix || !home) return fail(Result::RetainedReadOnly);
    const auto retired = RetireCheckedProfileLocked(data, drive, publication);
    if (retired != GenericProfileRetire::Retired)
        return fail(retired == GenericProfileRetire::Retained ? Result::RetainedReadOnly : Result::RecoveryRequired);
    if (DeviceActivateCheckedGenericBacking(data, prepared.fs, scratch, scratchBytes))
        return fail(Result::RecoveryRequired);

    kfree(scratch);
    *backing = {};
    backing->fsOps = prepared.ops;
    backing->mountPriv = prepared.fs;
    backing->pdrv = drive;
    backing->references = 2;
    backing->checkedBootBacking = backing->independent = true;
    PrepareCheckedAttachment(*nix, backing, prepared.root, prepared.nixTarget, "/nix", "/", stat.dev);
    PrepareCheckedAttachment(*home, backing, prepared.home, prepared.homeTarget,
                             "/data/home", "/home/brook", stat.dev);
    Ext2PublishCheckedBacking(drive, prepared.fs);
    g_checkedGenericWritableBacking = prepared.fs;
    prepared.fs = nullptr;
    backing->next = g_backings;
    g_backings = backing;
    g_mounts.PublishPair(nix, home);
    return Result::Ready;
}

int VfsFinishCheckedGenericBacking()
{
    FileMutationGuard mutation;
    if (!g_checkedGenericWritableBacking) return 0;
    if (!g_checkedBackingDrained) return -30;
    return DeviceFinishCheckedGenericBacking(g_checkedGenericWritableBacking);
}

#endif

#include "vfs_mount_namespace.inc"

int VfsDetachPath(const char* path)
{
    if(!path || path[0]!='/')return -22;
    VfsPath root{};
    if(int error=VfsPathRoot(&root))return error;
    VfsPath target{};
    int error=VfsPathResolve(root,root,path,&target);
    VfsPathRelease(root);
    if(!error)error=VfsMountNamespaceDetach(&g_initialNamespace,target);
    VfsPathRelease(target);
    return error;
}

} // namespace brook
