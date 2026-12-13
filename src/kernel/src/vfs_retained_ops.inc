// Included after mapping-registry definitions, within namespace brook.
struct VfsOwnedWalk {
    RetainedWalkResult<VfsPath> value{};
    ~VfsOwnedWalk() { VfsPathRelease(value.object);VfsPathRelease(value.parent); }
};
struct VfsOwnedObject {
    VfsObject* value=nullptr;
    ~VfsOwnedObject() { VfsObjectRelease(value); }
};
static int VfsAppendLeaf(char* path,uint32_t capacity,const char* leaf);
static int VfsWalkAtLocked(const VfsPath& root,const VfsPath& start,const char* text,
                            VfsOwnedWalk& walk,PathWalkOptions options={},bool realIds=false)
{
    if(!root.object || !start.object)return -9;
    VfsRetainedProvider provider{realIds};return WalkRetainedPath(root,start,text,&walk.value,provider,options);
}
// Strict export open: no symlink, bind alias, special file, or additional link.
Vnode* VfsOpenReadOnlyArtifact(const char* text,VnodeStat* info,int* error)
{
    if(!text || text[0]!='/' || !info || !error)return nullptr;
    VfsPath root{};
    *error=VfsPathRoot(&root);
    if(*error)return nullptr;
    Vnode* node=nullptr;
    {
        FileMutationGuard lookup(false);
        VfsOwnedWalk walk;
        VfsRetainedProvider provider{};
        provider.rejectBind=true;
        PathWalkOptions options{};
        options.rejectSymlinks=true;
        *error=WalkRetainedPath(root,root,text,&walk.value,provider,options);
        if(!*error) {
            const auto& path=walk.value.object;
            const auto* ops=path.object->ops;
            *info={};
            *error=ops->stat?ops->stat(path.object,info):-95;
            if(!*error && ((info->mode&0170000)!=0100000 || info->nlink!=1)) *error=-13;
            if(!*error)node=VfsPathOpenLocked(path,VFS_O_READ,error);
        }
    }
    VfsPathRelease(root);
    return node;
}

static int VfsMutationLeaf(const VfsPath& parent,const char* name,bool requireWritable=true)
{
    if(!parent.object)return -16;
    if(VfsSystemMountDenied(static_cast<MountEntry*>(parent.attachment)))return -13;
    if(requireWritable && VfsReadOnly(static_cast<MountEntry*>(parent.attachment)))return -30;
    if(!name || !name[0] || StrEq(name,".") || StrEq(name,".."))return -22;
    for(uint32_t i=0;name[i];++i)if(name[i]=='/')return -22;
    return 0;
}
static bool VfsVirtualChildrenLocked(const VfsPath& path)
{
    for(const auto& mount:g_mounts) {
        if(!VfsMountPublished(mount))continue;
        VfsPath current=mount.covered;
        while(VfsVirtualLink(current)) {
            auto* directory=static_cast<VfsVirtualDirectory*>(current.object->priv);
            if(VfsPathSame(directory->parent,path))return true;
            current=directory->parent;
        }
    }
    return false;
}
// Return an independently owned uncovered child, or empty for a missing leaf.
// Every error releases its partial backend output. Parent pins backing through
// the use and final release of this temporary backend object.
static int VfsMutationTargetLocked(const VfsPath& parent,const char* name,VfsOwnedObject& child,bool requireWritable=true)
{
    if(int error=VfsMutationLeaf(parent,name,requireWritable))return error;
    VfsPath reserved{};bool virtualLink=VfsReservedVirtualLocked(parent,name,&reserved);
    VfsPathRelease(reserved);if(virtualLink)return -16;
    if(!parent.object->ops->lookup)return -95;
    int error=parent.object->ops->lookup(parent.object,name,&child.value,false);
    if(error) { VfsObjectRelease(child.value);child.value=nullptr;return error==-2?0:error; }
    if(!child.value)return -5;
    for(const auto& mount:g_mounts) {
        if(!VfsMountPublished(mount))continue;
        int match=VfsCoveredEntryMatchesLocked(mount,{parent.attachment,child.value},&parent,name);
        if(match<0)return match;
        if(match)return -16;
    }
    return 0;
}
static int VfsObjectStatLocked(VfsObject* object,VnodeStat* stat)
{
    if(!stat)return -22;
    *stat={};return object && object->ops->stat?object->ops->stat(object,stat):-95;
}
// Keep a best-effort opening name with retained, mappable regular files.
static void VfsRememberFileName(Vnode* node,const VfsPath& parent,const char* leaf)
{
    if(!node || node->type!=VnodeType::File || node->directoryPath || !parent.object)return;
    PathBuffer path;
    if(!path.allocate() || VfsGlobalDirectoryLocked(parent,path,path.capacity()) || VfsAppendLeaf(path,path.capacity(),leaf))return;
    const uint32_t length=StrLen(path)+1;
    node->directoryPath=static_cast<char*>(kmalloc(length));
    if(node->directoryPath)StrCopy(node->directoryPath,path,length);
}
Vnode* VfsOpenAt(const VfsPath& root,const VfsPath& start,const char* text,int flags,
                 uint16_t mode,uint16_t mask,int* error,bool followFinal)
{
    int local=0;if(!error)error=&local;*error=0;
    constexpr int allowed=VFS_O_WRITE|VFS_O_CREATE|VFS_O_TRUNC|VFS_O_APPEND|VFS_O_EXCL|VFS_O_READWRITE|VFS_O_METADATA|VFS_O_EXEC;
    if((flags&~allowed) || ((flags&VFS_O_METADATA) && (flags&~VFS_O_METADATA)) ||
       ((flags&VFS_O_READWRITE) && !(flags&VFS_O_WRITE)) ||
       ((flags&VFS_O_EXEC) && (flags&~VFS_O_EXEC))) { *error=-22;return nullptr; }
    FileMutationGuard mutation(flags&(VFS_O_CREATE|VFS_O_TRUNC));VfsOwnedWalk walk;
    bool exclusive=(flags&(VFS_O_CREATE|VFS_O_EXCL))==(VFS_O_CREATE|VFS_O_EXCL);
    *error=VfsWalkAtLocked(root,start,text,walk,{followFinal&&!exclusive,bool(flags&VFS_O_CREATE),false,-21});
    if(*error)return nullptr;
    auto& result=walk.value;
    if(result.object.object) {
        if(exclusive) { *error=-17;return nullptr; }
        if(flags&VFS_O_CREATE) {
            VnodeStat stat{};*error=VfsObjectStatLocked(result.object.object,&stat);
            if(*error)return nullptr;
            if(stat.isDir) { *error=-21;return nullptr; }
        }
        auto* node=VfsPathOpenLocked(result.object,flags&~(VFS_O_CREATE|VFS_O_EXCL),error);
        VfsRememberFileName(node,result.parent,result.leaf);
        if(node) {
            VfsInotifyRecordOpen(node,result.object.attachment,result.object.object,
                                 result.parent.attachment,result.parent.object,result.leaf);
            if(flags&VFS_O_TRUNC)VfsInotifyVnodeEvent(node,InotifyModify);
            VfsInotifyVnodeEvent(node,InotifyOpen);
        }
        return node;
    }
    if(!result.missing) { *error=-2;return nullptr; }
    VfsOwnedObject target;*error=VfsMutationTargetLocked(result.parent,result.leaf,target);
    if(*error)return nullptr;
    if(target.value) { *error=-17;return nullptr; }
    auto* ops=result.parent.object->ops;
    if(!ops->create) { *error=-95;return nullptr; }
    int createFlags=flags&~(VFS_O_CREATE|VFS_O_EXCL|VFS_O_TRUNC);
    if(flags&VFS_O_TRUNC) { if(!(createFlags&VFS_O_WRITE))createFlags|=VFS_O_READWRITE;createFlags|=VFS_O_WRITE; }
    Vnode* node=ops->create(result.parent.object,result.leaf,createFlags,mode&07777&~(mask&0777),error);
    if(!node) { if(!*error)*error=-5;return nullptr; }
    auto* mount=static_cast<MountEntry*>(result.parent.attachment);
    VfsAttachMount(node,mount,createFlags);
    // A newly created ext2 vnode does not yet cache its backend identity.
    // Capture it before publishing the descriptor, as ordinary retained opens
    // already do. Proc-fd following must acquire references under the FD lock
    // without invoking backend callbacks or reopening a reported pathname.
    if(!node->backendObject && mount->backing->fsOps->vnode_object) {
        VfsObject* object=nullptr;
        *error=mount->backing->fsOps->vnode_object(node,&object);
        if(*error || !object) {
            VfsObjectRelease(object);VfsClose(node);
            if(!*error)*error=-5;
            return nullptr;
        }
        node->backendObject=object;
    }
    VfsRememberFileName(node,result.parent,result.leaf);
    VfsInotifyEntry(result.parent.attachment,result.parent.object,result.leaf,InotifyCreate);
    VfsInotifyRecordOpen(node,result.parent.attachment,node->backendObject,
                         result.parent.attachment,result.parent.object,result.leaf);
    VfsInotifyVnodeEvent(node,InotifyOpen);
    return node;
}
int VfsOpenExecutableAt(const VfsPath& root,const VfsPath& start,const char* text,
                        Vnode** out,char* resolved,uint32_t capacity)
{
    if(!out || !resolved || capacity<2)return -22;
    *out=nullptr;resolved[0]=0;
    FileMutationGuard lookup(false);VfsOwnedWalk walk;
    if(int error=VfsWalkAtLocked(root,start,text,walk))return error;
    VnodeStat stat{};if(int error=VfsObjectStatLocked(walk.value.object.object,&stat))return error;
    if(stat.isDir)return -13;
    // Reporting happens from the completed retained walk; it never reopens
    // the executable by a global name, including beneath an overmount.
    if(!walk.value.parent.object)return -2;
    if(int error=VfsGlobalDirectoryLocked(walk.value.parent,resolved,capacity))return error;
    uint32_t prefix=StrLen(resolved),leaf=StrLen(walk.value.leaf);
    if(prefix==1 && resolved[0]=='/')prefix=0;
    if(prefix+leaf+1>capacity) {resolved[0]=0;return -36;}
    resolved[prefix++]='/';StrCopy(resolved+prefix,walk.value.leaf,capacity-prefix);
    int error=0;Vnode* node=VfsPathOpenLocked(walk.value.object,VFS_O_EXEC,&error);
    if(!node)return error?error:-5;
    VfsRememberFileName(node,walk.value.parent,walk.value.leaf);
    VfsInotifyRecordOpen(node,walk.value.object.attachment,walk.value.object.object,
                         walk.value.parent.attachment,walk.value.parent.object,walk.value.leaf);
    VfsInotifyVnodeEvent(node,InotifyOpen);
    *out=node;return 0;
}
uint64_t VfsPathMountId(const VfsPath& path)
{
    return path.attachment ? static_cast<const MountEntry*>(path.attachment)->publication : 0;
}
uint64_t VfsVnodeMountId(const Vnode* node)
{
    return node && node->mountOwner ? static_cast<const MountEntry*>(node->mountOwner)->publication : 0;
}
int VfsStatAtWithMountId(const VfsPath& root,const VfsPath& start,const char* text,
                        VnodeStat* out,bool followFinal,uint64_t* mountId)
{
    if(!out)return -22;
    *out={};FileMutationGuard lookup(false);VfsOwnedWalk walk;
    if(int error=VfsWalkAtLocked(root,start,text,walk,{followFinal}))return error;
    if(mountId)*mountId=VfsPathMountId(walk.value.object);
    return VfsObjectStatLocked(walk.value.object.object,out);
}
int VfsStatAt(const VfsPath& root,const VfsPath& start,const char* text,VnodeStat* out,bool followFinal)
{
    return VfsStatAtWithMountId(root,start,text,out,followFinal,nullptr);
}
static int VfsXattrUnavailable(const MountEntry* mount,bool mutation)
{
    if(VfsSystemMountDenied(mount))return -13;
    if(mutation && VfsReadOnly(mount))return -30;
    return -95;
}
int VfsXattrUnsupported(Vnode* node,bool mutation)
{
    if(!node)return -9;
    FileMutationGuard lookup(false);
    return VfsXattrUnavailable(static_cast<MountEntry*>(node->mountOwner),mutation);
}
int VfsXattrUnsupportedAt(const VfsPath& root,const VfsPath& start,const char* text,
                          bool followFinal,bool mutation)
{
    FileMutationGuard lookup(false);
    VfsOwnedWalk walk;
    if(int error=VfsWalkAtLocked(root,start,text,walk,{followFinal}))return error;
    return VfsXattrUnavailable(static_cast<MountEntry*>(walk.value.object.attachment),mutation);
}
int VfsAccessAt(const VfsPath& root,const VfsPath& start,const char* text,uint8_t required,bool realIds,bool followFinal)
{
    if(required&~7u)return -22;
    FileMutationGuard lookup(false);VfsOwnedWalk walk;
    if(int error=VfsWalkAtLocked(root,start,text,walk,{followFinal},realIds))return error;
    auto* object=walk.value.object.object;
    if((required&2) && VfsReadOnly(static_cast<MountEntry*>(walk.value.object.attachment))) {
        VnodeStat stat{};if(int error=VfsObjectStatLocked(object,&stat))return error;
        const uint16_t type=stat.mode&0170000;
        if(type!=0140000 && type!=0010000 && type!=0020000)return -30;
    }
    return object->ops->access?object->ops->access(object,required,realIds):-95;
}
int VfsReadlinkAt(const VfsPath& root,const VfsPath& start,const char* text,char* out,uint32_t capacity)
{
    if(!out || !capacity)return -22;
    FileMutationGuard lookup(false);VfsOwnedWalk walk;
    if(int error=VfsWalkAtLocked(root,start,text,walk,{false}))return error;
    auto* object=walk.value.object.object;return object->ops->readlink?object->ops->readlink(object,out,capacity):-95;
}
int VfsPathReadlink(const VfsPath& path,char* out,uint32_t capacity)
{
    if(!out || !capacity)return -22;
    if(!path.object || !path.attachment)return -9;
    FileMutationGuard lookup(false);
    VnodeStat stat{};if(int error=VfsObjectStatLocked(path.object,&stat))return error;
    // Linux readlinkat(fd, "") returns ENOENT for a non-symlink FD.
    if(!stat.isSymlink)return -2;
    return path.object->ops->readlink?path.object->ops->readlink(path.object,out,capacity):-95;
}
int VfsMkdirAt(const VfsPath& root,const VfsPath& start,const char* text,uint16_t mode,uint16_t mask)
{
    FileMutationGuard mutation;VfsOwnedWalk walk;
    if(int error=VfsWalkAtLocked(root,start,text,walk,{false,true,true}))return error;
    auto& parent=walk.value.parent;const char* leaf=walk.value.leaf;
    if(!parent.object || StrEq(leaf,".") || StrEq(leaf,".."))return -17;
    // mkdir(existing) is EEXIST even on a read-only attachment. Container
    // mkdir-p preparation relies on this without requesting any mutation.
    VfsOwnedObject target;if(int error=VfsMutationTargetLocked(parent,leaf,target,false))return error==-16?-17:error;
    if(target.value)return -17;
    if(VfsReadOnly(static_cast<MountEntry*>(parent.attachment)))return -30;
    const int error=parent.object->ops->mkdir?parent.object->ops->mkdir(parent.object,leaf,mode&01777&~(mask&0777)):-95;
    if(!error)VfsInotifyEntry(parent.attachment,parent.object,leaf,InotifyCreate|InotifyIsDir);
    return error;
}
int VfsRemoveAt(const VfsPath& root,const VfsPath& start,const char* text,bool directory)
{
    FileMutationGuard mutation;VfsOwnedWalk walk;
    if(int error=VfsWalkAtLocked(root,start,text,walk,{false,false,true}))return error;
    auto& parent=walk.value.parent;const char* leaf=walk.value.leaf;
    VfsOwnedObject target;if(int error=VfsMutationTargetLocked(parent,leaf,target))return error;
    if(!target.value)return -2;
    VnodeStat stat{};if(int error=VfsObjectStatLocked(target.value,&stat))return error;
    if(walk.value.trailing && (!stat.isDir || stat.isSymlink))return -20;
    if(stat.isDir!=directory)return directory?-20:-21;
    if(directory && VfsVirtualChildrenLocked({parent.attachment,target.value}))return -39;
    if(VfsMappedMutationBusy(stat))return -16;
    char exact[512];const char* removed=nullptr;
    auto* backing=static_cast<MountEntry*>(parent.attachment)->backing;
    if(!stat.isDir && stat.nlink>1 && VfsHasFileRootsLocked(backing,stat.ino)) {
        if(int error=VfsBackendDirectoryLocked(parent,exact,sizeof(exact)))return error;
        if(int error=VfsAppendLeaf(exact,sizeof(exact),leaf))return error;
        removed=exact;
    }
    int error=parent.object->ops->remove?parent.object->ops->remove(parent.object,leaf,directory):-95;
    if(!error && !stat.isDir)VfsMarkFileRootsUnlinkedLocked(backing,stat.ino,removed);
    if(!error) {
        if(!stat.isDir)VfsInotifyLinkDropped(parent.attachment,target.value,stat);
        VfsInotifyEntry(parent.attachment,parent.object,leaf,InotifyDelete|(stat.isDir?InotifyIsDir:0));
        if(stat.isDir)VfsInotifyLinkDropped(parent.attachment,target.value,stat);
    }
    return error;
}
int VfsSymlinkAt(const VfsPath& root,const VfsPath& start,const char* targetText,const char* text)
{
    if(!targetText || !targetText[0])return -22;
    FileMutationGuard mutation;VfsOwnedWalk walk;
    if(int error=VfsWalkAtLocked(root,start,text,walk,{false,true,true}))return error;
    auto& parent=walk.value.parent;const char* leaf=walk.value.leaf;
    VfsOwnedObject target;if(int error=VfsMutationTargetLocked(parent,leaf,target))return error;
    if(target.value)return -17;
    if(walk.value.trailing)return -2;
    const int error=parent.object->ops->symlink?parent.object->ops->symlink(parent.object,targetText,leaf):-95;
    if(!error)VfsInotifyEntry(parent.attachment,parent.object,leaf,InotifyCreate);
    return error;
}
Vnode* VfsCreateFifoAt(const VfsPath& root,const VfsPath& start,const char* text,uint16_t mode,uint16_t mask,int* error)
{
    int local=0;if(!error)error=&local;*error=0;
    FileMutationGuard mutation;VfsOwnedWalk walk;
    *error=VfsWalkAtLocked(root,start,text,walk,{false,true,true});if(*error)return nullptr;
    auto& parent=walk.value.parent;const char* leaf=walk.value.leaf;
    VfsOwnedObject target;*error=VfsMutationTargetLocked(parent,leaf,target);if(*error)return nullptr;
    if(target.value) { *error=-17;return nullptr; }
    if(walk.value.trailing) { *error=-2;return nullptr; }
    if(!parent.object->ops->create_fifo) { *error=-95;return nullptr; }
    Vnode* node=parent.object->ops->create_fifo(parent.object,leaf,mode&07777&~(mask&0777),error);
    if(!node) { if(!*error)*error=-5;return nullptr; }
    VfsAttachMount(node,static_cast<MountEntry*>(parent.attachment),0);
    VfsInotifyEntry(parent.attachment,parent.object,leaf,InotifyCreate);return node;
}
Vnode* VfsCreateSocketAt(const VfsPath& root,const VfsPath& start,const char* text,uint16_t mode,uint16_t mask,int* error)
{
    int local=0;if(!error)error=&local;*error=0;
    FileMutationGuard mutation;VfsOwnedWalk walk;
    *error=VfsWalkAtLocked(root,start,text,walk,{false,true,true});if(*error)return nullptr;
    auto& parent=walk.value.parent;const char* leaf=walk.value.leaf;
    VfsOwnedObject target;*error=VfsMutationTargetLocked(parent,leaf,target);if(*error)return nullptr;
    if(target.value) { *error=-98;return nullptr; }
    if(walk.value.trailing) { *error=-2;return nullptr; }
    if(!parent.object->ops->create_socket) { *error=-95;return nullptr; }
    Vnode* node=parent.object->ops->create_socket(parent.object,leaf,mode&0777&~(mask&0777),error);
    if(!node) { if(!*error)*error=-5;return nullptr; }
    VfsAttachMount(node,static_cast<MountEntry*>(parent.attachment),VFS_O_METADATA);
    VfsInotifyEntry(parent.attachment,parent.object,leaf,InotifyCreate);return node;
}
static bool VfsComponentPrefix(const char* prefix,const char* text)
{
    while(*prefix && *text==*prefix) { ++prefix;++text; }
    return !*prefix && (!*text || *text=='/');
}
static int VfsAppendLeaf(char* path,uint32_t capacity,const char* leaf)
{
    uint32_t length=StrLen(path),suffix=StrLen(leaf);
    if(length==1 && path[0]=='/')length=0;
    if(length+suffix+1>capacity)return -36;
    path[length++]='/';StrCopy(path+length,leaf,capacity-length);return 0;
}
// Predict reporting names from retained edges, rather than translating the
// caller's namespace label. A backing rename is visible through every copied
// attachment, including bind roots with a different physical prefix.
static int VfsRenamePhysicalLocked(MountBacking* current,MountBacking* renamed,
                                  const char* source,const char* target,char* path,uint32_t capacity)
{
    if(current!=renamed || !VfsComponentPrefix(source,path))return 0;
    const char* suffix=path+StrLen(source);
    const uint32_t tail=StrLen(suffix)+1, prefix=StrLen(target);
    if(prefix+tail>capacity)return -36;
    __builtin_memmove(path+prefix,suffix,tail);
    __builtin_memcpy(path,target,prefix);
    return 0;
}
static bool VfsRenameMayMoveMountLabelLocked(const MountEntry* mount,MountBacking* backing)
{
    auto* ancestor=static_cast<MountEntry*>(mount->covered.attachment);
    for(uint32_t depth=0;ancestor && depth<VFS_MAX_MOUNT_DEPTH;++depth) {
        if(ancestor->backing==backing)return true;
        ancestor=static_cast<MountEntry*>(ancestor->covered.attachment);
    }
    return false;
}
static int VfsProjectedRenameDirectoryLocked(VfsPath path,MountBacking* backing,
                                              const char* source,const char* target,char* out,uint32_t capacity)
{
    // Iterate towards the namespace root. No recursion proportional to mount
    // depth, and no allocation or backend work under the metadata view lock.
    PathBuffer suffix, physical, root;
    if(!suffix.allocate() || !physical.allocate())return -12;
    for(uint32_t depth=0;depth<VFS_MAX_MOUNT_DEPTH;++depth) {
        auto* attachment=static_cast<MountEntry*>(path.attachment);
        int error=VfsBackendDirectoryLocked(path,physical,physical.capacity());
        if(error)return error;
        if((error=VfsRenamePhysicalLocked(attachment->backing,backing,source,target,physical,physical.capacity())))return error;
        const char* relative=physical;
        if(attachment->rootObject) {
            if(!root.allocate())return -12;
            auto* object=attachment->rootObject;
            if(!object->ops->directory_path)return -95;
            if((error=object->ops->directory_path(object,root,root.capacity())))return error;
            if((error=VfsRenamePhysicalLocked(attachment->backing,backing,source,target,root,root.capacity())))return error;
            if(StrLen(root)>1) {
                if(!VfsComponentPrefix(root,physical))return -2;
                relative=physical+StrLen(root);
            }
        }
        uint32_t length=StrLen(relative);if(length==1 && relative[0]=='/')length=0;
        const uint32_t tail=StrLen(suffix);if(length+tail>=suffix.capacity())return -36;
        for(uint32_t i=tail+1;i;--i)suffix[length+i-1]=suffix[i-1];
        for(uint32_t i=0;i<length;++i)suffix[i]=relative[i];
        // Anchor at an unaffected attachment label. Reconstructing all the
        // way through legacy case-insensitive ancestors can change /tmp to
        // /TMP during an unrelated rename inside a mounted tmpfs.
        if(attachment->linked && attachment->covered.object &&
           VfsRenameMayMoveMountLabelLocked(attachment,backing)) {path=attachment->covered;continue;}
        uint32_t prefix=StrLen(attachment->mountPoint);
        if(prefix==1 && attachment->mountPoint[0]=='/')prefix=0;
        uint32_t total=prefix+StrLen(suffix);
        if((total?total:1)>=capacity)return -36;
        for(uint32_t i=0;i<prefix;++i)out[i]=attachment->mountPoint[i];
        StrCopy(out+prefix,suffix,capacity-prefix);
        if(!total) {out[0]='/';out[1]=0;}
        return 0;
    }
    return -40;
}
static int VfsPrepareBackingRenameLabelsLocked(MountBacking* backing,const char* oldPhysical,
                                               const char* newPhysical,VfsRenameLabels& labels,uint64_t exactFileInode)
{
    PathBuffer source,target;
    if(!source.allocate() || !target.allocate())return -12;
    auto absolute=[](const char* input,PathBuffer& out) {
        const bool rooted=input[0]=='/';
        const uint32_t prefix=rooted?0:1;
        if(StrLen(input)+prefix>=out.capacity())return -36;
        out[0]='/';
        StrCopy(out.data()+prefix,input,out.capacity()-prefix);
        return 0;
    };
    if(int error=absolute(oldPhysical,source))return error;
    if(int error=absolute(newPhysical,target))return error;
    PathBuffer physical, projected;
    if(!physical.allocate() || !projected.allocate())return -12;
    for(auto& mount:g_mounts) {
        if(!VfsMountPublished(mount))continue;
        // A source rename changes a bind's physical root even when its target
        // label is unchanged, including when that bind is the namespace root.
        StrCopy(physical,mount.physicalRoot,physical.capacity());
        int error=0;
        if(!mount.rootFileUnlinked && (!exactFileInode || (mount.coveredParent.object && mount.rootIdentity==exactFileInode)))
            error=VfsRenamePhysicalLocked(mount.backing,backing,source,target,physical,physical.capacity());
        if(error)return error;
        StrCopy(projected,mount.mountPoint,projected.capacity());
        bool relevant=!exactFileInode && VfsRenameMayMoveMountLabelLocked(&mount,backing);
        if(relevant && mount.linked && mount.covered.object) {
            error=VfsProjectedRenameDirectoryLocked(mount.coveredParent.object?mount.coveredParent:mount.covered,backing,source,target,projected,projected.capacity());
            if(!error && mount.coveredParent.object)error=VfsAppendLeaf(projected,projected.capacity(),mount.coveredName);
            if(error)return error;
        }
        if(StrEq(projected,mount.mountPoint) && StrEq(physical,mount.physicalRoot))continue;
        if(StrLen(projected)>=sizeof(mount.mountPoint))return -36;
        if((error=labels.Add(&mount,projected,"",physical)))return error;
    }
    return 0;
}
static int VfsPrepareRenameLabelsLocked(const VfsPath& oldParent,const char* oldName,
                                        const VfsPath& newParent,const char* newName,VfsRenameLabels& labels,uint64_t exactFileInode=0)
{
    auto* backing=static_cast<MountEntry*>(oldParent.attachment)->backing;
    bool related=false;
    for(const auto& mount:g_mounts) {
        if(!VfsMountPublished(mount))continue;
        if(exactFileInode) {
            if(mount.coveredParent.object && !mount.rootFileUnlinked &&
               mount.backing==backing && mount.rootIdentity==exactFileInode) { related=true; break; }
        } else if((mount.backing==backing && mount.rootObject) ||
                  VfsRenameMayMoveMountLabelLocked(&mount,backing)) { related=true; break; }
    }
    if(!related)return 0;
    PathBuffer source,target;
    if (!source.allocate() || !target.allocate()) return -12;
    int error=VfsBackendDirectoryLocked(oldParent,source,source.capacity());
    if(error)return error;
    if((error=VfsAppendLeaf(source,source.capacity(),oldName)))return error;
    if((error=VfsBackendDirectoryLocked(newParent,target,target.capacity())))return error;
    if((error=VfsAppendLeaf(target,target.capacity(),newName)))return error;
    return VfsPrepareBackingRenameLabelsLocked(static_cast<MountEntry*>(oldParent.attachment)->backing,source,target,labels,exactFileInode);
}
static int VfsLinkObjectLocked(const VfsPath& root,const VfsPath& source,
                               const VfsPath& newStart,const char* newText)
{
    if(!source.object || !source.attachment)return -9;
    VfsOwnedWalk destination;
    if(int error=VfsWalkAtLocked(root,newStart,newText,destination,{false,true,true}))return error;
    auto& parent=destination.value.parent;const char* name=destination.value.leaf;
    if(!parent.object)return -17;
    if(source.attachment!=parent.attachment)return -18;
    VnodeStat stat{};if(int error=VfsObjectStatLocked(source.object,&stat))return error;
    if(stat.isDir)return -1;
    if(!stat.nlink)return -2; // Never resurrect an unlinked retained inode.
    VfsOwnedObject target;if(int error=VfsMutationTargetLocked(parent,name,target))return error;
    if(target.value)return -17;
    if(destination.value.trailing)return -2;
    auto* ops=parent.object->ops;
    if(ops!=source.object->ops || !ops->link)return -95;
    const int error=ops->link(parent.object,source.object,name);
    if(!error) {
        VfsInotifyEvent(VfsInotifyKey(source.attachment,source.object),{},nullptr,InotifyAttrib);
        VfsInotifyEntry(parent.attachment,parent.object,name,InotifyCreate);
    }
    return error;
}
int VfsLinkAt(const VfsPath& root,const VfsPath& oldStart,const char* oldText,
              const VfsPath& newStart,const char* newText,bool followSource)
{
    FileMutationGuard mutation;VfsOwnedWalk source;
    if(int error=VfsWalkAtLocked(root,oldStart,oldText,source,{followSource}))return error;
    return VfsLinkObjectLocked(root,source.value.object,newStart,newText);
}
int VfsLinkPathAt(const VfsPath& root,const VfsPath& source,
                  const VfsPath& newStart,const char* newText)
{
    FileMutationGuard mutation;return VfsLinkObjectLocked(root,source,newStart,newText);
}
static int VfsRenameAtPolicy(const VfsPath& root,const VfsPath& oldStart,const char* oldText,const VfsPath& newStart,const char* newText,bool noReplace)
{
    FileMutationGuard mutation;VfsOwnedWalk oldWalk,newWalk;
    if(int error=VfsWalkAtLocked(root,oldStart,oldText,oldWalk,{false,false,true}))return error;
    if(int error=VfsWalkAtLocked(root,newStart,newText,newWalk,{false,true,true}))return error;
    auto& oldParent=oldWalk.value.parent;auto& newParent=newWalk.value.parent;
    if(!oldParent.object || !newParent.object)return -16;
    if(oldParent.attachment!=newParent.attachment)return -18;
    const char* oldName=oldWalk.value.leaf;const char* newName=newWalk.value.leaf;
    VfsOwnedObject source,target;
    if(int error=VfsMutationTargetLocked(oldParent,oldName,source))return error;
    if(!source.value)return -2;
    if(int error=VfsMutationTargetLocked(newParent,newName,target))return error;
    // Lookup and mutation share FileMutationGuard: no competing VFS creator
    // can insert a target between this check and the backend rename.
    if(noReplace && target.value)return -17;
    VnodeStat oldStat{},newStat{};
    if(int error=VfsObjectStatLocked(source.value,&oldStat))return error;
    if(target.value)if(int error=VfsObjectStatLocked(target.value,&newStat))return error;
    if((oldWalk.value.trailing || newWalk.value.trailing) && (!oldStat.isDir || oldStat.isSymlink))return -20;
    if(newWalk.value.trailing && target.value && (!newStat.isDir || newStat.isSymlink))return -20;
    const bool same=target.value && VfsPathSame({oldParent.attachment,source.value},{newParent.attachment,target.value});
    if(!same && target.value && newStat.isDir && VfsVirtualChildrenLocked({newParent.attachment,target.value}))return -39;
    if(VfsMappedMutationBusy(oldStat) || (target.value && VfsMappedMutationBusy(newStat)))return -16;
    auto* ops=oldParent.object->ops;if(!ops->rename || ops!=newParent.object->ops)return -95;
    VfsRenameLabels labels;
    PathBuffer replacedLabel;const char* replaced=nullptr;
    if(!same && target.value && !newStat.isDir && newStat.nlink>1 &&
       VfsHasFileRootsLocked(static_cast<MountEntry*>(newParent.attachment)->backing,newStat.ino)) {
        if(!replacedLabel.allocate())return -12;
        if(int error=VfsBackendDirectoryLocked(newParent,replacedLabel,replacedLabel.capacity()))return error;
        if(int error=VfsAppendLeaf(replacedLabel,replacedLabel.capacity(),newName))return error;
        replaced=replacedLabel;
    }
    if(!same && (oldStat.isDir || (oldStat.mode&0170000)==0100000 || (oldStat.mode&0170000)==0140000 || (oldStat.mode&0170000)==0010000 || (oldStat.mode&0170000)==0020000))if(int error=VfsPrepareRenameLabelsLocked(oldParent,oldName,newParent,newName,labels,oldStat.isDir?0:oldStat.ino))return error;
    int error=ops->rename(oldParent.object,oldName,newParent.object,newName);
    if(!error) {
        labels.Apply();
        if(!same && target.value && !newStat.isDir)
            VfsMarkFileRootsUnlinkedLocked(static_cast<MountEntry*>(newParent.attachment)->backing,newStat.ino,replaced);
        if(!same && VfsInotifyActive()) {
            const uint32_t cookie=InotifyNextCookie?InotifyNextCookie():1;
            const uint32_t directory=oldStat.isDir?InotifyIsDir:0;
            VfsInotifyEntry(oldParent.attachment,oldParent.object,oldName,InotifyMovedFrom|directory,cookie);
            VfsInotifyEntry(newParent.attachment,newParent.object,newName,InotifyMovedTo|directory,cookie);
            VfsInotifyEvent(VfsInotifyKey(oldParent.attachment,source.value),{},nullptr,InotifyMoveSelf);
            if(target.value)VfsInotifyLinkDropped(newParent.attachment,target.value,newStat);
        }
    }
    return error;
}
int VfsRenameAt(const VfsPath& root,const VfsPath& oldStart,const char* oldText,const VfsPath& newStart,const char* newText)
{return VfsRenameAtPolicy(root,oldStart,oldText,newStart,newText,false);}
int VfsRenameNoReplaceAt(const VfsPath& root,const VfsPath& oldStart,const char* oldText,const VfsPath& newStart,const char* newText)
{return VfsRenameAtPolicy(root,oldStart,oldText,newStart,newText,true);}
// IN_ATTRIB for a completed metadata change, on the object and its entry.
static int VfsInotifyAttribLocked(const VfsOwnedWalk& walk,int error)
{
    if(error)return error;
    const InotifyKey object=VfsInotifyKey(walk.value.object.attachment,walk.value.object.object);
    const InotifyKey parent=VfsInotifyKey(walk.value.parent.attachment,walk.value.parent.object);
    if(!VfsInotifyMay(object) && !VfsInotifyMay(parent))return 0;
    VnodeStat stat{};VfsObjectStatLocked(walk.value.object.object,&stat);
    VfsInotifyEvent(object,parent,walk.value.parent.object?walk.value.leaf:nullptr,InotifyAttrib|(stat.isDir?InotifyIsDir:0));
    return 0;
}
int VfsChmodAt(const VfsPath& root,const VfsPath& start,const char* text,uint16_t mode)
{
    FileMutationGuard mutation;VfsOwnedWalk walk;
    if(int error=VfsWalkAtLocked(root,start,text,walk))return error;
    if(VfsReadOnly(static_cast<MountEntry*>(walk.value.object.attachment)))return -30;
    auto* object=walk.value.object.object;return VfsInotifyAttribLocked(walk,object->ops->chmod?object->ops->chmod(object,mode):-95);
}
int VfsChownAt(const VfsPath& root,const VfsPath& start,const char* text,uint32_t uid,uint32_t gid,bool followFinal)
{
    FileMutationGuard mutation;VfsOwnedWalk walk;
    if(int error=VfsWalkAtLocked(root,start,text,walk,{followFinal}))return error;
    if(VfsReadOnly(static_cast<MountEntry*>(walk.value.object.attachment)))return -30;
    auto* object=walk.value.object.object;return VfsInotifyAttribLocked(walk,object->ops->chown?object->ops->chown(object,uid,gid):-95);
}
int VfsSetTimesAt(const VfsPath& root,const VfsPath& start,const char* text,const VnodeTime* times,bool followFinal)
{
    if(!times)return -22;
    FileMutationGuard mutation;VfsOwnedWalk walk;
    if(int error=VfsWalkAtLocked(root,start,text,walk,{followFinal}))return error;
    if(VfsReadOnly(static_cast<MountEntry*>(walk.value.object.attachment)))return -30;
    auto* object=walk.value.object.object;return VfsInotifyAttribLocked(walk,object->ops->set_times?object->ops->set_times(object,times):-95);
}
