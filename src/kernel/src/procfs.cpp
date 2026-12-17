#include "platform/identity.h"
#include "platform/quirks.h"
#include "path_buffer.h"
#include "process_user_namespace.h"
#include "process_fs.h"
#include "volumes.h"
#include "mount_namespace.h"
#include "mount_info_format.h"
#include "spinlock.h"
#include "vfs_object.h"
#include "apic.h"
// procfs — virtual /proc filesystem for Brook OS
//
// Provides read-only process and system information compatible with the
// Linux /proc layout that busybox ps/top expect.

#include "procfs.h"
#include "boot_stick.h"
#include "futex_waitv.h"
extern "C" uint32_t FutexSnapshotTask(uint32_t pid, brook::FutexTaskSnapshot* out, uint32_t capacity);
extern "C" uint32_t FutexDescribeSharedMappings(uint16_t pid, uint64_t incarnation, char* buffer, uint32_t capacity);
#include "synthetic_system_files.h"
#include "proc_inode.h"
#include "proc_auxv.h"
#include "syscall_internal.h"
#include "vfs.h"
#include "process.h"
#include "pid_namespace.h"
#include "process_namespaces.h"
#include "scheduler.h"
#include "smp.h"
#include "memory/physical_memory.h"
#include "memory/heap.h"
#include "memory/user_mapping.h"
#include "process_resident.h"
#include "exec_limits.h"
#include "user_copy.h"
#include "serial.h"
#include "net.h"
#include "module.h"
#include "virtio_blk.h"
#include "storage_io_stats.h"
#include "usb_system.h"
#if defined(BROOK_VOLUME_ENCRYPTION)
#include "cryptvol.h"
#endif
#include "ext2_vfs.h"
#include "fs/compressed_vfs.h"
#include "string.h"
#include "ksym_addrs.h"
#include "fd_table.h"
#include "resource_limits.h"
#include "proc_wait_info.h"
#include "thread_diag.h"
#include "syscall_strace.h"
#include "inotify.h"
#include "strong_random.h"
#include "nv_gsp_live.h"

uint64_t SoftRandU64();

namespace brook {


// ---- Helpers ----

static constexpr char ProcBootIdPath[] = "sys/kernel/random/boot_id";
static constexpr char ProcUserNsLimitPath[] = "sys/user/max_user_namespaces";
static constexpr uint32_t ProcBootIdBytes = 37;
static char g_procBootId[ProcBootIdBytes + 1];

static void InitBootId()
{
    uint8_t bytes[16];
    if (!StrongRandomBytes(bytes, sizeof(bytes))) {
        // A boot ID is a public boot discriminator, not an authentication secret.
        for (unsigned offset = 0; offset < sizeof(bytes); offset += 8) {
            const auto word = SoftRandU64();
            for (unsigned i = 0; i < 8; ++i) bytes[offset + i] = uint8_t(word >> (8 * i));
        }
    }
    bytes[6] = (bytes[6] & 0x0f) | 0x40;
    bytes[8] = (bytes[8] & 0x3f) | 0x80;
    const char* hex = "0123456789abcdef";
    auto* out = g_procBootId;
    for (unsigned i = 0; i < sizeof(bytes); ++i) {
        if (i == 4 || i == 6 || i == 8 || i == 10) *out++ = '-';
        *out++ = hex[bytes[i] >> 4];
        *out++ = hex[bytes[i] & 15];
    }
    *out = '\n';
}



static uint32_t ProcStrLen(const char* s)
{
    uint32_t n = 0;
    while (s && s[n]) ++n;
    return n;
}

static void ProcStrCopy(char* dst, const char* src, uint32_t maxLen)
{
    uint32_t i = 0;
    while (i + 1 < maxLen && src[i]) { dst[i] = src[i]; ++i; }
    dst[i] = '\0';
}

// Minimal snprintf-like formatting into a buffer. Returns bytes written (excl NUL).
static uint32_t ProcFmt(char* buf, uint32_t bufSize, const char* fmt, ...);

// Integer to decimal string. Returns pointer past last digit.
static char* U64ToDec(char* buf, uint64_t val)
{
    if (val == 0) { *buf++ = '0'; return buf; }
    char tmp[20];
    int n = 0;
    while (val > 0) { tmp[n++] = '0' + (val % 10); val /= 10; }
    for (int i = n - 1; i >= 0; --i) *buf++ = tmp[i];
    return buf;
}

static char HexDigit(uint8_t n)
{
    return static_cast<char>(n < 10 ? '0' + n : 'a' + (n - 10));
}

static char* U64ToHex(char* buf, uint64_t val)
{
    bool started = false;
    for (int shift = 60; shift >= 0; shift -= 4) {
        uint8_t n = static_cast<uint8_t>((val >> shift) & 0xF);
        if (!started && n == 0 && shift > 0) continue;
        started = true;
        *buf++ = HexDigit(n);
    }
    return buf;
}

static char* AppendStr(char* p, const char* s)
{
    while (*s) *p++ = *s++;
    return p;
}

static char* AppendU64(char* p, uint64_t val)
{
    char tmp[21];
    char* end = U64ToDec(tmp, val);
    *end = '\0';
    return AppendStr(p, tmp);
}

static char* I64ToDec(char* buf, int64_t val)
{
    if (val < 0) { *buf++ = '-'; val = -val; }
    return U64ToDec(buf, static_cast<uint64_t>(val));
}

// Simple format: %u, %lu, %d, %ld, %x, %lx, %s, %c — enough for /proc files.
static uint32_t ProcFmt(char* buf, uint32_t bufSize, const char* fmt, ...)
{
    __builtin_va_list ap;
    __builtin_va_start(ap, fmt);
    char* p = buf;
    char* end = buf + bufSize - 1;
    while (*fmt && p < end)
    {
        if (*fmt != '%') { *p++ = *fmt++; continue; }
        fmt++; // skip %
        bool isLong = false;
        if (*fmt == 'l') { isLong = true; fmt++; }
        switch (*fmt)
        {
        case 'u': {
            uint64_t v = isLong ? __builtin_va_arg(ap, uint64_t) : __builtin_va_arg(ap, uint32_t);
            char tmp[20]; char* t = U64ToDec(tmp, v);
            for (char* s = tmp; s < t && p < end; ) *p++ = *s++;
            break;
        }
        case 'd': {
            int64_t v = isLong ? __builtin_va_arg(ap, int64_t) : __builtin_va_arg(ap, int32_t);
            char tmp[21]; char* t = I64ToDec(tmp, v);
            for (char* s = tmp; s < t && p < end; ) *p++ = *s++;
            break;
        }
        case 'x': {
            uint64_t v = isLong ? __builtin_va_arg(ap, uint64_t) : __builtin_va_arg(ap, uint32_t);
            char tmp[17]; char* t = U64ToHex(tmp, v);
            for (char* s = tmp; s < t && p < end; ) *p++ = *s++;
            break;
        }
        case 's': {
            const char* s = __builtin_va_arg(ap, const char*);
            if (!s) s = "(null)";
            while (*s && p < end) *p++ = *s++;
            break;
        }
        case 'c': {
            int c = __builtin_va_arg(ap, int);
            *p++ = static_cast<char>(c);
            break;
        }
        default:
            if (p < end) *p++ = '%';
            if (p < end) *p++ = *fmt;
            break;
        }
        fmt++;
    }
    *p = '\0';
    __builtin_va_end(ap);
    return static_cast<uint32_t>(p - buf);
}

// ---- Procfs vnode types ----

// A procfs vnode holds a dynamically generated buffer.
struct ProcPriv {
    char*    data;
    uint32_t size;
    bool     isDir;
    uint16_t pid;
    uint16_t tgid;
    uint64_t incarnation;
    uint64_t groupIncarnation;
    bool taskRoot;
    bool taskMember;
    UserNamespace* userNamespace;
    UserAuthority openedAuthority;
    uint8_t mapKind; // 1 UID, 2 GID, 3 setgroups; independent namespace lease
    uint8_t sysDirectory; // ProcSysDirectory: fixed /proc/sys and /proc/net listings
    bool commandLine;
    bool auxiliaryVector;
    uint64_t auxvImageIdentity;
    bool environment;     // /proc/<pid>/environ (commandLine set too): the environment strings
    uint32_t ownerUid;    // environ: readable by root or this uid only
    bool residentStatusPending;
    KMutex residentStatusLock;
    uint64_t reportedOwner;
    // /proc/mounts and /proc/<pid>/mountinfo: the mount-table generation this
    // open file last reported, for Linux's POLLERR|POLLPRI change event.
    bool mountWatch;
    uint64_t mountSeen;
};

static int ProcReportedInode(VfsObject*,uint64_t*);
static int ProcOpenedIdentity(Vnode*,VnodeStat*);
static const PidNamespace* ProcOpenedPidView(const Vnode*);

static constexpr unsigned ProcStatusCapacity = 768;

// Build at first read, outside pathname lookup and its VFS mutation lock.
// Range topology and the AS lifetime are pinned only during the page walk.
static int ProcAppendResidentStatus(ProcPriv& status)
{
    struct Guard {
        ProcPriv& status;
        Process* actor = ProcessCurrent();
        explicit Guard(ProcPriv& value) : status(value) {
            if (actor) SchedulerKernelRegionEnter(actor);
            KMutexLock(&status.residentStatusLock);
        }
        ~Guard() {
            KMutexUnlock(&status.residentStatusLock);
            if (actor) SchedulerKernelRegionLeave(actor);
        }
    } guard(status);
    if (!__atomic_load_n(&status.residentStatusPending, __ATOMIC_ACQUIRE)) return 0;

    ResidentPages resident;
    if (const int error = ProcessMeasureResident(status.pid, status.incarnation, resident)) return error;

    const uint32_t prefix = __atomic_load_n(&status.size, __ATOMIC_RELAXED);
    const uint32_t suffix = ProcFmt(status.data + prefix, ProcStatusCapacity - prefix,
        "VmSize:\t%lu kB\n"
        "VmRSS:\t%lu kB\n"
        "RssAnon:\t%lu kB\n"
        "RssFile:\t%lu kB\n"
        "RssShmem:\t%lu kB\n",
        resident.virtualPages * 4, resident.Total() * 4, resident.anonymous * 4,
        resident.file * 4, resident.shared * 4);
    __atomic_store_n(&status.size, prefix + suffix, __ATOMIC_RELEASE);
    __atomic_store_n(&status.residentStatusPending, false, __ATOMIC_RELEASE);
    return 0;
}

// The descriptor identifies a task incarnation plus the exec image observed
// at open. Reading never follows a reused PID or exposes a replacement exec.
struct ProcAuxvTarget {
    Process* task = nullptr;
    AddressSpaceState* image = nullptr;
    ~ProcAuxvTarget() {
        AddressSpaceUnref(image);
        if (task) ProcessUnref(task);
    }

    int acquire(uint16_t pid, uint64_t incarnation) {
        task = SchedulerFindProcessReference(pid);
        if (!task || task->incarnation != incarnation) return -3;
        bool exists = false;
        image = SchedulerReferenceProcessAddressSpace(pid, incarnation, &exists);
        return exists ? 0 : -3;
    }
};

static int ProcAuxvRead(const ProcPriv& file, void* buf, uint64_t len, uint64_t* offset)
{
    if (!len) return 0;
    auto* reader = ProcessCurrent();
    KernelOperationGuard operation(reader);
    ProcAuxvTarget target;
    if (const int error = target.acquire(file.pid, file.incarnation)) return error;
    if (!target.image || target.image->identity != file.auxvImageIdentity) return 0;
    if (!ProcessCanReadAuxv(reader, target.task, target.image)) return -13;

    uint64_t words[AddressSpaceState::SavedAuxvWords];
    uint32_t size;
    KRwLockReadLock(&target.image->mutation);
    const bool valid = ProcAuxvByteCount(target.image->savedAuxv, target.image->savedAuxvWords,
                                       AddressSpaceState::SavedAuxvWords,size);
    if (valid && size) memcpy(words,target.image->savedAuxv,size);
    KRwLockReadUnlock(&target.image->mutation);
    if (!valid) return -5;

    // Credentials or the image can change during the snapshot. Revalidate
    // before delivery. No foreign mapping lock survives the user copy.
    bool exists = false;
    auto* current = SchedulerReferenceProcessAddressSpace(file.pid,file.incarnation,&exists);
    const bool unchanged = current == target.image;
    AddressSpaceUnref(current);
    if (!unchanged) return exists ? 0 : -3;
    if (!ProcessCanReadAuxv(reader,target.task,target.image)) return -13;

    const uint32_t bytes = ProcAuxvReadLength(size,*offset,len);
    if (!bytes) return 0;
    const auto* source = reinterpret_cast<const uint8_t*>(words) + *offset;
    uint32_t copied = bytes;
    if (reinterpret_cast<uint64_t>(buf) < 0x0000800000000000ULL)
        copied = CopyToUserBytes(reinterpret_cast<uint64_t>(buf),source,bytes);
    else memcpy(buf,source,bytes);
    *offset += copied;
    return copied ? int(copied) : -14;
}

// VnodeOps for procfs files
static int ProcFileOpen(Vnode*, int) { return 0; }

static int ProcFileRead(Vnode* vn, void* buf, uint64_t len, uint64_t* offset)
{
    auto* pp = static_cast<ProcPriv*>(vn->priv);
    if (pp && pp->auxiliaryVector) return ProcAuxvRead(*pp,buf,len,offset);
    if (pp && pp->commandLine) {
        if (pp->environment) {   // Linux: PTRACE_MODE_READ; here: root or the same uid
            Process* reader=ProcessCurrent();
            if (!reader || (reader->euid && reader->euid!=pp->ownerUid)) return -13;
        }
        struct ReadOperation {
            Process* actor=ProcessCurrent();
            ReadOperation() { if(actor)SchedulerKernelRegionEnter(actor); }
            ~ReadOperation() { if(actor)SchedulerKernelRegionLeave(actor); }
        } operation;
        if (!len) return 0;
        bool exists=false;
        auto* space=SchedulerReferenceProcessAddressSpace(pp->pid,pp->incarnation,&exists);
        if (!space) return exists?0:-3; // zombie/kernel EOF, departed incarnation ESRCH
        const uint32_t capacity=len>EXEC_ARG_BYTES?EXEC_ARG_BYTES:static_cast<uint32_t>(len);
        auto* staged=static_cast<uint8_t*>(kmalloc(capacity));
        if (!staged) { AddressSpaceUnref(space);return -12; }
        const int result = pp->environment
            ? static_cast<int>(UserMappingReadArguments(space, *offset, staged, capacity, false, true))
            : UserMappingTryReadArguments(space, *offset, staged, capacity);
        AddressSpaceUnref(space);
        if (result <= 0) { kfree(staged); return result; }
        // Destination can fault; no foreign AS gate or frame reference is held.
        const auto copied = static_cast<uint32_t>(result);
        uint32_t delivered=copied;
        if (reinterpret_cast<uint64_t>(buf)<0x0000800000000000ULL)
            delivered=CopyToUserBytes(reinterpret_cast<uint64_t>(buf),staged,copied);
        else memcpy(buf,staged,copied);
        kfree(staged);*offset+=delivered;
        return delivered?static_cast<int>(delivered):copied?-14:0;
    }
    if (!pp || !pp->data || !len) return 0;
    if (__atomic_load_n(&pp->residentStatusPending, __ATOMIC_ACQUIRE)) {
        if (const int error = ProcAppendResidentStatus(*pp)) return error;
    }
    const uint32_t size = __atomic_load_n(&pp->size, __ATOMIC_ACQUIRE);
    if (*offset >= size) return 0;
    uint64_t avail = size - *offset;
    if (len > avail) len = avail;
    auto* src = reinterpret_cast<const uint8_t*>(pp->data + *offset);
    auto* dst = static_cast<uint8_t*>(buf);
    memcpy(dst, src, len);
    *offset += len;
    return static_cast<int>(len);
}

static int ProcFileWrite(Vnode*, const void*, uint64_t, uint64_t*) { return -1; }

static void ProcFileClose(Vnode* vn)
{
    auto* pp = static_cast<ProcPriv*>(vn->priv);
    if (pp) { UserNamespaceRelease(pp->userNamespace);UserNamespaceRelease(pp->openedAuthority.ns);kfree(pp->data); kfree(pp); }
}

static int ProcFileStat(Vnode* vn, VnodeStat* st)
{
    auto* pp = static_cast<ProcPriv*>(vn->priv);
    st->size = pp ? __atomic_load_n(&pp->size, __ATOMIC_ACQUIRE) : 0;
    st->isDir = false;st->mode=pp && pp->auxiliaryVector?0100400:0100444;st->dev=0x70726f63;
    st->nlink=1;
    if(vn->backendObject)if(int error=ProcOpenedIdentity(vn,st))return error;
    return 0;
}

static VnodeOps g_procFileOps = {
    ProcFileOpen, ProcFileRead, ProcFileWrite, nullptr, ProcFileClose, ProcFileStat, nullptr
};

// VnodeOps for procfs directories (readdir support)
static int ProcDirRead(Vnode*, void*, uint64_t, uint64_t*) { return -1; }
static void ProcDirClose(Vnode* vn)
{
    auto* pp = static_cast<ProcPriv*>(vn->priv);
    if (pp) { UserNamespaceRelease(pp->userNamespace);UserNamespaceRelease(pp->openedAuthority.ns);kfree(pp->data); kfree(pp); }
}

// Forward declare readdir
static int ProcRootReaddir(Vnode* vn, DirEntry* out, uint32_t* cookie);
static int ProcPidReaddir(Vnode* vn, DirEntry* out, uint32_t* cookie);
static int ProcFdReaddir(Vnode* vn, DirEntry* out, uint32_t* cookie);
static int ProcFdInfoReaddir(Vnode* vn, DirEntry* out, uint32_t* cookie);
static Vnode* GenPidFdInfo(const FdSnapshot& fd);
static Vnode* GenPidFdLink(uint16_t pid, int fd, uint64_t incarnation = 0);
static int ProcTaskReaddir(Vnode* vn, DirEntry* out, uint32_t* cookie);

static int ProcDirStat(Vnode* vn, VnodeStat* st)
{
    auto* pp = static_cast<ProcPriv*>(vn->priv);
    if (pp && pp->pid)
    {
        ProcessSnapshot snap;
        if (!SchedulerSnapshotProcess(pp->pid, &snap) || snap.incarnation != pp->incarnation ||
            (pp->taskMember && snap.state == ProcessState::Terminated)) return -1;
        st->ino = (pp->incarnation << 20) | (uint64_t{pp->pid} << 4) | (pp->taskRoot ? 2 : 1);
        st->nlink = pp->taskRoot ? 2 + SchedulerCountTasks(pp->tgid, pp->groupIncarnation) : 2;
    }
    else st->nlink = 2;
    st->size = 0;
    st->isDir = true;st->mode=0040555;st->dev=0x70726f63;
    if(vn->backendObject)if(int error=ProcOpenedIdentity(vn,st))return error;
    return 0;
}

static VnodeOps g_procFdDirOps = {
    ProcFileOpen, ProcDirRead, ProcFileWrite, ProcFdReaddir, ProcDirClose, ProcDirStat, nullptr
};

static int ProcFdInfoDirStat(Vnode* node,VnodeStat* out)
{
    if(node->backendObject)return node->backendObject->ops->stat(node->backendObject,out);
    return ProcDirStat(node,out);
}
static VnodeOps g_procFdInfoDirOps = {
    ProcFileOpen, ProcDirRead, ProcFileWrite, ProcFdInfoReaddir, ProcDirClose, ProcFdInfoDirStat, nullptr
};

static VnodeOps g_procRootDirOps = {
    ProcFileOpen, ProcDirRead, ProcFileWrite, ProcRootReaddir, ProcDirClose, ProcDirStat, nullptr
};

static VnodeOps g_procPidDirOps = {
    ProcFileOpen, ProcDirRead, ProcFileWrite, ProcPidReaddir, ProcDirClose, ProcDirStat, nullptr
};

static VnodeOps g_procTaskDirOps = {
    ProcFileOpen, ProcDirRead, ProcFileWrite, ProcTaskReaddir, ProcDirClose, ProcDirStat, nullptr
};

// ---- Helper: create a procfs vnode from a buffer ----

static Vnode* MakeProcVnode(char* data, uint32_t size, bool isDir = false, VnodeOps* ops = nullptr)
{
    auto* pp = static_cast<ProcPriv*>(kmalloc(sizeof(ProcPriv)));
    if (!pp) { kfree(data); return nullptr; }
    *pp = {};
    pp->data = data;
    pp->size = size;
    pp->isDir = isDir;

    auto* vn = static_cast<Vnode*>(kmalloc(sizeof(Vnode)));
    if (!vn) { kfree(data); kfree(pp); return nullptr; }
    vn->streamPipe=nullptr;vn->streamOwner=nullptr;vn->streamRelease=nullptr;
        vn->directoryPath = nullptr;
    vn->mountOwner = nullptr;
    vn->backendObject = nullptr;
    vn->ops = ops ? ops : &g_procFileOps;
    vn->type = isDir ? VnodeType::Dir : VnodeType::File;
    vn->priv = pp;
    vn->refCount = 1; vn->cacheId = 0;
    return vn;
}


static Vnode* MakeMountWatchVnode(char* data, uint32_t size, uint64_t generation)
{
    Vnode* vn = MakeProcVnode(data, size);
    if (vn) {
        auto* pp = static_cast<ProcPriv*>(vn->priv);
        pp->mountWatch = true;
        pp->mountSeen = generation;
    }
    return vn;
}

// Linux mounts_poll(): once per mount-table change, per open file.
bool ProcMountTableChanged(Vnode* vn)
{
    if (!vn || vn->ops != &g_procFileOps || !vn->priv) return false;
    auto* pp = static_cast<ProcPriv*>(vn->priv);
    if (!pp->mountWatch) return false;
    const uint64_t current = VfsMountTableGeneration();
    return __atomic_exchange_n(&pp->mountSeen, current, __ATOMIC_ACQ_REL) != current;
}

static int ProcMapRead(Vnode* vn,void* data,uint64_t length,uint64_t* offset) {
    auto* pp=static_cast<ProcPriv*>(vn->priv);char text[80];
    uint32_t size=ProcessUserMapRead(pp->userNamespace,pp->openedAuthority.ns,pp->mapKind==2,pp->mapKind==3,text,sizeof(text));
    if(*offset>=size)return 0;if(length>size-*offset)length=size-*offset;
    memcpy(data,text+*offset,length);*offset+=length;return int(length);
}
static int ProcMapWrite(Vnode* vn,const void* data,uint64_t length,uint64_t* offset) {
    if(*offset || !length || length>255)return -22;
    char text[256];memcpy(text,data,length);
    auto* pp=static_cast<ProcPriv*>(vn->priv);
    int error=ProcessUserMapWrite(pp->userNamespace,pp->openedAuthority,text,length,pp->mapKind==2,pp->mapKind==3);
    if(error)return error;*offset+=length;return int(length);
}
static int ProcMapStat(Vnode* vn,VnodeStat* st) {
    int result=ProcFileStat(vn,st);auto* pp=static_cast<ProcPriv*>(vn->priv);
    st->mode=0100644;st->uid=pp->userNamespace?pp->userNamespace->owner:0;return result;
}
static VnodeOps g_procMapOps={ProcFileOpen,ProcMapRead,ProcMapWrite,nullptr,ProcFileClose,ProcMapStat,nullptr};

// Read-only reporting of Brook's fixed unmapped-ID policy. These values are
// shared with credential conversion, not mutable sysctl compatibility stubs.
static Vnode* GenOverflowId()
{
    char* text=static_cast<char*>(kmalloc(16));if(!text)return nullptr;
    char* end=U64ToDec(text,UserIdOverflow);*end++='\n';*end=0;
    return MakeProcVnode(text,uint32_t(end-text));
}
static int ProcUserNsLimitRead(Vnode* node, void* buffer, uint64_t length, uint64_t* offset)
{
    const auto* opened = static_cast<ProcPriv*>(node->priv);
    char text[16];
    char* end = U64ToDec(text, ProcessUserNamespaceLimitRead(opened->userNamespace));
    *end++ = '\n';
    const uint64_t bytes = end - text;
    if (*offset >= bytes) return 0;
    if (length > bytes - *offset) length = bytes - *offset;
    memcpy(buffer, text + *offset, length);
    *offset += length;
    return static_cast<int>(length);
}
static int ProcUserNsLimitWrite(Vnode* node, const void* data, uint64_t length, uint64_t* offset)
{
    if (*offset || !length || length > 16) return -22;
    auto* opened = static_cast<ProcPriv*>(node->priv);
    if (int error = ProcessUserNamespaceLimitWrite(opened->userNamespace, static_cast<const char*>(data), length))
        return error;
    *offset += length;
    return static_cast<int>(length);
}
static int ProcUserNsLimitStat(Vnode* node, VnodeStat* stat)
{
    const int result = ProcFileStat(node, stat);
    const auto* opened = static_cast<ProcPriv*>(node->priv);
    stat->mode = opened->userNamespace ? 0100644 : 0100444;
    stat->uid = opened->userNamespace ? opened->userNamespace->owner : 0;
    return result;
}
static VnodeOps g_procUserNsLimitOps = {ProcFileOpen, ProcUserNsLimitRead, ProcUserNsLimitWrite,
                                        nullptr, ProcFileClose, ProcUserNsLimitStat, nullptr};

static Vnode* OpenProcUserNsLimit(int flags, int* error)
{
    auto* scope = ProcessUserNamespaceAcquire(ProcessCurrent());
    if ((flags & (VFS_O_WRITE | VFS_O_READWRITE)) && !ProcessUserNamespaceLimitCanWrite(scope)) {
        UserNamespaceRelease(scope);
        *error = -13;
        return nullptr;
    }
    auto* node = MakeProcVnode(nullptr, 0, false, &g_procUserNsLimitOps);
    if (!node) {
        UserNamespaceRelease(scope);
        *error = -12;
        return nullptr;
    }
    static_cast<ProcPriv*>(node->priv)->userNamespace = scope;
    return node;
}

// Read-only reporting of Brook's fixed unmapped-ID policy. These values are
// shared with credential conversion, not mutable sysctl compatibility stubs.
static Vnode* GenBootId()
{
    auto* text = static_cast<char*>(kmalloc(sizeof(g_procBootId)));
    if (!text) return nullptr;
    memcpy(text, g_procBootId, sizeof(g_procBootId));
    return MakeProcVnode(text, ProcBootIdBytes);
}

// Fixed listings: /proc/sys, sys/kernel, sys/fs, sys/fs/inotify and /proc/net.
enum ProcSysDirectory : uint8_t { ProcSysRoot, ProcSysKernel, ProcSysFs, ProcSysFsInotify, ProcNetDirectory, ProcSysRandom, ProcSysUser };
static const char* const g_procNetNames[]={"dev","tcp","udp","sockstat","route","if_inet6"};
static constexpr uint32_t ProcNetFiles=sizeof(g_procNetNames)/sizeof(*g_procNetNames);
// Order matches InotifyLimitValue's index.
static const char* const g_procInotifyNames[]={"max_queued_events","max_user_instances","max_user_watches"};
// file-max describes the aggregate capacity of the fixed per-task fd tables.
// nr_open is the maximum accepted hard RLIMIT_NOFILE, a separate limit.
static constexpr struct {
    const char* name;
    uint64_t value;
} g_procFsLimits[] = {
    {"file-max", uint64_t(MAX_PROCESSES) * MAX_FDS},
    {"nr_open", RlimitNrOpen},
};
static constexpr uint32_t ProcFsLimitCount = sizeof(g_procFsLimits) / sizeof(*g_procFsLimits);

static int ProcFsLimitIndex(const char* name)
{
    for (uint32_t i = 0; i < ProcFsLimitCount; ++i)
        if (!strcmp(name, g_procFsLimits[i].name)) return static_cast<int>(i);
    return -1;
}

static int ProcFsLimitPathIndex(const char* path)
{
    static constexpr char prefix[] = "sys/fs/";
    if (strncmp(path, prefix, sizeof(prefix) - 1)) return -1;
    return ProcFsLimitIndex(path + sizeof(prefix) - 1);
}

static int ProcSysReaddir(Vnode* node,DirEntry* out,uint32_t* cookie)
{
    static const char* const root[]={"kernel","fs","user"};
    static const char* const kernel[]={"overflowuid","overflowgid","random"};
    static const char* const fs[]={"inotify"};
    struct Listing { const char* const* names; uint32_t count; bool directories; };
    static const char* const random[]={"boot_id"};
    static const char* const user[]={"max_user_namespaces"};
    const Listing listings[]={{root,3,true},{kernel,3,false},{fs,1,true},{g_procInotifyNames,3,false},{g_procNetNames,ProcNetFiles,false},{random,1,false},{user,1,false}};
    const uint8_t which=static_cast<ProcPriv*>(node->priv)->sysDirectory;
    if(which>=sizeof(listings)/sizeof(*listings))return 0;
    const auto& listing=listings[which];
    if (which == ProcSysFs && *cookie > 0) {
        const uint32_t index = *cookie - 1;
        if (index >= ProcFsLimitCount) return 0;
        *out = {};
        ProcStrCopy(out->name, g_procFsLimits[index].name, sizeof(out->name));
        ++*cookie;
        return 1;
    }
    if(*cookie>=listing.count)return 0;
    *out={};ProcStrCopy(out->name,listing.names[*cookie],sizeof(out->name));
    out->isDir=listing.directories || (which==ProcSysKernel && *cookie==2);++*cookie;return 1;
}
static VnodeOps g_procSysDirOps={ProcFileOpen,ProcDirRead,ProcFileWrite,ProcSysReaddir,ProcDirClose,ProcDirStat,nullptr};
static Vnode* MakeProcSysDirectory(uint8_t which)
{
    auto* node=MakeProcVnode(nullptr,0,true,&g_procSysDirOps);
    if(node)static_cast<ProcPriv*>(node->priv)->sysDirectory=which;
    return node;
}
static Vnode* GenProcLimit(uint64_t value)
{
    char* text=static_cast<char*>(kmalloc(22));if(!text)return nullptr;
    char* end=U64ToDec(text,value);*end++='\n';*end=0;
    return MakeProcVnode(text,uint32_t(end-text));
}
static int ProcInotifyLimitIndex(const char* path)
{
    static constexpr char prefix[]="sys/fs/inotify/";
    if(strncmp(path,prefix,sizeof(prefix)-1))return -1;
    for(uint32_t i=0;i<3;++i)if(!strcmp(path+sizeof(prefix)-1,g_procInotifyNames[i]))return static_cast<int>(i);
    return -1;
}
static bool ProcOverflowPath(const char* path)
{
    return !strcmp(path,"sys/kernel/overflowuid") || !strcmp(path,"sys/kernel/overflowgid");
}

// ---- Content generators ----

static const char* StateStr(ProcessState s)
{
    switch (s) {
        case ProcessState::Ready:      return "R";
        case ProcessState::Running:    return "R";
        case ProcessState::Blocked:    return "S";
        case ProcessState::Stopped:    return "T";
        case ProcessState::Terminated: return "Z";
        default: return "?";
    }
}

static char StateChar(ProcessState s)
{
    switch (s) {
        case ProcessState::Ready:      return 'R';
        case ProcessState::Running:    return 'R';
        case ProcessState::Blocked:    return 'S';
        case ProcessState::Stopped:    return 'T';
        case ProcessState::Terminated: return 'Z';
        default: return '?';
    }
}

// /proc/stat — CPU time statistics
static Vnode* GenStat()
{
    uint32_t cpuCount = SmpGetCpuCount();
    if (cpuCount == 0) cpuCount = 1;

    // Allocate enough for summary + per-CPU lines
    uint32_t bufSize = 512 + cpuCount * 80;
    auto* buf = static_cast<char*>(kmalloc(bufSize));
    if (!buf) return nullptr;

    // Sum per-CPU counters for both busy (user+system) and idle.
    // Using per-CPU counters avoids a 153KB stack allocation for process snapshots.
    uint64_t totalBusy = 0, totalIdle = 0;
    for (uint32_t c = 0; c < cpuCount; ++c)
    {
        uint64_t cpuBusy = 0, cpuIdle = 0;
        SchedulerGetCpuTicks(c, cpuBusy, cpuIdle);
        totalBusy += cpuBusy;
        totalIdle += cpuIdle;
    }

    // Convert ms ticks to centiseconds (HZ=100)
    uint64_t user = totalBusy / 10;
    uint64_t idle = totalIdle / 10;

    // Summary line (aggregate across all CPUs)
    uint32_t n = ProcFmt(buf, bufSize,
        "cpu  %lu %lu %lu %lu 0 0 0 0 0 0\n",
        user, 0UL, 0UL, idle);

    // Per-CPU lines with actual per-CPU tick counters
    for (uint32_t c = 0; c < cpuCount; ++c)
    {
        uint64_t cpuBusy = 0, cpuIdle = 0;
        SchedulerGetCpuTicks(c, cpuBusy, cpuIdle);
        // Convert ms ticks to centiseconds (HZ=100)
        uint64_t perUser = cpuBusy / 10;
        uint64_t perIdle = cpuIdle / 10;
        n += ProcFmt(buf + n, bufSize - n,
            "cpu%u %lu %lu %lu %lu 0 0 0 0 0 0\n",
            c, perUser, 0UL, 0UL, perIdle);
    }

    const auto schedule = SchedulerReadProcStats();
    n += ProcFmt(buf + n, bufSize - n,
        "intr 0\n"
        "ctxt %lu\n"
        "btime %lu\n"
        "processes %lu\n"
        "procs_running %u\n"
        "procs_blocked %u\n",
        schedule.contextSwitches, 0UL, // btime
        SchedulerGetTotalForks(), schedule.runnable, schedule.ioBlocked);

    return MakeProcVnode(buf, n);
}

// /proc/meminfo
static Vnode* GenMeminfo()
{
    auto* buf = static_cast<char*>(kmalloc(1024));
    if (!buf) return nullptr;

    const auto memory = PmmReadOwnerStats();
    const uint64_t totalKB = memory.ramPages * 4;
    const uint64_t freeKB = memory.freePages * 4;

    uint32_t n = ProcFmt(buf, 1024,
        "MemTotal:       %lu kB\n"
        "MemFree:        %lu kB\n"
        "MemAvailable:   %lu kB\n"
        "Buffers:        %lu kB\n"
        "Cached:         %lu kB\n"
        "Slab:           %lu kB\n"
        "KernelStack:    %lu kB\n"
        "PageTables:     %lu kB\n"
        "Shmem:          %lu kB\n"
        "SwapCached:     0 kB\n"
        "SwapTotal:      0 kB\n"
        "SwapFree:       0 kB\n",
        totalKB, freeKB, memory.AvailablePages() * 4,
        memory.BufferPages() * 4, memory.CachedPages() * 4,
        memory.Pages(PmmOwner::KernelHeap) * 4, memory.Pages(PmmOwner::KernelStacks) * 4,
        memory.Pages(PmmOwner::PageTables) * 4, memory.Pages(PmmOwner::Shmem) * 4);

    return MakeProcVnode(buf, n);
}

// A read-only, versioned readiness record for RAM-resident maintenance tools.
static Vnode* GenAppSnapshot()
{
    const auto state=CompressedVfsAppSnapshotInfo();
    auto* buf=static_cast<char*>(kmalloc(320));if(!buf)return nullptr;
    char hash[65]{};constexpr char digits[]="0123456789abcdef";
    for(unsigned i=0;i<32;i++){hash[2*i]=digits[state.hash[i]>>4];hash[2*i+1]=digits[state.hash[i]&15];}
    uint32_t n=ProcFmt(buf,320,"BROOK_APP_SNAPSHOT_V1 %u %u %u %lu %u %s %s\n",
        state.configured?1u:0u,state.ready?1u:0u,state.sourceClosed?1u:0u,state.bytes,
        uint32_t(state.error),state.source[0]?state.source:"-",hash);
    return MakeProcVnode(buf,n);
}

#ifdef BROOK_NV_GSP
// /proc/brook_gpu — the RTX telemetry sampler's newest sample (nv_gpu_telemetry.h): "key value"
// lines; "valid 0" before the first sample or without GSP-RM.
static Vnode* GenBrookGpu()
{
    constexpr uint32_t cap = 2048;
    auto* buf = static_cast<char*>(kmalloc(cap));
    if (!buf) return nullptr;
    return MakeProcVnode(buf, NvGpuTelemetryProcText(buf, cap));
}
#endif

// /proc/uptime — seconds idle_seconds
static Vnode* GenUptime()
{
    auto* buf = static_cast<char*>(kmalloc(64));
    if (!buf) return nullptr;

    uint64_t ticks = ApicTickCount();
    uint64_t secs = ticks / 1000;
    uint64_t frac = (ticks % 1000) / 10;  // centiseconds

    // Idle time: sum idle ticks across all CPUs
    uint64_t totalIdle = 0;
    uint32_t cpuCount = SmpGetCpuCount();
    for (uint32_t i = 0; i < cpuCount; ++i)
    {
        uint64_t busy, idle;
        SchedulerGetCpuTicks(i, busy, idle);
        totalIdle += idle;
    }
    uint64_t idleSecs = totalIdle / 1000;
    uint64_t idleFrac = (totalIdle % 1000) / 10;

    // ProcFmt has no width/padding modifiers. Emit both centisecond digits
    // explicitly: printing 9 as ".9" would turn 0.09 seconds into 0.9.
    uint32_t n = ProcFmt(buf, 64, "%lu.%c%c %lu.%c%c\n",
        secs, static_cast<int>('0' + frac / 10), static_cast<int>('0' + frac % 10),
        idleSecs, static_cast<int>('0' + idleFrac / 10), static_cast<int>('0' + idleFrac % 10));
    return MakeProcVnode(buf, n);
}

// /proc/version
static Vnode* GenVersion()
{
    auto* buf = static_cast<char*>(kmalloc(128));
    if (!buf) return nullptr;

    uint32_t n = ProcFmt(buf, 128,
        "Brook OS version 0.1 (clang) #1 SMP\n");
    return MakeProcVnode(buf, n);
}

// /proc/loadavg
static Vnode* GenLoadavg()
{
    auto* buf = static_cast<char*>(kmalloc(64));
    if (!buf) return nullptr;

    uint32_t total = 0, running = 0;
    SchedulerGetProcessCounts(total, running);

    uint32_t avg1, avg5, avg15;
    SchedulerGetLoadAvg(avg1, avg5, avg15);

    // Format: 1min 5min 15min running/total lastpid
    // Values are fixed-point * 1000, so 1500 = "1.50"
    char* p = buf;
    p = AppendU64(p, avg1 / 1000); *p++ = '.';
    uint32_t frac1 = (avg1 % 1000) / 10;
    if (frac1 < 10) *p++ = '0';
    p = AppendU64(p, frac1);
    *p++ = ' ';
    p = AppendU64(p, avg5 / 1000); *p++ = '.';
    uint32_t frac5 = (avg5 % 1000) / 10;
    if (frac5 < 10) *p++ = '0';
    p = AppendU64(p, frac5);
    *p++ = ' ';
    p = AppendU64(p, avg15 / 1000); *p++ = '.';
    uint32_t frac15 = (avg15 % 1000) / 10;
    if (frac15 < 10) *p++ = '0';
    p = AppendU64(p, frac15);
    *p++ = ' ';
    p = AppendU64(p, running);
    *p++ = '/';
    p = AppendU64(p, total);
    *p++ = ' ';
    p = AppendU64(p, SchedulerGetTotalForks());
    *p++ = '\n';
    *p = '\0';

    return MakeProcVnode(buf, static_cast<uint32_t>(p - buf));
}

// /proc/cpuinfo — per-CPU information including feature flags.
// Many apps (VLC, FFmpeg, glibc ifunc) read this for CPU capabilities.
static Vnode* GenCpuinfo()
{
    uint32_t cpuCount = SmpGetCpuCount();
    if (cpuCount == 0) cpuCount = 1;

    // Query CPUID for feature flags
    uint32_t eax, ebx, ecx, edx;

    // Leaf 0: vendor string
    char vendor[13] = {};
    __asm__ volatile("cpuid" : "=a"(eax), "=b"(ebx), "=c"(ecx), "=d"(edx) : "a"(0));
    __builtin_memcpy(vendor + 0, &ebx, 4);
    __builtin_memcpy(vendor + 4, &edx, 4);
    __builtin_memcpy(vendor + 8, &ecx, 4);

    // Leaf 1: feature bits
    uint32_t feat_ecx = 0, feat_edx = 0;
    __asm__ volatile("cpuid" : "=a"(eax), "=b"(ebx), "=c"(ecx), "=d"(edx) : "a"(1));
    feat_ecx = ecx;
    feat_edx = edx;
    uint32_t family = ((eax >> 8) & 0xF) + ((eax >> 20) & 0xFF);
    uint32_t model  = ((eax >> 4) & 0xF) | (((eax >> 16) & 0xF) << 4);
    uint32_t stepping = eax & 0xF;

    // Leaf 7: extended features (AVX2, BMI, etc.)
    uint32_t leaf7_ebx = 0;
    __asm__ volatile("cpuid" : "=a"(eax), "=b"(ebx), "=c"(ecx), "=d"(edx) : "a"(7), "c"(0));
    leaf7_ebx = ebx;

    // Build flags string
    char flags[512];
    char* fp = flags;
    char* fEnd = flags + sizeof(flags) - 1;
    auto addFlag = [&](bool cond, const char* name) {
        if (!cond) return;
        if (fp > flags && fp < fEnd) *fp++ = ' ';
        while (*name && fp < fEnd) *fp++ = *name++;
    };
    // EDX flags
    addFlag(feat_edx & (1U << 0),  "fpu");
    addFlag(feat_edx & (1U << 4),  "tsc");
    addFlag(feat_edx & (1U << 5),  "msr");
    addFlag(feat_edx & (1U << 8),  "cx8");
    addFlag(feat_edx & (1U << 15), "cmov");
    addFlag(feat_edx & (1U << 19), "clflush");
    addFlag(feat_edx & (1U << 23), "mmx");
    addFlag(feat_edx & (1U << 24), "fxsr");
    addFlag(feat_edx & (1U << 25), "sse");
    addFlag(feat_edx & (1U << 26), "sse2");
    addFlag(feat_edx & (1U << 28), "ht");
    // ECX flags
    addFlag(feat_ecx & (1U << 0),  "sse3");
    addFlag(feat_ecx & (1U << 1),  "pclmulqdq");
    addFlag(feat_ecx & (1U << 9),  "ssse3");
    addFlag(feat_ecx & (1U << 12), "fma");
    addFlag(feat_ecx & (1U << 13), "cx16");
    addFlag(feat_ecx & (1U << 19), "sse4_1");
    addFlag(feat_ecx & (1U << 20), "sse4_2");
    addFlag(feat_ecx & (1U << 22), "movbe");
    addFlag(feat_ecx & (1U << 23), "popcnt");
    addFlag(feat_ecx & (1U << 25), "aes");
    addFlag(feat_ecx & (1U << 26), "xsave");
    addFlag(feat_ecx & (1U << 28), "avx");
    addFlag(feat_ecx & (1U << 29), "f16c");
    addFlag(feat_ecx & (1U << 30), "rdrand");
    // Leaf 7 EBX
    addFlag(leaf7_ebx & (1U << 3),  "bmi1");
    addFlag(leaf7_ebx & (1U << 5),  "avx2");
    addFlag(leaf7_ebx & (1U << 8),  "bmi2");
    *fp = '\0';

    // Allocate output: ~350 bytes per CPU entry
    uint32_t perCpu = 512;
    uint32_t bufSize = cpuCount * perCpu;
    auto* buf = static_cast<char*>(kmalloc(bufSize));
    if (!buf) return nullptr;

    uint32_t n = 0;
    for (uint32_t i = 0; i < cpuCount && n < bufSize - perCpu; i++) {
        n += ProcFmt(buf + n, bufSize - n,
            "processor\t: %lu\n"
            "vendor_id\t: %s\n"
            "cpu family\t: %lu\n"
            "model\t\t: %lu\n"
            "stepping\t: %lu\n"
            "cpu MHz\t\t: 3000.000\n"
            "physical id\t: 0\n"
            "siblings\t: %lu\n"
            "core id\t\t: %lu\n"
            "cpu cores\t: %lu\n"
            "flags\t\t: %s\n"
            "bogomips\t: 6000.00\n"
            "clflush size\t: 64\n"
            "cache_alignment\t: 64\n"
            "address sizes\t: 48 bits physical, 48 bits virtual\n\n",
            (uint64_t)i, vendor, (uint64_t)family, (uint64_t)model,
            (uint64_t)stepping, (uint64_t)cpuCount, (uint64_t)i,
            (uint64_t)cpuCount, flags);
    }

    return MakeProcVnode(buf, n);
}

// /proc/[pid]/stat — single-line process stat
static Vnode* GenPidStat(const ProcessSnapshot& proc)
{
    auto* buf = static_cast<char*>(kmalloc(512));
    if (!buf) return nullptr;

    // Format: pid (name) state ppid pgid sid tty_nr tpgid flags
    //         minflt cminflt majflt cmajflt utime stime cutime cstime
    //         priority nice num_threads itrealvalue starttime vsize rss ...
    uint64_t vsize = proc.programBreak > 0 ? proc.programBreak : 0;
    uint64_t rss = (proc.stackTop - proc.stackBase) / 4096;  // rough RSS in pages

    // Convert LAPIC ticks (~1ms each) to Linux clock ticks (HZ=100, 10ms each)
    uint64_t utime = proc.userTicks / 10;
    uint64_t stime = proc.sysTicks / 10;

    uint32_t n = ProcFmt(buf, 512,
        "%u (%s) %c %u %u %u 0 -1 0 "
        "0 0 0 0 %lu %lu 0 0 "
        "%d %d %u 0 0 %lu %lu "
        "0 0 0 0 0 0 0 0 0 0 0 0 0 0 %d %u %u "
        "0 0 0 0 0 0 0 0 0 0 0\n",
        proc.viewTid ? proc.viewTid : proc.pid, proc.name, StateChar(proc.state),
        proc.viewTid ? proc.viewParent : proc.parentPid,
        proc.viewTid ? proc.viewGroup : proc.pgid,
        proc.viewTid ? proc.viewSession : proc.sid,
        utime, stime, proc.realtimePriority ? -1 - int(proc.realtimePriority) : 20 + int(proc.nice),
        int(proc.nice), proc.threadCount, vsize, rss, proc.runningOnCpu < 0 ? 0 : proc.runningOnCpu,
        unsigned(proc.realtimePriority), unsigned(proc.schedulingPolicy));

    return MakeProcVnode(buf, n);
}

// /proc/[pid]/status — human-readable
static Vnode* GenPidStatus(const ProcessSnapshot& proc)
{
    auto* buf = static_cast<char*>(kmalloc(ProcStatusCapacity));
    if (!buf) return nullptr;

    uint32_t n = ProcFmt(buf, ProcStatusCapacity,
        "Name:\t%s\n"
        "State:\t%s (%s)\n"
        "Tgid:\t%u\n"
        "Pid:\t%u\n"
        "BrookIncarnation:\t%lu\n"
        "PPid:\t%u\n"
        "Pgid:\t%u\n"
        "Sid:\t%u\n"
        "Uid:\t%u\t%u\t%u\t%u\n"
        "Gid:\t%u\t%u\t%u\t%u\n"
        "Threads:\t%u\n"
        "NoNewPrivs:\t%u\n"
        "Seccomp:\t%u\n",
        proc.name,
        StateStr(proc.state), proc.name,
        proc.viewTid ? proc.viewTgid : proc.tgid,
        proc.viewTid ? proc.viewTid : proc.pid,
        proc.incarnation,
        proc.viewTid ? proc.viewParent : proc.parentPid,
        proc.viewTid ? proc.viewGroup : proc.pgid,
        proc.viewTid ? proc.viewSession : proc.sid,
        ProcessReportId(ProcessCurrent(),false,proc.uid),ProcessReportId(ProcessCurrent(),false,proc.euid),
        ProcessReportId(ProcessCurrent(),false,proc.suid),ProcessReportId(ProcessCurrent(),false,proc.euid),
        ProcessReportId(ProcessCurrent(),true,proc.gid),ProcessReportId(ProcessCurrent(),true,proc.egid),
        ProcessReportId(ProcessCurrent(),true,proc.sgid),ProcessReportId(ProcessCurrent(),true,proc.egid),
        proc.threadCount, unsigned(proc.noNewPrivs), proc.seccompFiltered ? 2u : 0u);

    // Linux starts this list at the PID namespace of the proc mount.
    n += ProcFmt(buf + n, ProcStatusCapacity - n, "NSpid:");
    for (unsigned i = 0; i < proc.namespaceTidCount; ++i)
        n += ProcFmt(buf + n, ProcStatusCapacity - n, "\t%u", proc.namespaceTids[i]);
    n += ProcFmt(buf + n, ProcStatusCapacity - n, "\n");

    auto* node = MakeProcVnode(buf, n);
    if (node) {
        auto* status = static_cast<ProcPriv*>(node->priv);
        status->pid = proc.pid;
        status->incarnation = proc.incarnation;
        KMutexInit(&status->residentStatusLock);
        status->residentStatusPending = true;
    }
    return node;
}

static_assert(ProcFd::Pipe==int(FdType::Pipe) && ProcFd::Socket==int(FdType::Socket) &&
              ProcFd::UnixSocket==int(FdType::UnixSocket) && ProcFd::EventFd==int(FdType::EventFd) &&
              ProcFd::TimerFd==int(FdType::TimerFd) && ProcFd::SignalFd==int(FdType::SignalFd) &&
              ProcFd::DevTty==int(FdType::DevTty) && ProcFd::DevKeyboard==int(FdType::DevKeyboard) &&
              ProcFd::DevDsp==int(FdType::DevDsp) && ProcFd::DevKlog==int(FdType::DevKlog) &&
              ProcFd::EpollFd==int(FdType::EpollFd) && ProcFd::DevDri==int(FdType::DevDri) &&
              ProcFd::DrmPrime==int(FdType::DrmPrime) && ProcFd::SyncFile==int(FdType::SyncFile) &&
              ProcFd::DevIntelDri==int(FdType::DevIntelDri) && ProcFd::IntelPrime==int(FdType::IntelPrime) &&
              ProcFd::IntelSyncObj==int(FdType::IntelSyncObj) && ProcFd::Vnode==int(FdType::Vnode) &&
              ProcFd::BlockDevice==int(FdType::BlockDevice) && ProcFd::NetlinkSocket==int(FdType::NetlinkSocket),
              "proc_wait_info.h FdType mirror");


void ProcDescribeWait(const ProcessSnapshot& snap, ProcWaitDescription* out)
{
    *out = {};
    out->fd = -1; out->fdType = -1;
    const bool blocked = snap.state == ProcessState::Blocked;
    if (blocked) {
        for (uint32_t i = 0; i < ProcWaitSiteDepth && snap.blockSites[i]; ++i) {
            const char* name = nullptr; uint64_t offset = 0;
            char* dst = out->sites[out->siteCount];
            if (KsymFindByAddr(snap.blockSites[i], &name, &offset) && name) {
                uint32_t n = ProcWaitShortSymbol(name, dst, sizeof(out->sites[0]));
                if (offset <= 0xffffffffULL && n + 12 < sizeof(out->sites[0])) {
                    dst[n++] = '+'; dst[n++] = '0'; dst[n++] = 'x';
                    char* end = U64ToHex(dst + n, offset); *end = 0;
                }
            } else {
                dst[0] = '0'; dst[1] = 'x'; char* end = U64ToHex(dst + 2, snap.blockSites[i]); *end = 0;
            }
            ++out->siteCount;
        }
        const uint64_t now = ApicTickCount();
        if (snap.blockedSinceMs && now >= snap.blockedSinceMs) out->blockedForMs = now - snap.blockedSinceMs;
    }
    if (!snap.kernelThread && ProcWaitSyscallUsesFd(snap.syscallNr) && snap.syscallArgs[0] < FD_TABLE_MAX) {
        out->fd = static_cast<int>(snap.syscallArgs[0]);
        FdSnapshot fd{};
        if (SchedulerGetFdInfo(snap.pid, out->fd, &fd, snap.incarnation)) out->fdType = fd.type;
    }
    out->kind = ProcWaitKind(blocked, snap.state == ProcessState::Stopped, snap.kernelThread,
                             snap.syscallNr, out->fdType, snap.blockedOnRwLock,
                             out->siteCount ? out->sites[0] : nullptr);
}

// /proc/[pid]/syscall — Linux format: "nr args.. sp pc", or "running".
static Vnode* GenPidSyscall(const ProcessSnapshot& proc)
{
    auto* buf = static_cast<char*>(kmalloc(256));
    if (!buf) return nullptr;
    // Inside a syscall, running or blocked, per the entry stamp; otherwise
    // the task is in user mode and its live user registers are unknown here.
    const bool running = proc.kernelThread || !ThreadDiagIsInSyscall(proc.syscallEntryMs);
    uint32_t n = ProcFormatSyscall(buf, 256, running, proc.syscallNr, proc.syscallArgs,
                                   proc.syscallSp, proc.syscallPc);
    return MakeProcVnode(buf, n);
}

// /proc/[pid]/wchan — wait kind ("futex", "pipe", "gpu-wait", ... or "0"
// when running, as Linux prints) followed by the innermost kernel wait site.
static Vnode* GenPidWchan(const ProcessSnapshot& proc)
{
    auto* buf = static_cast<char*>(kmalloc(128));
    if (!buf) return nullptr;
    ProcWaitDescription wait;
    ProcDescribeWait(proc, &wait);
    uint32_t n;
    if (proc.state != ProcessState::Blocked && proc.state != ProcessState::Stopped)
        n = ProcFmt(buf, 128, "0");
    else if (wait.siteCount)
        n = ProcFmt(buf, 128, "%s %s", wait.kind, wait.sites[0]);
    else
        n = ProcFmt(buf, 128, "%s", wait.kind);
    return MakeProcVnode(buf, n);
}

// ---- Per-thread names and syscall histogram (thread_diag.h) ----

// Linux reports the per-thread comm in stat field 2 and status Name:.
static void ProcApplyComm(ProcessSnapshot& view)
{
    if (!view.comm[0]) return;
    char comm[ThreadDiagCommLen];
    ThreadDiagComm(view.comm, view.name, comm);
    for (uint32_t i = 0; i < sizeof(view.name); ++i) view.name[i] = i < sizeof(comm) ? comm[i] : 0;
}
static Vnode* GenPidStatComm(const ProcessSnapshot& proc)
{ ProcessSnapshot view = proc; ProcApplyComm(view); return GenPidStat(view); }
static Vnode* GenPidStatusComm(const ProcessSnapshot& proc)
{ ProcessSnapshot view = proc; ProcApplyComm(view); return GenPidStatus(view); }

// Copy at most `capacity` bytes of a procfs write from a user or kernel buffer.
static uint32_t ProcCopyWrite(void* out, const void* data, uint64_t length, uint32_t capacity)
{
    const uint32_t n = length < capacity ? static_cast<uint32_t>(length) : capacity;
    const uint64_t address = reinterpret_cast<uint64_t>(data);
    if (address < 0x0000800000000000ULL) return static_cast<uint32_t>(CopyFromUserBytes(out, address, n));
    memcpy(out, data, n);
    return n;
}

// Live task named by an open procfs file, or null when it is gone.
static Process* ProcTaskReference(const ProcPriv* pp)
{
    Process* target = pp ? SchedulerFindProcessReference(pp->pid) : nullptr;
    if (target && (target->incarnation != pp->incarnation || target->state == ProcessState::Terminated)) {
        ProcessUnref(target); return nullptr;
    }
    return target;
}

static int ProcWritableStat(Vnode* vn, VnodeStat* st)
{
    const int result = ProcFileStat(vn, st);
    st->mode = 0100644;
    return result;
}

// comm write: as Linux comm_write, only a task of the caller's thread group.
static int ProcCommWrite(Vnode* vn, const void* data, uint64_t length, uint64_t* offset)
{
    char raw[ThreadDiagCommLen] = {};
    const uint32_t copied = ProcCopyWrite(raw, data, length, ThreadDiagCommLen - 1);
    if (length && !copied) return -14;
    Process* caller = ProcessCurrent();
    Process* target = ProcTaskReference(static_cast<ProcPriv*>(vn->priv));
    if (!target) return -3;
    int result = static_cast<int>(length);
    if (!caller || caller->tgid != target->tgid) result = -22;
    else {
        char comm[ThreadDiagCommLen];
        ThreadDiagCommFromWrite(raw, copied, comm);
        for (uint32_t i = 0; i < ThreadDiagCommLen; ++i) target->comm[i] = comm[i];
    }
    ProcessUnref(target);
    if (result > 0) *offset += static_cast<uint64_t>(result);
    return result;
}

// brook_syscalls write: any write resets the task's histogram (owner or root).
static int ProcSyscallCountsWrite(Vnode* vn, const void*, uint64_t length, uint64_t* offset)
{
    Process* caller = ProcessCurrent();
    Process* target = ProcTaskReference(static_cast<ProcPriv*>(vn->priv));
    if (!target) return -3;
    int result = static_cast<int>(length ? length : 1);
    if (!caller || (caller->euid && caller->euid != target->euid)) result = -13;
    else {
        for (uint32_t i = 0; i < ThreadDiagSyscallSlots; ++i)
            __atomic_store_n(&target->syscallCounts[i], 0u, __ATOMIC_RELAXED);
        __atomic_store_n(&target->syscallCountsResetMs, ApicTickCount(), __ATOMIC_RELAXED);
    }
    ProcessUnref(target);
    if (result > 0) *offset += length;
    return result;
}

// O_TRUNC (shell redirection) is accepted and ignored, as on Linux.
static int ProcIgnoreTruncate(Vnode*, uint64_t) { return 0; }
static VnodeOps g_procCommOps = {
    ProcFileOpen, ProcFileRead, ProcCommWrite, nullptr, ProcFileClose, ProcWritableStat, nullptr,
    nullptr, nullptr, ProcIgnoreTruncate
};
static VnodeOps g_procSyscallCountsOps = {
    ProcFileOpen, ProcFileRead, ProcSyscallCountsWrite, nullptr, ProcFileClose, ProcWritableStat, nullptr,
    nullptr, nullptr, ProcIgnoreTruncate
};

static Vnode* ProcTaskFile(char* buf, uint32_t n, VnodeOps* ops, const ProcessSnapshot& proc)
{
    Vnode* node = MakeProcVnode(buf, n, false, ops);
    if (node) {
        auto* pp = static_cast<ProcPriv*>(node->priv);
        pp->pid = proc.pid; pp->tgid = proc.tgid;
        pp->incarnation = proc.incarnation; pp->groupIncarnation = proc.groupIncarnation;
    }
    return node;
}

// /proc/[pid]/comm and /proc/[pid]/task/[tid]/comm: the 15-character comm.
static Vnode* GenPidComm(const ProcessSnapshot& proc)
{
    auto* buf = static_cast<char*>(kmalloc(32));
    if (!buf) return nullptr;
    char comm[ThreadDiagCommLen];
    ThreadDiagComm(proc.comm, proc.name, comm);
    const uint32_t n = ProcFmt(buf, 32, "%s\n", comm);
    return ProcTaskFile(buf, n, &g_procCommOps, proc);
}

// /proc/[pid]/task/[tid]/brook_syscalls (Brook): "nr count name" by count.
static Vnode* GenPidSyscallCounts(const ProcessSnapshot& proc)
{
    constexpr uint32_t Capacity = 16 * 1024;
    auto* counts = static_cast<uint32_t*>(kmalloc(sizeof(uint32_t) * ThreadDiagSyscallSlots));
    auto* buf = static_cast<char*>(kmalloc(Capacity));
    if (!counts || !buf) { kfree(counts); kfree(buf); return nullptr; }
    uint64_t resetMs = 0;
    if (Process* target = SchedulerFindProcessReference(proc.pid)) {
        if (target->incarnation == proc.incarnation) {
            for (uint32_t i = 0; i < ThreadDiagSyscallSlots; ++i)
                counts[i] = __atomic_load_n(&target->syscallCounts[i], __ATOMIC_RELAXED);
            resetMs = __atomic_load_n(&target->syscallCountsResetMs, __ATOMIC_RELAXED);
        } else memset(counts, 0, sizeof(uint32_t) * ThreadDiagSyscallSlots);
        ProcessUnref(target);
    } else memset(counts, 0, sizeof(uint32_t) * ThreadDiagSyscallSlots);
    const uint64_t now = ApicTickCount();
    const bool inside = ThreadDiagIsInSyscall(proc.syscallEntryMs);
    const uint32_t n = ThreadDiagFormatHistogram(counts, now > resetMs ? now - resetMs : 0,
        inside ? proc.syscallNr : ~uint64_t{0}, ThreadDiagElapsedMs(proc.syscallEntryMs, now),
        [](uint64_t nr) { return SyscallNameOrNull(nr); }, buf, Capacity);
    kfree(counts);
    return ProcTaskFile(buf, n, &g_procSyscallCountsOps, proc);
}

// Open-time snapshot of the retained process group. Existing ptrace-read
// permission covers the counter; no file names or contents are included.
static Vnode* OpenPidLogicalFileIo(const ProcessSnapshot& proc, int* error)
{
    *error = -19;
    if (!VfsLogicalWriteAccountingEnabled()) return nullptr;
    *error = -2;
    Process* leader = SchedulerFindProcessReference(proc.tgid);
    if (!leader) return nullptr;
    const bool sameGroup = !leader->isThread && !leader->isKernelThread &&
        leader->incarnation == proc.groupIncarnation;
    const bool admitted = sameGroup && ProcessCanPtraceRead(ProcessCurrent(), leader);
    const uint64_t ext2 = admitted ? __atomic_load_n(&leader->ext2LogicalWriteBytes, __ATOMIC_RELAXED) : 0;
    const uint64_t other = admitted ? __atomic_load_n(&leader->otherLogicalWriteBytes, __ATOMIC_RELAXED) : 0;
    ProcessUnref(leader);
    if (!admitted) { *error = sameGroup ? -13 : -2; return nullptr; }

    *error = -12;
    constexpr uint32_t capacity = 248;
    auto* buf = static_cast<char*>(kmalloc(capacity));
    if (!buf) return nullptr;
    const uint32_t n = ProcFmt(buf, capacity,
        "version 1\ntgid %u\ngroup_incarnation %lu\n"
        "scope regular-vfs:ext2,fatfs,tmpfs\n"
        "logical_file_bytes %lu\nlogical_ext2_bytes %lu\n",
        proc.viewTid ? proc.viewTgid : proc.tgid, proc.groupIncarnation, ext2 + other, ext2);
    Vnode* node = MakeProcVnode(buf, n);
    if (node) *error = 0;
    return node;
}

static Vnode* GenPidLogicalFileIo(const ProcessSnapshot& proc)
{
    int error;
    return OpenPidLogicalFileIo(proc, &error);
}

// /proc/[pid]/futex (Brook) — queued futex/futex_waitv nodes of the task or
// its thread group: tid, wait kind, user VA, expected and current word value
// and the hash key (private TGID/VA, memfd inode/offset or file object/offset).
static Vnode* GenPidFutex(const ProcessSnapshot& proc)
{
    constexpr uint32_t Rows = 48, Capacity = 96 * Rows + 64;
    FutexTaskSnapshot local[Rows];
    const uint32_t total = FutexSnapshotTask(proc.pid, local, Rows);
    auto* buf = static_cast<char*>(kmalloc(Capacity));
    if (!buf) return nullptr;
    uint32_t n = 0;
    for (uint32_t i = 0; i < total && i < Rows; ++i) {
        const auto& e = local[i];
        const char* domain = !(e.owner >> 63) ? "private" : ((e.owner >> 62) & 1) ? "file" : "memfd";
        n += ProcFmt(buf + n, Capacity - n, "tid=%u %s va=0x%lx expected=%u current=%u key=%s:%lu+0x%lx\n",
                     e.tid, e.multi ? "waitv" : "wait", e.userAddress, e.expected, e.current, domain,
                     (unsigned long)(e.owner & ((uint64_t{1} << 62) - 1)), e.key);
    }
    if (total > Rows) n += ProcFmt(buf + n, Capacity - n, "... %u more\n", total - Rows);
    return MakeProcVnode(buf, n);
}

// /proc/[pid]/shmframes (Brook) — shared file/memfd mappings with per-page
// frame tags; compare tags across processes for one key + offset.
static Vnode* GenPidShmFrames(const ProcessSnapshot& proc)
{
    constexpr uint32_t Capacity = 32 * 1024;
    auto* buf = static_cast<char*>(kmalloc(Capacity));
    if (!buf) return nullptr;
    const uint32_t n = FutexDescribeSharedMappings(proc.pid, proc.incarnation, buf, Capacity);
    return MakeProcVnode(buf, n);
}

// /proc/[pid]/cmdline — live NUL-separated arguments, tied to PID incarnation.
// /proc/[pid]/environ: the exec environment (NUL-separated), for root or the same uid
// (waylandd reads BROOK_WAYLAND_NATIVE_SCALE from Wayland clients).
static Vnode* GenPidEnviron(const ProcessSnapshot& proc)
{
    auto* node=MakeProcVnode(nullptr,0);
    if (node) {
        auto* pp=static_cast<ProcPriv*>(node->priv);
        pp->commandLine=true;pp->environment=true;pp->ownerUid=proc.euid;pp->pid=proc.pid;pp->incarnation=proc.incarnation;
    }
    return node;
}
static Vnode* GenPidCmdline(const ProcessSnapshot& proc)
{
    auto* node=MakeProcVnode(nullptr,0);
    if (node) {
        auto* pp=static_cast<ProcPriv*>(node->priv);
        pp->commandLine=true;pp->pid=proc.pid;pp->incarnation=proc.incarnation;
    }
    return node;
}

// /proc/[pid]/auxv publishes the original native ELF64 auxv. It does not
// reconstruct the vector from the target's writable user stack.
static Vnode* OpenPidAuxv(const ProcessSnapshot& proc, int flags, int* error)
{
    if (flags & ~VFS_O_METADATA) { *error=-13;return nullptr; }
    uint64_t identity = 0;
    if (!(flags & VFS_O_METADATA)) {
        auto* reader = ProcessCurrent();
        KernelOperationGuard operation(reader);
        ProcAuxvTarget target;
        if ((*error = target.acquire(proc.pid,proc.incarnation))) return nullptr;
        if (target.image) {
            // The retained proc backend delegates the normal file-mode
            // check to this opener before the ptrace-read check.
            if (ProcessCheckFileAccess(reader,proc.euid,proc.egid,0100400,4) ||
                !ProcessCanReadAuxv(reader,target.task,target.image)) {
                *error=-13;return nullptr;
            }
            identity = target.image->identity;
        }
    }
    auto* node = MakeProcVnode(nullptr,0);
    if (!node) { *error=-12;return nullptr; }
    auto* file = static_cast<ProcPriv*>(node->priv);
    file->auxiliaryVector = true;
    file->pid = proc.pid;
    file->incarnation = proc.incarnation;
    file->auxvImageIdentity = identity;
    return node;
}

// /proc/[pid]/statm — memory usage in pages
// Format: size resident shared text lib data dt
static Vnode* GenPidStatm(const ProcessSnapshot& proc)
{
    auto* buf = static_cast<char*>(kmalloc(128));
    if (!buf) return nullptr;

    uint64_t size = proc.programBreak > 0 ? proc.programBreak / 4096 : 0;
    uint64_t resident = (proc.stackTop - proc.stackBase) / 4096;

    uint32_t n = ProcFmt(buf, 128, "%lu %lu 0 0 0 %lu 0\n",
        size, resident, resident);

    return MakeProcVnode(buf, n);
}

// /proc/[pid]/maps — Linux-style VM map from the address space's mapping
// table: "start-end perms offset dev inode path", one line per range, in
// address order. File mappings carry their opening path and file offset, the
// executable and the interpreter (kernel-loaded Image ranges) their paths, so
// profiler RIPs can be attributed to a library. glibc's pthread_getattr_np()
// reads the [stack] line for the initial thread's stack.
// Linux requires PTRACE_MODE_READ; here root or the same uid see the table,
// anyone else only the legacy [heap]/[stack] summary.
static constexpr uint64_t ProcMapsInterpBase = 0x7F0000000000ULL; // process.cpp INTERP_LOAD_BASE
static constexpr uint64_t ProcMapsMaxBytes = 4u << 20;

static char* ProcMapsPad(char* p, char* lineStart, uint32_t column)
{
    *p++ = ' ';
    while (static_cast<uint32_t>(p - lineStart) < column) *p++ = ' ';
    return p;
}

static char* ProcMapsLine(char* p, uint64_t begin, uint64_t end, uint32_t protection, bool shared,
                          uint64_t offset, uint64_t inode, const char* name)
{
    char* line = p;
    p = U64ToHex(p, begin);
    *p++ = '-';
    p = U64ToHex(p, end);
    *p++ = ' ';
    *p++ = (protection & 1) ? 'r' : '-';
    *p++ = (protection & 2) ? 'w' : '-';
    *p++ = (protection & 4) ? 'x' : '-';
    *p++ = shared ? 's' : 'p';
    *p++ = ' ';
    char hex[17];
    char* h = U64ToHex(hex, offset);
    for (long pad = 8 - (h - hex); pad > 0; --pad) *p++ = '0';
    for (char* c = hex; c < h; ++c) *p++ = *c;
    p = AppendStr(p, " 00:00 ");
    p = AppendU64(p, inode);
    if (name && *name) {
        p = ProcMapsPad(p, line, 73);
        p = AppendStr(p, name);
    }
    *p++ = '\n';
    return p;
}

static Vnode* GenPidMapsLegacy(const ProcessSnapshot& proc)
{
    auto* buf = static_cast<char*>(kmalloc(512));
    if (!buf) return nullptr;
    char* p = buf;
    if (proc.programBreak > 0)
    {
        // The heap starts at the end of loaded ELF segments; approximate it.
        uint64_t heapEnd = proc.programBreak;
        uint64_t heapStart = heapEnd > (64 * 1024) ? heapEnd - (64 * 1024) : 0x400000;
        p = ProcMapsLine(p, heapStart, heapEnd, 3, false, 0, 0, "[heap]");
    }
    p = ProcMapsLine(p, proc.stackBase, USER_STACK_TOP, 3, false, 0, 0, "[stack]");
    *p = '\0';
    return MakeProcVnode(buf, static_cast<uint32_t>(p - buf));
}

static Vnode* GenPidMaps(const ProcessSnapshot& proc)
{
    Process* reader = ProcessCurrent();
    if (!reader || (reader->euid && reader->euid != proc.euid)) return GenPidMapsLegacy(proc);
    // Image names: the executable span and the interpreter's fixed base.
    uint64_t imageBase = 0, imageSize = 0;
    char* interp = static_cast<char*>(kmalloc(PathMax));
    if (!interp) return nullptr;
    interp[0] = '\0';
    if (Process* live = SchedulerFindProcessReference(proc.pid)) {
        if (live->incarnation == proc.incarnation) {
            imageBase = live->elf.baseAddress;
            imageSize = live->elf.allocatedSize;
            uint32_t n = 0;
            while (n + 1 < PathMax && live->elf.interpPath[n]) { interp[n] = live->elf.interpPath[n]; ++n; }
            interp[n] = '\0';
        }
        ProcessUnref(live);
    }
    bool exists = false;
    auto* space = SchedulerReferenceProcessAddressSpace(proc.pid, proc.incarnation, &exists);
    if (!space) { kfree(interp); return GenPidMapsLegacy(proc); }
    const char* exe = proc.exePath[0] ? proc.exePath : proc.name;
    auto nameOf = [&](const MappingRange& r, uint64_t* offset, uint64_t* inode) -> const char* {
        *offset = r.offset; *inode = 0;
        switch (r.kind) {
        case MappingKind::File: case MappingKind::MemFd: case MappingKind::Device:
            if (r.backing && r.backing->fileVnode) {
                *inode = r.backing->fileVnode->cacheId;
                if (r.backing->fileVnode->directoryPath) return r.backing->fileVnode->directoryPath;
            }
            return r.kind == MappingKind::MemFd ? "/memfd: (deleted)" : nullptr;
        case MappingKind::Image:
            if (imageSize && r.begin >= imageBase && r.begin - imageBase < imageSize) {
                *offset = r.begin - imageBase; return exe;
            }
            if (interp[0] && r.begin >= ProcMapsInterpBase) {
                *offset = r.begin - ProcMapsInterpBase; return interp;
            }
            return nullptr;
        case MappingKind::Stack: return "[stack]";
        case MappingKind::Heap: return "[heap]";
        default: return nullptr;
        }
    };
    // Size under the lock, allocate outside it, then fill (bounded) under it.
    auto measure = [&]() -> uint64_t {
        uint64_t bytes = 256;
        KRwLockReadLock(&space->mutation);
        for (const auto* node = space->ranges.head; node; node = node->next) {
            uint64_t offset, inode;
            const char* name = nameOf(node->range, &offset, &inode);
            bytes += 112 + (name ? strlen(name) : 0);
            if (bytes > ProcMapsMaxBytes) break;
        }
        KRwLockReadUnlock(&space->mutation);
        return bytes + 4096; // ranges added before the fill pass
    };
    uint64_t capacity = measure();
    if (capacity > ProcMapsMaxBytes) capacity = ProcMapsMaxBytes;
    auto* buf = static_cast<char*>(kmalloc(capacity));
    if (!buf) { AddressSpaceUnref(space); kfree(interp); return nullptr; }
    char* p = buf;
    bool stackSeen = false;
    KRwLockReadLock(&space->mutation);
    for (const auto* node = space->ranges.head; node; node = node->next) {
        const auto& r = node->range;
        uint64_t offset, inode;
        const char* name = nameOf(r, &offset, &inode);
        const uint64_t need = 112 + (name ? strlen(name) : 0);
        if (static_cast<uint64_t>(p - buf) + need + 1 > capacity) break;
        stackSeen |= r.kind == MappingKind::Stack;
        p = ProcMapsLine(p, r.begin, r.end, r.protection, r.sharing == MappingSharing::Shared,
                         offset, inode, name);
    }
    KRwLockReadUnlock(&space->mutation);
    AddressSpaceUnref(space);
    kfree(interp);
    // The initial thread's stack is reported as before if no Stack range names it.
    if (!stackSeen && proc.stackBase && static_cast<uint64_t>(p - buf) + 113 < capacity)
        p = ProcMapsLine(p, proc.stackBase, USER_STACK_TOP, 3, false, 0, 0, "[stack]");
    *p = '\0';
    return MakeProcVnode(buf, static_cast<uint32_t>(p - buf));
}

static int ProcReadExecutableName(const ProcessSnapshot& snapshot,char* out,uint32_t capacity)
{
    Process* live=SchedulerFindProcessReference(snapshot.pid);
    if(!live)return -2;
    int result=-2;
    if(live->incarnation==snapshot.incarnation) {
        const uint32_t bytes=PathLength(live->exePath);
        if(bytes>=capacity)result=-36;
        else {
            memcpy(out,live->exePath,bytes);
            out[bytes]=0;
            result=bytes;
        }
    }
    ProcessUnref(live);
    return result;
}

// /proc/[pid]/exe — symlink-like content: the executable path
static Vnode* GenPidExe(const ProcessSnapshot& proc)
{
    PathBuffer name(PathMax+1);
    if(!name.allocate())return nullptr;
    const int length=ProcReadExecutableName(proc,name,PathMax);
    if(length<=0)return nullptr;
    auto* buf=static_cast<char*>(kmalloc(length+2));
    if(!buf)return nullptr;
    memcpy(buf,name,length);
    buf[length]='\n';
    buf[length+1]=0;
    return MakeProcVnode(buf,length+1);
}

// /proc/[pid]/cwd — current working directory
static Vnode* GenPidCwd(const ProcessSnapshot& proc)
{
    Process* live=SchedulerFindProcessReference(proc.pid);
    if(!live)return nullptr;
    PathBuffer cwd;
    if(!cwd.allocate()){ProcessUnref(live);return nullptr;}
    int error=live->incarnation==proc.incarnation?ProcessFsGetcwdFromVfsCallback(live,cwd,cwd.capacity()):-2;
    ProcessUnref(live);
    if(error)return nullptr;
    uint32_t len=ProcStrLen(cwd);
    auto* buf=static_cast<char*>(kmalloc(len+2));
    if(!buf)return nullptr;
    ProcStrCopy(buf,cwd,len+1);
    buf[len] = '\n';
    return MakeProcVnode(buf, len + 1);
}

// Proc magic targets are capabilities, not names. Export only inside the
// caller's thread group until a cross-process inspection policy is available.
static int ProcAcquireFsTarget(uint16_t pid,uint64_t incarnation,uint16_t tgid,uint64_t group,FsSnapshot* out)
{
    *out={};Process* self=ProcessCurrent();ProcessSnapshot caller{};
    if(!self || !SchedulerSnapshotProcess(self->pid,&caller) || caller.tgid!=tgid ||
       caller.groupIncarnation!=group)return -13;
    Process* live=SchedulerFindProcessReference(pid);if(!live)return -2;
    int error=live->incarnation==incarnation && live->tgid==tgid &&
              (live->isThread?live->leaderIncarnation:live->incarnation)==group?ProcessFsSnapshot(live,out):-2;
    ProcessUnref(live);return error;
}
// A session broker can open a dumpable same-credential peer's root to
// identify that peer. Only callers with the initial filesystem root and
// PID view may do this, including when they can see another /proc mount.
// Keep the other magic links scoped to the original thread-group policy.
static int ProcAcquirePeerRoot(uint16_t pid,uint64_t incarnation,FsSnapshot* out)
{
    auto* self = ProcessCurrent();
    if (!self || ProcessPidView(self)) return -13;
    FsSnapshot caller{};
    int error = ProcessFsSnapshot(self,&caller);
    const bool hostRoot = !error && VfsPathIsInitialRootFromCallback(caller.root);
    FsSnapshotRelease(&caller);
    if (!hostRoot) return -13;
    auto* target = SchedulerFindProcessReference(pid);
    if (!target) return -2;
    bool exists = false;
    auto* space = SchedulerReferenceProcessAddressSpace(pid,incarnation,&exists);
    error = -2;
    if (target->incarnation == incarnation && space) {
        error = -13;
        if (ProcessCanInspectPeerRoot(self,target) &&
            __atomic_load_n(&space->dumpable,__ATOMIC_ACQUIRE)) {
            error = ProcessFsSnapshot(target,out);
            if (!error) {
                auto* current = SchedulerReferenceProcessAddressSpace(pid,incarnation,&exists);
                const bool valid = current == space &&
                    __atomic_load_n(&space->dumpable,__ATOMIC_ACQUIRE) &&
                    ProcessCanInspectPeerRoot(self,target);
                AddressSpaceUnref(current);
                if (!valid) {
                    FsSnapshotRelease(out);
                    error = -13;
                }
            }
        }
    }
    AddressSpaceUnref(space);
    ProcessUnref(target);
    return error;
}
// Legacy proc content generation is reporting only; normal following uses the
// retained magic-link target below. Called within a VFS namespace transaction.
static Vnode* GenPidRoot(const ProcessSnapshot& proc)
{
    FsSnapshot fs{};int error=ProcAcquireFsTarget(proc.pid,proc.incarnation,proc.tgid,proc.groupIncarnation,&fs);
    PathBuffer root;
    if(!error && !root.allocate())error=-12;
    if(!error)error=VfsPathDirectoryPathFromCallback(fs.root,root,root.capacity());
    FsSnapshotRelease(&fs);if(error)return nullptr;
    uint32_t length=ProcStrLen(root);auto* buffer=static_cast<char*>(kmalloc(length+2));
    if(!buffer)return nullptr;
    memcpy(buffer,root,length);buffer[length]='\n';buffer[length+1]=0;
    return MakeProcVnode(buffer,length+1);
}

// Per-task mount graph reporting uses the same restricted target policy as
// retained proc-root handles. No backend callbacks or nested VFS transaction.
static Vnode* GenPidMountInfo(const ProcessSnapshot& proc)
{
    // Read before the table: a change after this point is reported by poll.
    const uint64_t generation=VfsMountTableGeneration();
    VfsMountInfo* rows=nullptr;uint32_t count=0;int error=-11;
    for(unsigned attempt=0;attempt<4 && error==-11;++attempt) {
        FsSnapshot fs{};error=ProcAcquireFsTarget(proc.pid,proc.incarnation,proc.tgid,proc.groupIncarnation,&fs);
        if(!error)error=VfsMountNamespaceInfo(fs.mountNamespace,fs.root,&rows,&count);
        FsSnapshotRelease(&fs);
    }
    if(error)return nullptr;
    // Four-byte escaping is worst case for every cached path and type field.
    constexpr uint32_t PerRow=4*(sizeof(VfsMountInfo::root)+sizeof(VfsMountInfo::mountPoint)+2*sizeof(VfsMountInfo::fsType))+128;
    if(count>(~uint32_t{0}-1)/PerRow) {VfsMountInfoFree(rows);return nullptr;}
    uint32_t capacity=count*PerRow+1;
    auto* buffer=static_cast<char*>(kmalloc(capacity));
    if(!buffer) {VfsMountInfoFree(rows);return nullptr;}
    uint32_t bytes=0;error=FormatMountInfo(rows,count,buffer,capacity,&bytes);VfsMountInfoFree(rows);
    if(error) {kfree(buffer);return nullptr;}
    return MakeMountWatchVnode(buffer,bytes,generation);
}

// /proc/[pid]/cgroup — every task is in the cgroup v2 root.
static Vnode* GenPidCgroup(const ProcessSnapshot& /*proc*/)
{
    constexpr uint32_t bytes = sizeof(ProcCgroupText) - 1;
    auto* buf = static_cast<char*>(kmalloc(bytes + 1));
    if (!buf) return nullptr;
    memcpy(buf, ProcCgroupText, bytes + 1);
    return MakeProcVnode(buf, bytes);
}

// /proc/[pid]/limits — resource limits (Linux-compatible format)
static Vnode* GenPidLimits(const ProcessSnapshot& /*proc*/)
{
    auto* buf = static_cast<char*>(kmalloc(1024));
    if (!buf) return nullptr;

    char* p = buf;
    p = AppendStr(p, "Limit                     Soft Limit           Hard Limit           Units     \n");
    p = AppendStr(p, "Max open files            ");
    p = AppendU64(p, MAX_FDS);
    p = AppendStr(p, "                  ");
    p = AppendU64(p, MAX_FDS);
    p = AppendStr(p, "                  files     \n");
    p = AppendStr(p, "Max stack size            ");
    p = AppendU64(p, USER_STACK_SIZE);
    p = AppendStr(p, "             ");
    p = AppendU64(p, USER_STACK_SIZE);
    p = AppendStr(p, "             bytes     \n");
    p = AppendStr(p, "Max data size             ");
    p = AppendU64(p, PROGRAM_BREAK_SIZE);
    p = AppendStr(p, "            ");
    p = AppendU64(p, PROGRAM_BREAK_SIZE);
    p = AppendStr(p, "            bytes     \n");
    p = AppendStr(p, "Max processes             ");
    p = AppendU64(p, MAX_PROCESSES);
    p = AppendStr(p, "                  ");
    p = AppendU64(p, MAX_PROCESSES);
    p = AppendStr(p, "                  processes \n");
    *p = '\0';
    return MakeProcVnode(buf, static_cast<uint32_t>(p - buf));
}

// ---- Path parsing helpers ----

static bool IsDigit(char c) { return c >= '0' && c <= '9'; }

static uint32_t ParseUint(const char* s, const char** end, uint32_t limit = 65535u)
{
    uint32_t val = 0;
    while (IsDigit(*s)) {
        if (val > (limit - static_cast<uint32_t>(*s - '0')) / 10) {
            while (IsDigit(*s)) ++s;
            if (end) *end = s;
            return limit + 1;
        }
        val = val * 10 + (*s++ - '0');
    }
    if (end) *end = s;
    return val;
}

// Check if a path component is a numeric PID
static bool IsPidPath(const char* path, uint32_t* pid, const char** rest)
{
    if (!path || !IsDigit(path[0])) return false;
    const char* end;
    *pid = ParseUint(path, &end);
    if (*end == '\0') { *rest = ""; return true; }
    if (*end == '/') { *rest = end + 1; return true; }
    return false;
}

// Find a process snapshot by PID
static bool FindProcess(uint32_t pid, ProcessSnapshot* out)
{
    return pid > 0 && pid <= 65535 && SchedulerSnapshotProcess(static_cast<uint16_t>(pid), out);
}

// ---- /proc/net/dev — network interface statistics ----

static Vnode* GenNetDev()
{
    auto* buf = static_cast<char*>(kmalloc(1024));
    if (!buf) return nullptr;

    char* p = buf;
    p = AppendStr(p, "Inter-|   Receive                                                "
                     "|  Transmit\n");
    p = AppendStr(p, " face |bytes    packets errs drop fifo frame compressed multicast"
                     "|bytes    packets errs drop fifo colls carrier compressed\n");

    p = AppendStr(p, "    lo: 0 0 0 0 0 0 0 0  0 0 0 0 0 0 0 0\n");
    uint32_t count = ProcessNetworkScope(ProcessCurrent()) ? 0 : NetIfCount();
    for (uint32_t i = 0; i < count; ++i)
    {
        NetIf* nif = NetIfAt(i);
        if (!nif) continue;
        // "  eth0: rxBytes rxPkts 0 0 0 0  txBytes txPkts 0 0 0 0 0"
        p = AppendStr(p, "  eth");
        p = U64ToDec(p, i);
        p = AppendStr(p, ": ");
        p = U64ToDec(p, nif->rxBytes);
        *p++ = ' ';
        p = U64ToDec(p, nif->rxPackets);
        p = AppendStr(p, " 0 0 0 0 0 0 ");
        p = U64ToDec(p, nif->txBytes);
        *p++ = ' ';
        p = U64ToDec(p, nif->txPackets);
        p = AppendStr(p, " 0 0 0 0 0 0\n"); // 8 receive and 8 transmit columns
    }

    *p = '\0';
    return MakeProcVnode(buf, static_cast<uint32_t>(p - buf));
}

// ---- /proc/net/tcp — TCP socket table (Linux-compatible format) ----

static const char* TcpStateStr(TcpState s)
{
    switch (s) {
    case TcpState::Established: return "01";
    case TcpState::SynSent:     return "02";
    case TcpState::SynRecv:     return "03";
    case TcpState::FinWait1:    return "04";
    case TcpState::FinWait2:    return "05";
    case TcpState::TimeWait:    return "06";
    case TcpState::Closed:      return "07";
    case TcpState::CloseWait:   return "08";
    case TcpState::LastAck:     return "09";
    case TcpState::Listen:      return "0A";
    default:                    return "00";
    }
}

static char* AppendHex32(char* p, uint32_t v)
{
    static const char hex[] = "0123456789ABCDEF";
    for (int i = 7; i >= 0; --i) *p++ = hex[(v >> (i * 4)) & 0xF];
    return p;
}

static char* AppendHex16(char* p, uint16_t v)
{
    static const char hex[] = "0123456789ABCDEF";
    for (int i = 3; i >= 0; --i) *p++ = hex[(v >> (i * 4)) & 0xF];
    return p;
}

static Vnode* GenNetTcp()
{
    const auto scope=ProcessNetworkScope(ProcessCurrent());
    // Linux /proc/net/tcp format (one line per socket):
    //  sl  local_address rem_address   st tx_queue rx_queue
    uint32_t maxSock = NetMaxSockets();
    uint32_t bufSize = 256 + maxSock * 192;
    auto* buf = static_cast<char*>(kmalloc(bufSize));
    if (!buf) return nullptr;

    char* p = buf;
    p = AppendStr(p, "  sl  local_address rem_address   st tx_queue rx_queue tr tm->when retrnsmt   uid  timeout inode\n");

    uint32_t sl = 0;
    for (uint32_t i = 0; i < maxSock; ++i)
    {
        SocketSnapshot snap = NetSnapshotSocket(i);
        if (!snap.used || snap.networkScope!=scope) continue;
        if (snap.type != 1 /* SOCK_STREAM */) continue;

        if (static_cast<uint32_t>(p - buf) + 192 >= bufSize) break;

        p = AppendStr(p, "  ");
        if (sl < 10) *p++ = ' ';
        if (sl < 100) *p++ = ' ';
        if (sl < 1000) *p++ = ' ';
        p = U64ToDec(p, sl);
        p = AppendStr(p, ": ");

        // local_address (IP:port in hex)
        p = AppendHex32(p, snap.localIp);
        *p++ = ':';
        p = AppendHex16(p, ntohs(snap.localPort));
        *p++ = ' ';

        // rem_address
        p = AppendHex32(p, snap.remoteIp);
        *p++ = ':';
        p = AppendHex16(p, ntohs(snap.remotePort));
        *p++ = ' ';

        // state
        const char* st = TcpStateStr(snap.tcpState);
        *p++ = st[0]; *p++ = st[1];
        *p++ = ' ';

        // tx_queue:rx_queue
        p = AppendHex32(p, snap.txQueued);
        *p++ = ':';
        p = AppendHex32(p, snap.rxCount);
        p = AppendStr(p, " 00:00000000 00000000 ");
        p = U64ToDec(p, ProcessReportId(ProcessCurrent(), false, snap.identity.uid));
        p = AppendStr(p, " 0 ");
        p = U64ToDec(p, snap.identity.inode);
        *p++ = '\n';

        ++sl;
    }

    *p = '\0';
    return MakeProcVnode(buf, static_cast<uint32_t>(p - buf));
}

// ---- /proc/net/udp — UDP socket table ----

static Vnode* GenNetUdp()
{
    const auto scope=ProcessNetworkScope(ProcessCurrent());
    uint32_t maxSock = NetMaxSockets();
    uint32_t bufSize = 256 + maxSock * 192;
    auto* buf = static_cast<char*>(kmalloc(bufSize));
    if (!buf) return nullptr;

    char* p = buf;
    p = AppendStr(p, "  sl  local_address rem_address   st tx_queue rx_queue tr tm->when retrnsmt   uid  timeout inode\n");

    uint32_t sl = 0;
    for (uint32_t i = 0; i < maxSock; ++i)
    {
        SocketSnapshot snap = NetSnapshotSocket(i);
        if (!snap.used || snap.networkScope!=scope) continue;
        if (snap.type != 2 /* SOCK_DGRAM */) continue;

        if (static_cast<uint32_t>(p - buf) + 192 >= bufSize) break;

        p = AppendStr(p, "  ");
        if (sl < 10) *p++ = ' ';
        if (sl < 100) *p++ = ' ';
        if (sl < 1000) *p++ = ' ';
        p = U64ToDec(p, sl);
        p = AppendStr(p, ": ");

        p = AppendHex32(p, snap.localIp);
        *p++ = ':';
        p = AppendHex16(p, ntohs(snap.localPort));
        *p++ = ' ';

        p = AppendHex32(p, snap.remoteIp);
        *p++ = ':';
        p = AppendHex16(p, ntohs(snap.remotePort));
        p = AppendStr(p, " 07 "); // UDP is always "07" (Closed equivalent)

        p = AppendHex32(p, 0);
        *p++ = ':';
        p = AppendHex32(p, snap.rxCount);
        p = AppendStr(p, " 00:00000000 00000000 ");
        p = U64ToDec(p, ProcessReportId(ProcessCurrent(), false, snap.identity.uid));
        p = AppendStr(p, " 0 ");
        p = U64ToDec(p, snap.identity.inode);
        *p++ = '\n';

        ++sl;
    }

    *p = '\0';
    return MakeProcVnode(buf, static_cast<uint32_t>(p - buf));
}

// ---- /proc/net/route — IPv4 main table (Linux fib_route_seq_show format) ----

static char* AppendHex32(char* p, uint32_t value, unsigned digits)
{
    static const char hex[]="0123456789ABCDEF";
    for (int shift = int(digits) * 4 - 4; shift >= 0; shift -= 4) *p++ = hex[(value >> shift) & 15];
    return p;
}
static char* AppendRouteLine(char* p, const char* name, uint32_t destination, uint32_t gateway,
                             uint32_t flags, uint32_t mask)
{
    char* start = p;
    p = AppendStr(p, name); *p++ = '\t';
    p = AppendHex32(p, destination, 8); *p++ = '\t';
    p = AppendHex32(p, gateway, 8); *p++ = '\t';
    p = AppendHex32(p, flags, 4);
    p = AppendStr(p, "\t0\t0\t0\t");
    p = AppendHex32(p, mask, 8);
    p = AppendStr(p, "\t0\t0\t0");
    while (p - start < 127) *p++ = ' ';
    *p++ = '\n';
    return p;
}
static Vnode* GenNetRoute()
{
    InterfaceView views[5]{};
    const uint32_t count = NetInterfaceViews(views, 5, ProcessNetworkScope(ProcessCurrent()));
    auto* buf = static_cast<char*>(kmalloc(128 * (1 + 2 * 5)));
    if (!buf) return nullptr;
    char* p = buf;
    const char* header = "Iface\tDestination\tGateway \tFlags\tRefCnt\tUse\tMetric\tMask\t\tMTU\tWindow\tIRTT";
    char* start = p;
    p = AppendStr(p, header);
    while (p - start < 127) *p++ = ' ';
    *p++ = '\n';
    // Values print the in-memory (network-order) word, as Linux does.
    for (uint32_t i = 0; i < count; ++i) {
        const auto& v = views[i];
        if (!v.address || v.hardwareType == 772) continue;
        if (v.gateway) p = AppendRouteLine(p, v.name, 0, v.gateway, 0x0003, 0); // RTF_UP|RTF_GATEWAY
        p = AppendRouteLine(p, v.name, v.address & v.netmask, 0, 0x0001, v.netmask);
    }
    *p = '\0';
    return MakeProcVnode(buf, static_cast<uint32_t>(p - buf));
}
// ---- /proc/net/if_inet6 — Brook has no IPv6 addresses ----
static Vnode* GenNetIfInet6()
{
    auto* buf = static_cast<char*>(kmalloc(1));
    if (!buf) return nullptr;
    buf[0] = 0;
    return MakeProcVnode(buf, 0);
}

// ---- /proc/net/sockstat — socket count summary ----

static Vnode* GenNetSockstat()
{
    const auto scope=ProcessNetworkScope(ProcessCurrent());
    uint32_t maxSock = NetMaxSockets();
    uint32_t tcpInUse = 0, udpInUse = 0, rawInUse = 0;
    for (uint32_t i = 0; i < maxSock; ++i)
    {
        SocketSnapshot snap = NetSnapshotSocket(i);
        if (!snap.used || snap.networkScope!=scope) continue;
        if (snap.type == 1)      ++tcpInUse;  // SOCK_STREAM
        else if (snap.type == 2) ++udpInUse;  // SOCK_DGRAM
        else                     ++rawInUse;
    }

    auto* buf = static_cast<char*>(kmalloc(256));
    if (!buf) return nullptr;

    char* p = buf;
    p = AppendStr(p, "sockets: used ");
    p = AppendU64(p, tcpInUse + udpInUse + rawInUse);
    p = AppendStr(p, "\nTCP: inuse ");
    p = AppendU64(p, tcpInUse);
    p = AppendStr(p, "\nUDP: inuse ");
    p = AppendU64(p, udpInUse);
    p = AppendStr(p, "\nRAW: inuse ");
    p = AppendU64(p, rawInUse);
    *p++ = '\n';
    *p = '\0';
    return MakeProcVnode(buf, static_cast<uint32_t>(p - buf));
}

// ---- /proc/modules — loaded kernel modules ----

static Vnode* GenModules()
{
    uint32_t maxSlots = ModuleMaxSlots();
    uint32_t bufSize = 128 + maxSlots * 128;
    auto* buf = static_cast<char*>(kmalloc(bufSize));
    if (!buf) return nullptr;

    char* p = buf;
    for (uint32_t i = 0; i < maxSlots; ++i)
    {
        ModuleSnapshot snap = ModuleSnapshotAt(i);
        if (!snap.active || !snap.name[0]) continue;
        if (static_cast<uint32_t>(p - buf) + 128 >= bufSize) break;
        // Linux format: name size refcount deps state
        p = AppendStr(p, snap.name);
        *p++ = ' ';
        p = U64ToDec(p, snap.sizeBytes);
        p = AppendStr(p, snap.resident ? " 1 - Live\n" : " 0 - Live\n");
    }

    if (p == buf) {
        // No modules loaded
        *p = '\0';
    } else {
        *p = '\0';
    }
    return MakeProcVnode(buf, static_cast<uint32_t>(p - buf));
}

// ---- /proc/mounts — mounted filesystems ----

// /proc/mounts fields are space separated: escape like Linux (\040 etc.).
static char* AppendMountField(char* p, const char* text)
{
    for (; *text; ++text) {
        const unsigned char c = static_cast<unsigned char>(*text);
        if (c == ' ' || c == '\t' || c == '\n' || c == '\\') {
            *p++ = '\\'; *p++ = char('0' + (c >> 6)); *p++ = char('0' + ((c >> 3) & 7)); *p++ = char('0' + (c & 7));
        } else *p++ = char(c);
    }
    return p;
}

static Vnode* GenMounts()
{
    const uint64_t generation=VfsMountTableGeneration();
    FsSnapshot fs{};auto* process=ProcessCurrent();
    int error=ProcessFsSnapshot(process,&fs);
    if(error && process && !process->isKernelThread)return nullptr;
    auto* ns=error?VfsMountNamespaceInitial():fs.mountNamespace;
    fs.mountNamespace=nullptr;FsSnapshotRelease(&fs);
    uint32_t maxSlots = VfsMountNamespaceCount(ns);
    constexpr uint32_t PerRow=4*sizeof(VfsMountSnapshot::mountPoint)+2*sizeof(VfsMountSnapshot::fsType)+32;
    if(maxSlots>(~uint32_t{0}-128)/PerRow) {VfsMountNamespaceRelease(ns);return nullptr;}
    uint32_t bufSize = 128 + maxSlots * PerRow;
    auto* buf = static_cast<char*>(kmalloc(bufSize));
    if (!buf) {VfsMountNamespaceRelease(ns);return nullptr;}

    char* p = buf;
    for (uint32_t i = 0; i < maxSlots; ++i)
    {
        VfsMountSnapshot snap = VfsMountNamespaceSnapshotAt(ns,i);
        if (!snap.used) continue;
        if (static_cast<uint32_t>(p - buf) + PerRow >= bufSize) break;
        // Linux format: device mountpoint type options dump pass
        p = AppendStr(p, snap.systemInternal ? "none" : snap.fsType);
        *p++ = ' ';
        p = AppendMountField(p, snap.mountPoint);
        *p++ = ' ';
        p = AppendStr(p, snap.fsType);
        p = AppendStr(p, snap.readOnly ? " ro 0 0\n" : " rw 0 0\n");
    }
    *p = '\0';
    VfsMountNamespaceRelease(ns);
    return MakeMountWatchVnode(buf, static_cast<uint32_t>(p - buf), generation);
}

// ---- /proc/filesystems — registered filesystem types ----

static Vnode* GenFilesystems()
{
    uint32_t maxSlots = VfsFsMaxSlots();
    uint32_t bufSize = 128 + maxSlots * 32;
    auto* buf = static_cast<char*>(kmalloc(bufSize));
    if (!buf) return nullptr;

    char* p = buf;
    for (uint32_t i = 0; i < maxSlots; ++i)
    {
        VfsFsSnapshot snap = VfsFsSnapshotAt(i);
        if (!snap.used) continue;
        if (static_cast<uint32_t>(p - buf) + 32 >= bufSize) break;
        // nodev prefix for virtual filesystems
        bool isVirtual = (snap.name[0] == 'p' && snap.name[1] == 'r' && snap.name[2] == 'o' &&
                          snap.name[3] == 'c');
        if (isVirtual)
            p = AppendStr(p, "nodev\t");
        else
            p = AppendStr(p, "\t");
        p = AppendStr(p, snap.name);
        *p++ = '\n';
    }
    *p = '\0';
    return MakeProcVnode(buf, static_cast<uint32_t>(p - buf));
}

// ---- /proc/diskstats — block device I/O statistics ----

static Vnode* GenDiskstats()
{
    // Format: major minor name reads rd_merged rd_sectors rd_ms writes wr_merged wr_sectors wr_ms io_cur io_ms weighted_ms
    // We use a simplified form with real read/write counts and sectors.
    uint32_t bufSize = 1024;
    auto* buf = static_cast<char*>(kmalloc(bufSize));
    if (!buf) return nullptr;

    char* p = buf;
    // Iterate virtio block devices (virtio0, virtio1, ...)
    for (uint32_t i = 0; i < 16; ++i)
    {
        char devName[16];
        devName[0] = 'v'; devName[1] = 'i'; devName[2] = 'r'; devName[3] = 't';
        devName[4] = 'i'; devName[5] = 'o'; 
        if (i < 10) { devName[6] = '0' + i; devName[7] = '\0'; }
        else { devName[6] = '0' + (i / 10); devName[7] = '0' + (i % 10); devName[8] = '\0'; }

        Device* dev = DeviceFind(devName);
        if (!dev) continue;

        uint64_t rdOps, wrOps, rdBytes, wrBytes;
        brook::VirtioBlkGetStats(dev, rdOps, wrOps, rdBytes, wrBytes);

        uint64_t rdSectors = rdBytes / 512;
        uint64_t wrSectors = wrBytes / 512;

        if (static_cast<uint32_t>(p - buf) + 128 >= bufSize) break;

        // major=253 minor=i  (virtio convention)
        p = AppendStr(p, " 253    ");
        p = AppendU64(p, i);
        *p++ = ' ';
        p = AppendStr(p, devName);
        *p++ = ' ';
        p = AppendU64(p, rdOps);
        p = AppendStr(p, " 0 ");
        p = AppendU64(p, rdSectors);
        p = AppendStr(p, " 0 ");
        p = AppendU64(p, wrOps);
        p = AppendStr(p, " 0 ");
        p = AppendU64(p, wrSectors);
        p = AppendStr(p, " 0 0 0 0\n");
    }
    // Whole-device transfer totals for AHCI (sda) and USB mass storage (sdu);
    // partitions and filesystems above them are not listed separately.
    static const char* const names[] = {"sda", "sdu", "nvme0n1"};
    for (uint32_t source = 0; source < uint32_t(StorageIoSource::Count); ++source)
    {
        const auto t = StorageIoRead(StorageIoSource(source));
        if (!t.readOps && !t.writeOps && !t.flushOps) continue;
        if (static_cast<uint32_t>(p - buf) + 128 >= bufSize) break;
        p = AppendStr(p, source == 2 ? " 259    " : "   8    ");
        p = AppendU64(p, source == 1 ? 16 : 0);
        *p++ = ' ';
        p = AppendStr(p, names[source]);
        *p++ = ' ';
        p = AppendU64(p, t.readOps);
        p = AppendStr(p, " 0 ");
        p = AppendU64(p, t.readBytes / 512);
        p = AppendStr(p, " 0 ");
        p = AppendU64(p, t.writeOps);
        p = AppendStr(p, " 0 ");
        p = AppendU64(p, t.writeBytes / 512);
        p = AppendStr(p, " 0 0 0 0\n");
    }
    *p = '\0';
    return MakeProcVnode(buf, static_cast<uint32_t>(p - buf));
}

// /proc/blkprobe — virtio-blk cold-read latency probe (BRO-165).
// One line per device with cumulative-since-boot completion-wait metrics plus
// derived averages. Read before and after a workload and diff the raw columns;
// the avg/path columns are convenience views of the same counters.
static Vnode* GenBlkprobe()
{
    uint32_t bufSize = 4096;
    auto* buf = static_cast<char*>(kmalloc(bufSize));
    if (!buf) return nullptr;

    char* p = buf;
    p = AppendStr(p, "dev waits reqs waitNsTotal waitNsMax spinIters legacy batch sg avgReqPerWait avgWaitNs avgSpin flushSubmitted flushErrors\n");

    for (uint32_t i = 0; i < 16; ++i)
    {
        char devName[16];
        devName[0] = 'v'; devName[1] = 'i'; devName[2] = 'r'; devName[3] = 't';
        devName[4] = 'i'; devName[5] = 'o';
        if (i < 10) { devName[6] = '0' + i; devName[7] = '\0'; }
        else { devName[6] = '0' + (i / 10); devName[7] = '0' + (i % 10); devName[8] = '\0'; }

        Device* dev = DeviceFind(devName);
        if (!dev) continue;

        brook::VirtioBlkProbeStats ps;
        brook::VirtioBlkGetProbe(dev, ps);

        if (static_cast<uint32_t>(p - buf) + 384 >= bufSize) break;

        uint64_t avgReq  = ps.waitCount ? ps.reqSubmitted   / ps.waitCount : 0;
        uint64_t avgWait = ps.waitCount ? ps.waitNsTotal    / ps.waitCount : 0;
        uint64_t avgSpin = ps.waitCount ? ps.spinItersTotal / ps.waitCount : 0;

        p = AppendStr(p, devName); *p++ = ' ';
        p = AppendU64(p, ps.waitCount);      *p++ = ' ';
        p = AppendU64(p, ps.reqSubmitted);   *p++ = ' ';
        p = AppendU64(p, ps.waitNsTotal);    *p++ = ' ';
        p = AppendU64(p, ps.waitNsMax);      *p++ = ' ';
        p = AppendU64(p, ps.spinItersTotal); *p++ = ' ';
        p = AppendU64(p, ps.pathLegacy);     *p++ = ' ';
        p = AppendU64(p, ps.pathBatch);      *p++ = ' ';
        p = AppendU64(p, ps.pathSG);         *p++ = ' ';
        p = AppendU64(p, avgReq);            *p++ = ' ';
        p = AppendU64(p, avgWait);           *p++ = ' ';
        p = AppendU64(p, avgSpin);           *p++ = ' ';
        p = AppendU64(p, ps.flushSubmitted); *p++ = ' ';
        p = AppendU64(p, ps.flushErrors);    *p++ = '\n';
    }
    *p = '\0';
    return MakeProcVnode(buf, static_cast<uint32_t>(p - buf));
}

// Counts distinguish allocation batching, vnode fsync, and generic mount sync
// (sync(), periodic shared-mapping writeback and unmount all use the latter).
static Vnode* GenExt2probe() {
    auto* buf=static_cast<char*>(kmalloc(4096));if(!buf)return nullptr;
    char* p=AppendStr(buf,"pdrv autoOps pendingOps autoSync fsync mountSync errors syncNs autoNs fsyncNs mountNs backgroundSync backgroundNs backingDirty writeFailed syncErrorPending osyncSync osyncNs logSync logNs\n");
    for(uint8_t i=0;i<16;++i) {
        Ext2SyncProbe probe{};if(!Ext2GetSyncProbe(i,probe))continue;
        if(p-buf+256>=4096)break;
        p=AppendU64(p,i);
        const uint64_t values[]={probe.autoOps,probe.pendingOps,probe.autoCount,
            probe.fsyncCount,probe.mountCount,probe.errors,probe.waitNs,
            probe.autoNs,probe.fsyncNs,probe.mountNs,probe.backgroundCount,probe.backgroundNs,
            probe.backingDirty?1u:0u,probe.writeFailed?1u:0u,probe.syncErrorPending?1u:0u,
            probe.osyncCount,probe.osyncNs,probe.logCount,probe.logNs};
        for(auto v:values){*p++=' ';p=AppendU64(p,v);}*p++='\n';
    }
    *p=0;return MakeProcVnode(buf,static_cast<uint32_t>(p-buf));
}

static Vnode* GenExt2writeback() {
    auto* buf=static_cast<char*>(kmalloc(8192));if(!buf)return nullptr;
    char* p=AppendStr(buf,"pdrv capacity queued records inputs merges writes bytes drains capacityDrains syncDrains backgroundDrains errors\n");
    for(uint8_t i=0;i<16;++i) {
        Ext2WritebackProbe q{};if(!Ext2GetWritebackProbe(i,q))continue;
        if(p-buf+1024>=8192)break;p=AppendU64(p,i);
        const uint64_t values[]={q.capacity,q.queued,q.records,q.inputs,q.merges,q.writes,q.bytes,
            q.drains,q.capacityDrains,q.syncDrains,q.backgroundDrains,q.errors};
        for(auto v:values){*p++=' ';p=AppendU64(p,v);}*p++='\n';
    }
    *p=0;return MakeProcVnode(buf,static_cast<uint32_t>(p-buf));
}

// /proc/brook_usb_storage — the USB system disk's SCSI command counters
// (io-perf, 12 Dec). Diff two reads around a workload: data bytes per command
// shows the request size reaching the transport, and the phase totals the
// per-command latency (cbw = command, data, csw = status).
static Vnode* GenUsbStorage() {
    auto* buf=static_cast<char*>(kmalloc(2048));if(!buf)return nullptr;
    char* p=buf;
    UsbStorageTiming t{};
    const auto io=StorageIoRead(StorageIoSource::Usb);
    p=AppendStr(p,"readOps writeOps flushOps readBytes writeBytes\n");
    const uint64_t totals[]={io.readOps,io.writeOps,io.flushOps,io.readBytes,io.writeBytes};
    for(unsigned i=0;i<5;++i){if(i)*p++=' ';p=AppendU64(p,totals[i]);}
    *p++='\n';
    if(UsbSystemTiming(&t)) {
        p=AppendStr(p,"commands errors dataBytes avgBytesPerCommand cbwNs dataNs cswNs cbwMaxNs dataMaxNs cswMaxNs directBytes\n");
        const uint64_t values[]={t.commands,t.errors,t.dataBytes,t.commands?t.dataBytes/t.commands:0,
            t.command.totalNs,t.data.totalNs,t.status.totalNs,t.command.maxNs,t.data.maxNs,t.status.maxNs,t.directBytes};
        for(unsigned i=0;i<sizeof(values)/sizeof(values[0]);++i){if(i)*p++=' ';p=AppendU64(p,values[i]);}
        *p++='\n';
    } else p=AppendStr(p,"usb-system timing unavailable\n");
    *p=0;return MakeProcVnode(buf,static_cast<uint32_t>(p-buf));
}

#if defined(BROOK_VOLUME_ENCRYPTION)
static Vnode* GenCryptvol() {
    constexpr uint32_t size=2048;
    auto* buf=static_cast<char*>(kmalloc(size));if(!buf)return nullptr;
    const uint32_t used=CryptVolStatsText(buf,size);
    return MakeProcVnode(buf,used);
}
#endif

struct ProcGlobalEntry {
    const char* name;
    Vnode* (*gen)();
};

static Vnode* GenBrookBootPartitions()
{
    auto* rows = static_cast<BootStickGptEntry*>(kmalloc(BootStickGptEntryLimit * sizeof(BootStickGptEntry)));
    if (!rows) return nullptr;
    char disk[6]{};
    const int count = BootStickGptEntries(rows, BootStickGptEntryLimit, disk);
    // Each row fits in 128 bytes, including a 36-character label and GUID,
    // three decimal fields and delimiters.
    auto* buf = static_cast<char*>(kmalloc(128 * (BootStickGptEntryLimit + 1)));
    if (!buf) { kfree(rows); return nullptr; }
    char* p = buf;
    if (count < 0) {
        p = AppendStr(p, "error\t");
        p = AppendU64(p, uint64_t(-count));
        *p++ = '\n';
    } else {
        p = AppendStr(p, "disk\tentry\ttype_guid\tfirst_lba\tlast_lba\tloader\tgpt_label\n");
        for (int i = 0; i < count; ++i) {
            const auto& row = rows[i];
            p = AppendStr(p, disk); *p++ = '\t';
            p = AppendU64(p, row.number); *p++ = '\t';
            p = AppendStr(p, row.type); *p++ = '\t';
            p = AppendU64(p, row.first); *p++ = '\t';
            p = AppendU64(p, row.last); *p++ = '\t';
            *p++ = row.loaderVolume ? '1' : '0'; *p++ = '\t';
            p = AppendStr(p, row.name); *p++ = '\n';
        }
    }
    *p = 0;
    kfree(rows);
    return MakeProcVnode(buf, static_cast<uint32_t>(p - buf));
}

static Vnode* GenBrookPlatform() {
    constexpr uint32_t capacity = 8192;
    auto* buf = static_cast<char*>(kmalloc(capacity));
    if (!buf) return nullptr;
    return MakeProcVnode(buf, PlatformIdentityFormat(buf, capacity));
}

static Vnode* GenBrookQuirks() {
    constexpr uint32_t capacity = 4096;
    auto* buf = static_cast<char*>(kmalloc(capacity));
    if (!buf) return nullptr;
    return MakeProcVnode(buf, QuirksFormat(buf, capacity));
}

// /proc/brook_volumes: removable-volume discovery (volumes.cpp).
static Vnode* GenBrookVolumes() {
    constexpr uint32_t capacity = 16384;
    auto* buf = static_cast<char*>(kmalloc(capacity));
    if (!buf) return nullptr;
    return MakeProcVnode(buf, VolumesFormat(buf, capacity));
}

static ProcGlobalEntry g_globalEntries[] = {
    { "stat",    GenStat },
    { "meminfo", GenMeminfo },
    { "brook_app_snapshot", GenAppSnapshot },
    { "brook_boot_partitions", GenBrookBootPartitions },
#ifdef BROOK_NV_GSP
    { "brook_gpu", GenBrookGpu },
#endif
    { "uptime",  GenUptime },
    { "version", GenVersion },
    { "loadavg", GenLoadavg },
    { "cpuinfo", GenCpuinfo },
    { "modules", GenModules },
    { "mounts",  GenMounts },
    { "diskstats", GenDiskstats },
    { "blkprobe", GenBlkprobe },
    { "ext2probe", GenExt2probe },
    { "ext2writeback", GenExt2writeback },
    { "filesystems", GenFilesystems },
    { "brook_platform", GenBrookPlatform },
    { "brook_quirks", GenBrookQuirks },
    { "brook_usb_storage", GenUsbStorage },
    { "brook_volumes", GenBrookVolumes },
#if defined(BROOK_VOLUME_ENCRYPTION)
    { "brook_cryptvol", GenCryptvol },
#endif
};
static constexpr uint32_t NUM_GLOBAL = sizeof(g_globalEntries) / sizeof(g_globalEntries[0]);

// Per-PID file table
struct ProcPidEntry {
    const char* name;
    Vnode* (*gen)(const ProcessSnapshot&);
};

static ProcPidEntry g_pidEntries[] = {
    { "stat",    GenPidStatComm },
    { "statm",   GenPidStatm },
    { "status",  GenPidStatusComm },
    { "cmdline", GenPidCmdline },
    { "maps",    GenPidMaps },
    { "exe",     GenPidExe },
    { "cwd",     GenPidCwd },
    { "limits",  GenPidLimits },
    { "root",    GenPidRoot },
    { "mountinfo", GenPidMountInfo },
    { "cgroup",  GenPidCgroup },
    { "syscall", GenPidSyscall },
    { "wchan",   GenPidWchan },
    { "environ", GenPidEnviron },   // appended: retained entry indices stay valid
    { "futex",   GenPidFutex },
    { "shmframes", GenPidShmFrames },
    { "comm",    GenPidComm },          // writable (thread_diag.h)
    { "brook_syscalls", GenPidSyscallCounts }, // writable: any write resets
    { "auxv", nullptr }, // flag-aware opener and authorization
    { "brook_file_io", GenPidLogicalFileIo },
};
static constexpr uint32_t NUM_PID_ENTRIES = sizeof(g_pidEntries) / sizeof(g_pidEntries[0]);
static constexpr uint32_t PROC_PID_AUXV = 18;
static constexpr uint32_t PROC_PID_LOGICAL_FILE_IO = PROC_PID_AUXV + 1;
static_assert(NUM_PID_ENTRIES == PROC_PID_LOGICAL_FILE_IO + 1);

static bool StrEqProc(const char* a, const char* b)
{
    while (*a && *b) { if (*a++ != *b++) return false; }
    return *a == *b;
}

// Resolve dynamic aliases at lookup time. /proc/self is the thread group;
// /proc/thread-self identifies the caller's individual task.
static bool ResolveProcPath(const char* path, char* out, uint32_t capacity)
{
    if (!path) path = "";
    while (*path == '/') ++path;
    char* p = out;
    const bool self = strncmp(path, "self", 4) == 0 && (!path[4] || path[4] == '/');
    const bool threadSelf = strncmp(path, "thread-self", 11) == 0 && (!path[11] || path[11] == '/');
    if (self || threadSelf)
    {
        Process* cur = SchedulerCurrentProcess();
        if (!cur) return false;
        p = U64ToDec(p, cur->tgid ? cur->tgid : cur->pid);
        if (threadSelf) { p = AppendStr(p, "/task/"); p = U64ToDec(p, cur->pid); }
        path += self ? 4 : 11;
    }
    while (*path) { if (p + 1 >= out + capacity) return false; *p++ = *path++; }
    while (p > out && p[-1] == '/') --p;
    *p = 0;
    return true;
}

struct ProcLookup {
    ProcessSnapshot snap;
    const char* rest;
    bool taskRoot, taskMember;
};

static bool LookupProcPid(const char* path, ProcLookup* result)
{
    *result = {};
    uint32_t pid;
    if (!IsPidPath(path, &pid, &result->rest) || !FindProcess(pid, &result->snap)) return false;
    const char* rest = result->rest;
    if (strncmp(rest, "task", 4) != 0 || (rest[4] && rest[4] != '/')) return true;
    if (!rest[4]) { result->taskRoot = true; result->rest = ""; return true; }
    uint32_t tid;
    const char* suffix;
    if (!IsPidPath(rest + 5, &tid, &suffix) || !tid || tid > 65535) return false;
    ProcessSnapshot task;
    if (!SchedulerSnapshotTask(result->snap.tgid, result->snap.groupIncarnation,
                               static_cast<uint16_t>(tid), 0, &task)) return false;
    result->snap = task; result->rest = suffix; result->taskMember = true;
    return true;
}

static bool ProcFdNumber(const char* rest, int* fd)
{
    if (strncmp(rest, "fd/", 3) != 0 || !IsDigit(rest[3])) return false;
    const char* end;
    uint32_t value = ParseUint(rest + 3, &end);
    if (*end || value >= ProcInodeIndexes) return false;
    *fd = static_cast<int>(value);
    return true;
}

static Vnode* MakePidDirectory(const ProcLookup& path, VnodeOps* ops)
{
    Vnode* vn = MakeProcVnode(nullptr, 0, true, ops);
    if (!vn) return nullptr;
    auto* pp = static_cast<ProcPriv*>(vn->priv);
    pp->pid = path.snap.pid; pp->tgid = path.snap.tgid;
    pp->incarnation = path.snap.incarnation; pp->groupIncarnation = path.snap.groupIncarnation;
    pp->taskRoot = path.taskRoot; pp->taskMember = path.taskMember;
    return vn;
}

static Vnode* MakeProcNsDirectory(const ProcessSnapshot&);

void ProcFsInit() { InitBootId(); SerialPuts("procfs: initialised\n"); }

static uint8_t ProcMapKind(const char* name) {
    return StrEqProc(name,"uid_map")?1:StrEqProc(name,"gid_map")?2:StrEqProc(name,"setgroups")?3:0;
}
static Vnode* MakeUserMapVnode(UserNamespace* ns,uint8_t kind) {
    auto opened=ProcessUserAuthorityAcquire(ProcessCurrent());
    auto* vn=MakeProcVnode(nullptr,0,false,&g_procMapOps);
    if(!vn) {UserNamespaceRelease(opened.ns);return nullptr;}
    UserNamespaceRetain(ns);
    auto* pp=static_cast<ProcPriv*>(vn->priv);pp->userNamespace=ns;pp->openedAuthority=opened;pp->mapKind=kind;return vn;
}
static Vnode* GenPidUserMap(const ProcessSnapshot& snap,uint8_t kind) {
    auto* target=SchedulerFindProcessReference(snap.pid);if(!target)return nullptr;
    UserNamespace* ns=nullptr;bool valid=target->incarnation==snap.incarnation;
    if(valid)ns=ProcessUserNamespaceAcquire(target);ProcessUnref(target);
    if(!valid)return nullptr;
    auto* vn=MakeUserMapVnode(ns,kind);UserNamespaceRelease(ns);return vn;
}

Vnode* ProcFsOpen(const char* relPath, int flags)
{
    PathBuffer resolved;
    if(!resolved.allocate() || !ResolveProcPath(relPath,resolved,resolved.capacity()))return nullptr;
    if (!resolved[0]) return ProcFsOpenDir(resolved);
    for (uint32_t i = 0; i < NUM_GLOBAL; ++i)
        if (StrEqProc(resolved, g_globalEntries[i].name)) return g_globalEntries[i].gen();
    if(StrEqProc(resolved,ProcBootIdPath))return GenBootId();
    if(StrEqProc(resolved,ProcUserNsLimitPath)) { int error; return OpenProcUserNsLimit(flags,&error); }
    if(ProcOverflowPath(resolved))return GenOverflowId();
    if(StrEqProc(resolved,"sys") || StrEqProc(resolved,"sys/kernel") || StrEqProc(resolved,"sys/fs") ||
       StrEqProc(resolved,"sys/fs/inotify") || StrEqProc(resolved,"sys/user") ||
       StrEqProc(resolved,"sys/kernel/random") || StrEqProc(resolved,"net"))return ProcFsOpenDir(resolved);
    if(int limit=ProcInotifyLimitIndex(resolved);limit>=0)return GenProcLimit(InotifyLimitValue(uint32_t(limit)));
    if (int limit = ProcFsLimitPathIndex(resolved); limit >= 0)
        return GenProcLimit(g_procFsLimits[limit].value);
    if (StrEqProc(resolved, "net/route")) return GenNetRoute();
    if (StrEqProc(resolved, "net/if_inet6")) return GenNetIfInet6();
    if (StrEqProc(resolved, "net/dev")) return GenNetDev();
    if (StrEqProc(resolved, "net/tcp")) return GenNetTcp();
    if (StrEqProc(resolved, "net/udp")) return GenNetUdp();
    if (StrEqProc(resolved, "net/sockstat")) return GenNetSockstat();
    ProcLookup path;
    if (!LookupProcPid(resolved, &path)) return nullptr;
    if (!path.rest[0] || StrEqProc(path.rest, "fd") || StrEqProc(path.rest,"ns")) return ProcFsOpenDir(resolved);
    for (uint32_t i = 0; i < NUM_PID_ENTRIES; ++i) {
        if (!StrEqProc(path.rest,g_pidEntries[i].name)) continue;
        if (i == PROC_PID_AUXV) { int error;return OpenPidAuxv(path.snap,flags,&error); }
        return g_pidEntries[i].gen(path.snap);
    }
    if(auto kind=ProcMapKind(path.rest))return GenPidUserMap(path.snap,kind);
    int fd;
    if (ProcFdNumber(path.rest, &fd)) return GenPidFdLink(path.snap.pid, fd, path.snap.incarnation);
    return nullptr;
}

int ProcFsStatPath(const char* relPath, VnodeStat* st)
{
    PathBuffer resolved;
    if(!resolved.allocate())return -12;
    if(!ResolveProcPath(relPath,resolved,resolved.capacity()))return -1;
    if (StrEqProc(resolved, ProcBootIdPath)) {
        *st = {};
        st->mode = 0100444; st->size = ProcBootIdBytes; st->nlink = 1;
        return 0;
    }
    if (StrEqProc(resolved, ProcUserNsLimitPath)) {
        *st = {};
        auto* scope = ProcessUserNamespaceAcquire(ProcessCurrent());
        st->mode = scope ? 0100644 : 0100444;
        st->uid = scope ? scope->owner : 0;
        st->nlink = 1;
        UserNamespaceRelease(scope);
        return 0;
    }
    if (ProcFsLimitPathIndex(resolved) >= 0) { st->size = 0; st->mode = 0100444; st->isDir = false; return 0; }
    if(ProcOverflowPath(resolved)) {st->size=6;st->mode=0100444;st->isDir=false;return 0;}
    if (!resolved[0] || StrEqProc(resolved, "net") || StrEqProc(resolved,"sys") || StrEqProc(resolved,"sys/kernel") ||
        StrEqProc(resolved,"sys/fs") || StrEqProc(resolved,"sys/fs/inotify") ||
        StrEqProc(resolved,"sys/kernel/random") || StrEqProc(resolved,"sys/user"))
    { st->size = 0; st->isDir = true; st->nlink = 2; return 0; }
    for (uint32_t i = 0; i < NUM_GLOBAL; ++i)
        if (StrEqProc(resolved, g_globalEntries[i].name))
        { st->size = 0; st->isDir = false; return 0; }
    if (StrEqProc(resolved, "net/dev") || StrEqProc(resolved, "net/tcp") ||
        StrEqProc(resolved, "net/udp") || StrEqProc(resolved, "net/sockstat") ||
        StrEqProc(resolved, "net/route") || StrEqProc(resolved, "net/if_inet6") ||
        ProcInotifyLimitIndex(resolved) >= 0)
    { st->size = 0; st->isDir = false; return 0; }
    ProcLookup path;
    if (!LookupProcPid(resolved, &path)) return -1;
    if (!path.rest[0] || StrEqProc(path.rest, "fd") || StrEqProc(path.rest,"ns"))
    {
        st->size = 0; st->isDir = true;
        st->nlink = path.taskRoot ? 2 + path.snap.threadCount : 2;
        st->ino = (path.snap.incarnation << 20) | (uint64_t{path.snap.pid} << 4) | (path.taskRoot ? 2 : 1);
        return 0;
    }
    for (uint32_t i = 0; i < NUM_PID_ENTRIES; ++i)
        if (StrEqProc(path.rest, g_pidEntries[i].name))
        { st->size = 0; st->isDir = false; if (i==PROC_PID_AUXV) st->mode=0100400;return 0; }
    if(ProcMapKind(path.rest)) {st->isDir=false;st->mode=0100644;st->size=0;return 0;}
    int fd;
    FdSnapshot snap;
    if (ProcFdNumber(path.rest, &fd) && SchedulerGetFdInfo(path.snap.pid, fd, &snap, path.snap.incarnation))
    { st->size = 0; st->isDir = false; st->isSymlink = true; return 0; }
    return -1;
}

Vnode* ProcFsOpenDir(const char* relPath)
{
    PathBuffer resolved;
    if(!resolved.allocate() || !ResolveProcPath(relPath,resolved,resolved.capacity()))return nullptr;
    if (!resolved[0]) return MakeProcVnode(nullptr, 0, true, &g_procRootDirOps);
    if(StrEqProc(resolved,"sys"))return MakeProcSysDirectory(ProcSysRoot);
    if(StrEqProc(resolved,"sys/kernel"))return MakeProcSysDirectory(ProcSysKernel);
    if(StrEqProc(resolved,"sys/kernel/random"))return MakeProcSysDirectory(ProcSysRandom);
    if(StrEqProc(resolved,"sys/user"))return MakeProcSysDirectory(ProcSysUser);
    if(StrEqProc(resolved,"sys/fs"))return MakeProcSysDirectory(ProcSysFs);
    if(StrEqProc(resolved,"sys/fs/inotify"))return MakeProcSysDirectory(ProcSysFsInotify);
    if(StrEqProc(resolved,"net"))return MakeProcSysDirectory(ProcNetDirectory);
    ProcLookup path;
    if (!LookupProcPid(resolved, &path)) return nullptr;
    if (path.taskRoot) return MakePidDirectory(path, &g_procTaskDirOps);
    if (!path.rest[0]) return MakePidDirectory(path, &g_procPidDirOps);
    if (StrEqProc(path.rest, "fd")) return MakePidDirectory(path, &g_procFdDirOps);
    if (StrEqProc(path.rest, "ns")) return MakeProcNsDirectory(path.snap);
    return nullptr;
}

// ---- Readdir implementations ----

// /proc root: list global files + PID directories
static int ProcRootReaddir(Vnode* vn, DirEntry* out, uint32_t* cookie)
{
    uint32_t idx = *cookie;

    // First: global files
    if (idx < NUM_GLOBAL)
    {
        ProcStrCopy(out->name, g_globalEntries[idx].name, sizeof(out->name));
        out->size = 0;
        out->isDir = false;
        *cookie = idx + 1;
        return 1;
    }

    if(idx==NUM_GLOBAL) {
        *out={};ProcStrCopy(out->name,"sys",sizeof(out->name));out->isDir=true;*cookie=idx+1;return 1;
    }
    // Enumerate thread-group leaders. Individual TIDs remain directly
    // addressable, but listing them here makes a process walker visit the
    // same task directory once for every member of its thread group.
    ProcessSnapshot snapshot{};
    const uint32_t minPid = idx - NUM_GLOBAL;
    if (!SchedulerSnapshotProcView(ProcOpenedPidView(vn), 0, minPid,
                                   0, 0, true, &snapshot)) return 0;
    *U64ToDec(out->name, snapshot.viewTid) = 0;
    out->size = 0;
    out->isDir = true;
    *cookie = snapshot.viewTid + NUM_GLOBAL + 1;
    return 1;
}

// /proc/PID directory: list per-process files
static int ProcPidReaddir(Vnode* vn, DirEntry* out, uint32_t* cookie)
{
    VnodeStat st{};
    if (ProcDirStat(vn, &st) != 0) return 0;
    uint32_t idx = *cookie;
    if (idx < NUM_PID_ENTRIES)
    {
        ProcStrCopy(out->name, g_pidEntries[idx].name, sizeof(out->name));
        out->size = 0;
        out->isDir = false;
        *cookie = idx + 1;
        return 1;
    }
    if(idx<NUM_PID_ENTRIES+4) {
        const char* names[]={"uid_map","gid_map","setgroups","ns"};
        ProcStrCopy(out->name,names[idx-NUM_PID_ENTRIES],sizeof(out->name));out->size=0;out->isDir=idx==NUM_PID_ENTRIES+3;*cookie=idx+1;return 1;
    }
    idx-=4;
    // After regular entries, emit descriptor directories and the task view.
    auto* pp = static_cast<ProcPriv*>(vn->priv);
    if (idx <= NUM_PID_ENTRIES + 1 || (idx == NUM_PID_ENTRIES + 2 && !pp->taskMember))
    {
        const char* names[]={"fd","fdinfo","task"};
        ProcStrCopy(out->name, names[idx - NUM_PID_ENTRIES], sizeof(out->name));
        out->size = 0;
        out->isDir = true;
        *cookie = idx + 5;
        return 1;
    }
    return 0;
}

// /proc/PID/fd/ directory: list open file descriptors
static int ProcFdReaddir(Vnode* vn, DirEntry* out, uint32_t* cookie)
{
    auto* pp = static_cast<ProcPriv*>(vn->priv);
    if (!pp || !pp->pid) return 0;
    int fdNum = 0;
    FdSnapshot snap = {};
    if (!SchedulerGetFdByIndex(pp->pid, *cookie, &fdNum, &snap, pp->incarnation))
        return 0;
    // Slots are listed in order; the proc inode domain covers the first
    // ProcInodeIndexes only, so end the listing rather than name unresolvable entries.
    if (static_cast<uint32_t>(fdNum) >= ProcInodeIndexes) return 0;

    char fdStr[12];
    char* p = U64ToDec(fdStr, static_cast<uint64_t>(fdNum));
    *p = '\0';
    ProcStrCopy(out->name, fdStr, sizeof(out->name));
    out->size = 0;
    out->isDir = false;
    *cookie = *cookie + 1;
    return 1;
}

static int ProcFdInfoReaddir(Vnode* node,DirEntry* out,uint32_t* cookie)
{
    auto* info=static_cast<ProcPriv*>(node->priv);
    ProcessSnapshot active{};
    if(!SchedulerSnapshotTask(info->tgid,info->groupIncarnation,info->pid,0,&active) ||
       active.incarnation!=info->incarnation)return 0;
    FsSnapshot actor{};
    const int error=ProcAcquireFsTarget(info->pid,info->incarnation,info->tgid,info->groupIncarnation,&actor);
    FsSnapshotRelease(&actor);
    if(error==-2)return 0;
    if(error)return error;
    return ProcFdReaddir(node,out,cookie);
}

static Vnode* GenPidFdInfo(const FdSnapshot& fd)
{
    auto* text=static_cast<char*>(kmalloc(128));
    if(!text)return nullptr;
    // Linux reports status flags in octal. Keep this read-only view scoped to
    // offset and flags until Brook has provider-independent mount IDs.
    char octal[12];char* first=octal+sizeof(octal)-1;
    *first=0;uint32_t flags=fd.flags;
    do { *--first=char('0'+(flags&7));flags>>=3; } while(flags);
    // Brook extension for AF_UNIX sockets: bytes waiting to be read on this end and bytes this
    // end wrote that the peer has not read. Tells "event sent but reader asleep" from "never sent".
    if(fd.rxQueued!=~0u || fd.txQueued!=~0u)
        return MakeProcVnode(text,ProcFmt(text,128,"pos:\t%lu\nflags:\t0%s\nrx_queued:\t%u\ntx_queued:\t%u\n",
                                          fd.seekPos,first,fd.rxQueued==~0u?0:fd.rxQueued,fd.txQueued==~0u?0:fd.txQueued));
    return MakeProcVnode(text,ProcFmt(text,64,"pos:\t%lu\nflags:\t0%s\n",fd.seekPos,first));
}

// A TID cursor avoids skipping stable members when an earlier task exits.
// An open directory never switches to a newly reused TGID incarnation.
static int ProcTaskReaddir(Vnode* vn, DirEntry* out, uint32_t* cookie)
{
    auto* pp = static_cast<ProcPriv*>(vn->priv);
    if (!pp) return 0;
    if (*cookie < 2)
    {
        if (!SchedulerCountTasks(pp->tgid, pp->groupIncarnation)) return 0;
        ProcStrCopy(out->name, *cookie == 0 ? "." : "..", sizeof(out->name));
        out->size = 0; out->isDir = true; ++*cookie;
        return 1;
    }
    ProcessSnapshot task;
    if (const auto* view = ProcOpenedPidView(vn)) {
        if (!SchedulerSnapshotProcView(view, 0, *cookie - 2, pp->tgid, pp->groupIncarnation,
                                      false, &task)) return 0;
    } else if (!SchedulerSnapshotTask(pp->tgid, pp->groupIncarnation, 0, *cookie - 2, &task)) {
        return 0;
    }
    const uint32_t tid = task.viewTid ? task.viewTid : task.pid;
    char* end = U64ToDec(out->name, tid); *end = 0;
    out->size = 0; out->isDir = true;
    *cookie = tid + 3;
    return 1;
}

// Generate content for /proc/PID/fd/N — symlink-like target path
static Vnode* GenPidFdLink(uint16_t pid, int fd, uint64_t incarnation)
{
    FdSnapshot snap = {};
    if (!SchedulerGetFdInfo(pid, fd, &snap, incarnation)) return nullptr;

    char* buf = static_cast<char*>(kmalloc(128));
    if (!buf) return nullptr;

    // Copy the path from the snapshot
    uint32_t len = 0;
    for (; len < 127 && snap.path[len]; ++len)
        buf[len] = snap.path[len];
    buf[len++] = '\n';
    buf[len] = '\0';
    return MakeProcVnode(buf, len);
}

#include "procfs_namespaces.inc"
#include "procfs_objects.inc"

} // namespace brook
