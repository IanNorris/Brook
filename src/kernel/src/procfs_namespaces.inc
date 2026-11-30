// Included before retained proc objects. A namespace link resolves against the
// captured task incarnation. Followed mount, user and PID namespaces own leases.
// Other descriptors expose immutable namespace identity and type.
enum class ProcNamespaceKind : uint8_t { Mount, User, Pid, Net };
static constexpr const char* ProcNamespaceNames[]{"mnt", "user", "pid", "net"};
static constexpr uint32_t ProcNamespaceTypes[]{0x00020000, 0x10000000, CloneNewPid, CloneNewNet};

static int ProcAcquireNamespaceTask(uint16_t pid,uint64_t incarnation,uint16_t tgid,
                                    uint64_t group,Process** out)
{
    *out=nullptr;auto* task=SchedulerFindProcessReference(pid);if(!task)return -2;
    int error=0;
    if(task->incarnation!=incarnation || task->tgid!=tgid ||
       (task->isThread?task->leaderIncarnation:task->incarnation)!=group ||
       !__atomic_load_n(&task->mountNamespaceMember,__ATOMIC_ACQUIRE))error=-2;
    auto* self=ProcessCurrent();
    // Deliberately narrower than general Linux ptrace access. Same thread
    // group or real CAP_SYS_PTRACE authority in the target's user namespace
    // suffices. Never assume dumpability from an unimplemented prctl option.
    if(!error) {
        bool same=self && self->tgid==tgid &&
            (self->isThread?self->leaderIncarnation:self->incarnation)==group;
        auto* owner=ProcessUserNamespaceAcquire(task);
        bool allowed=same || ProcessCapable(self,owner,19); // CAP_SYS_PTRACE
        UserNamespaceRelease(owner);if(!allowed)error=-13;
    }
    if(error)ProcessUnref(task);else *out=task;
    return error;
}
struct ProcNamespaceDescriptor {
    VfsObject object;
    MountNamespace* mount;
    UserNamespace* user;
    const PidNamespace* pid;
    VfsObject* bindParent;
    ProcNamespaceKind kind;
};
static int ProcReadNamespaceIdentity(Process* task, ProcNamespaceKind kind, uint64_t& identity,
                                     MountNamespace*& mount, UserNamespace*& user, const PidNamespace*& pid)
{
    switch(kind) {
        case ProcNamespaceKind::Mount: {
            FsSnapshot fs{};
            int error=ProcessFsSnapshot(task,&fs);
            if(!error && !VfsMountNamespaceHandleAcquire(fs.mountNamespace))error=-2;
            if(!error) { mount=fs.mountNamespace;identity=VfsMountNamespaceIdentity(mount); }
            FsSnapshotRelease(&fs);return error;
        }
        case ProcNamespaceKind::User: {
            user=ProcessUserNamespaceAcquire(task);
            identity=user?user->identity:0;
            break;
        }
        case ProcNamespaceKind::Pid:
            pid=ProcessPidView(task);
            PidNamespaceRetain(pid);
            identity=PidNamespaceTag(pid);
            break;
        case ProcNamespaceKind::Net:
            identity=ProcessNetworkScope(task);
            break;
    }
    // Keep distinct namespace types in separate inode-number ranges even
    // when their allocation counters have the same value.
    if(identity >= (uint64_t{1} << 62))return -75;
    identity |= static_cast<uint64_t>(kind) << 62;
    return 0;
}
static void ProcNamespaceDestroy(VfsObject* object)
{
    auto* value=static_cast<ProcNamespaceDescriptor*>(object->priv);
    VfsObjectRelease(value->bindParent);
    UserNamespaceRelease(value->user);
    PidNamespaceRelease(value->pid);
    VfsMountNamespaceHandleRelease(value->mount);
    kfree(value);
}
static int ProcNamespaceStat(VfsObject* object,VnodeStat* out)
{
    if(!out)return -22;
    *out={};out->mode=0100444;out->ino=object->identity;out->dev=0x6e736673;out->nlink=1;return 0;
}
static int ProcNamespaceAccess(VfsObject*,uint8_t required,bool) { return required&3?-13:0; }
static int ProcNamespaceNodeStat(Vnode* node,VnodeStat* out) { return ProcNamespaceStat(node->backendObject,out); }
static int ProcNamespaceRead(Vnode*,void*,uint64_t,uint64_t*) { return -22; }
static VnodeOps g_procNamespaceNodeOps={ProcFileOpen,ProcNamespaceRead,ProcFileWrite,nullptr,ProcFileClose,ProcNamespaceNodeStat,nullptr};
static Vnode* ProcNamespaceOpen(VfsObject* object,int flags,int* error)
{
    *error=flags&(VFS_O_WRITE|VFS_O_READWRITE)?-1:flags&VFS_O_EXEC?-13:flags&~VFS_O_METADATA?-22:0;
    if(*error)return nullptr;
    auto* node=MakeProcVnode(nullptr,0,false,&g_procNamespaceNodeOps);
    if(!node) { *error=-12;return nullptr; }
    node->type=VnodeType::Namespace;node->backendObject=object;VfsObjectRetain(object);return node;
}
static int ProcNamespaceEntryParent(VfsObject* object, VfsObject** parent, char* name, uint32_t capacity)
{
    auto* value = static_cast<ProcNamespaceDescriptor*>(object->priv);
    *parent = nullptr;
    if (!value->bindParent) return -95;
    constexpr char leaf[] = "user";
    if (capacity < sizeof(leaf)) return -36;
    memcpy(name, leaf, sizeof(leaf));
    VfsObjectRetain(value->bindParent);
    *parent = value->bindParent;
    return 0;
}
static const VfsObjectOps g_procNamespaceOps={
    .destroy=ProcNamespaceDestroy,.stat=ProcNamespaceStat,.access=ProcNamespaceAccess,
    .lookup=nullptr,.parent=nullptr,.readlink=nullptr,.open=ProcNamespaceOpen,
    .entry_parent=ProcNamespaceEntryParent,
};
int ProcFsOpenedNamespaceType(const Vnode* node)
{
    if(!node || !node->backendObject || node->backendObject->ops!=&g_procNamespaceOps)return -25;
    auto* value=static_cast<const ProcNamespaceDescriptor*>(node->backendObject->priv);
    return ProcNamespaceTypes[static_cast<unsigned>(value->kind)];
}

int ProcFsOpenedNamespaces(const Vnode* node, UserNamespace** user, const PidNamespace** pid)
{
    *user = nullptr;
    *pid = nullptr;
    if (!node || !node->backendObject || node->backendObject->ops != &g_procNamespaceOps)
        return -22;
    const auto* token = static_cast<const ProcNamespaceDescriptor*>(node->backendObject->priv);
    if (token->kind == ProcNamespaceKind::User) *user = token->user;
    else if (token->kind == ProcNamespaceKind::Pid) *pid = token->pid;
    return ProcNamespaceTypes[static_cast<unsigned>(token->kind)];
}

static int ProcNamespaceObject(uint16_t pid,uint64_t incarnation,uint16_t tgid,uint64_t group,
                               ProcNamespaceKind kind,VfsObject** out,VfsObject* linkParent=nullptr)
{
    *out=nullptr;Process* task=nullptr;
    if(int error=ProcAcquireNamespaceTask(pid,incarnation,tgid,group,&task))return error;
    MountNamespace* mount=nullptr;
    UserNamespace* user=nullptr;
    const PidNamespace* view=nullptr;
    uint64_t identity=0;
    const int error=ProcReadNamespaceIdentity(task,kind,identity,mount,user,view);
    ProcessUnref(task);
    auto* value=error?nullptr:static_cast<ProcNamespaceDescriptor*>(kmalloc(sizeof(ProcNamespaceDescriptor)));
    if(!value) {
        UserNamespaceRelease(user);
        PidNamespaceRelease(view);
        VfsMountNamespaceHandleRelease(mount);
        return error?error:-12;
    }
    // Only user namespace tokens have a bindable entry. Retain the original
    // proc directory for mount reporting without re-resolving any pathname.
    auto* bindParent=kind==ProcNamespaceKind::User?linkParent:nullptr;
    VfsObjectRetain(bindParent);
    *value={{&g_procNamespaceOps,value,identity,1},mount,user,view,bindParent,kind};
    *out=&value->object;return 0;
}
static int ProcNamespaceReadlink(uint16_t pid,uint64_t incarnation,uint16_t tgid,uint64_t group,
                                 ProcNamespaceKind kind,char* out,uint32_t capacity)
{
    VfsObject* target=nullptr;
    if(int error=ProcNamespaceObject(pid,incarnation,tgid,group,kind,&target))return error;
    char text[32];char* end=AppendStr(text,ProcNamespaceNames[static_cast<unsigned>(kind)]);
    end=AppendStr(end,":[");end=U64ToDec(end,target->identity);*end++=']';
    uint32_t bytes=end-text;if(bytes>capacity)bytes=capacity;memcpy(out,text,bytes);
    VfsObjectRelease(target);return bytes;
}
static int ProcNsDirectoryReaddir(Vnode* node,DirEntry* out,uint32_t* cookie)
{
    auto* value=static_cast<ProcPriv*>(node->priv);ProcessSnapshot snapshot{};
    if(!SchedulerSnapshotProcess(value->pid,&snapshot) || snapshot.incarnation!=value->incarnation ||
       snapshot.tgid!=value->tgid || snapshot.groupIncarnation!=value->groupIncarnation ||
       snapshot.state==ProcessState::Terminated)return -2;
    if(*cookie>=sizeof(ProcNamespaceNames)/sizeof(*ProcNamespaceNames))return 0;
    *out={};ProcStrCopy(out->name,ProcNamespaceNames[*cookie],sizeof(out->name));++*cookie;return 1;
}
static int ProcNsDirectoryStat(Vnode* node,VnodeStat* out)
{
    if(node->backendObject)return node->backendObject->ops->stat(node->backendObject,out);
    *out={};out->isDir=true;out->mode=0040555;out->dev=0x70726f63;out->nlink=2;return 0;
}
static VnodeOps g_procNsDirectoryOps={ProcFileOpen,ProcDirRead,ProcFileWrite,ProcNsDirectoryReaddir,ProcDirClose,ProcNsDirectoryStat,nullptr};
static Vnode* MakeProcNsDirectory(const ProcessSnapshot& snapshot)
{
    auto* node=MakeProcVnode(nullptr,0,true,&g_procNsDirectoryOps);if(!node)return nullptr;
    auto* value=static_cast<ProcPriv*>(node->priv);value->pid=snapshot.pid;value->tgid=snapshot.tgid;
    value->incarnation=snapshot.incarnation;value->groupIncarnation=snapshot.groupIncarnation;return node;
}
static int ProcMetadataStat(Vnode* node,VnodeStat* out) { return node->backendObject->ops->stat(node->backendObject,out); }
static VnodeOps g_procMetadataOps={ProcFileOpen,ProcFileRead,ProcFileWrite,nullptr,ProcFileClose,ProcMetadataStat,nullptr};
