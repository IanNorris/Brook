// Bounded mount slice: directory binds, private-only propagation and detach.
// No shared/master topology exists; reject types that would create one.
int64_t sys_mount(uint64_t sourceAddr,uint64_t targetAddr,uint64_t fsAddr,
                  uint64_t flags,uint64_t dataAddr,uint64_t)
{
    constexpr uint64_t Bind=0x1000,Remount=0x20,Recursive=0x4000,Silent=0x8000;
    // Linux accepts the historical magic prefix only when all its bits match.
    if((flags&0xffff0000ULL)==0xc0ed0000ULL)flags&=~0xffff0000ULL;
    constexpr uint64_t Private=0x40000,Slave=0x80000;
    const uint64_t type=flags&~(Recursive|Silent);
    const bool privatePropagation=type==Private || type==Slave;
    const bool newMount=(flags&~(Silent|MountRestrictionMask))==0;
    const bool bindMount=type==Bind;
    const bool remount=(type&~MountRestrictionMask)==(Bind|Remount);
    if(!bindMount && !privatePropagation && !newMount && !remount)return -EINVAL;
    bool procMount=false;
    bool memoryMount=false;
    bool ptyMount=false;
    bool queueMount=false;
    bool ntfsMount=false;
    uint16_t ptmxMode=0;
    TmpfsMountOptions memoryOptions{};
    if(newMount) {
        char fsType[32],data[256]{};
        if(!CopyUserCString(fsAddr,fsType,sizeof(fsType)))return -EFAULT;
        if(dataAddr && !CopyUserCString(dataAddr,data,sizeof(data)))return -EFAULT;
        procMount=StrEq(fsType,"proc");
        memoryMount=StrEq(fsType,"tmpfs");
        ptyMount=StrEq(fsType,"devpts");
        queueMount=StrEq(fsType,"mqueue");
        // Read-only NTFS: a writable request fails with EROFS (busybox and
        // util-linux mount then retry read-only), never a silent downgrade.
        ntfsMount=StrEq(fsType,"ntfs") || StrEq(fsType,"ntfs3");
        if(ntfsMount && !(flags&MountReadOnly))return -30; // EROFS
        if(ntfsMount && data[0] && !StrEq(data,"ro"))return -EINVAL;
        if((procMount || queueMount) && data[0])return -EINVAL;
        if(memoryMount) {
            if((flags&~Silent)!=(MountNoDev|MountNoSuid))return -EINVAL;
            if(int error=ParseTmpfsMountOptions(data,&memoryOptions))return error;
        }
        if(ptyMount) {
            if(int error=ParseDevptsOptions(data,&ptmxMode))return error;
        }
        if(!procMount && !memoryMount && !ptyMount && !queueMount && !ntfsMount)return -ENODEV;
    }
    auto* process=ProcessCurrent();if(!process)return -EPERM;
    PathBuffer source, target;
    if (int error = CopyUserPath(targetAddr, target)) return error;
    // Propagation has no source operand. A non-null source is still a userspace
    // string argument to mount(2), so validate it without resolving its path.
    if (sourceAddr || (!privatePropagation && !newMount && !remount)) {
        if (int error = CopyUserPath(sourceAddr, source)) return error;
    } else if (!source.allocate()) return -ENOMEM;
    AtLookup lookup;if(int error=lookup.Init(-100,target))return error;
    auto* owner=VfsMountNamespaceUserOwnerAcquire(lookup.fs.mountNamespace);
    bool authorized=ProcessCapable(process,owner,CapSysAdmin);UserNamespaceRelease(owner);
    if(!authorized)return -EPERM;
    if(remount) {
        VfsPath targetPath{};int error=VfsPathResolve(lookup.fs.root,lookup.fs.cwd,target,&targetPath);
        if(!error)error=VfsMountNamespaceRemount(lookup.fs.mountNamespace,targetPath,flags&MountRestrictionMask,(flags&Recursive)!=0);
        VfsPathRelease(targetPath);return error;
    }
    if(procMount) {
        VfsPath targetPath{};int error=VfsPathResolve(lookup.fs.root,lookup.fs.cwd,target,&targetPath);
        if(!error)error=ProcFsMountPrivate(lookup.fs.mountNamespace,lookup.fs.root,targetPath,flags&MountRestrictionMask);
        VfsPathRelease(targetPath);return error;
    }
    if(queueMount) {
        VfsPath targetPath{};int error=VfsPathResolve(lookup.fs.root,lookup.fs.cwd,target,&targetPath);
        if(!error)error=MqueueMount(process,lookup.fs.mountNamespace,targetPath,flags&MountRestrictionMask);
        VfsPathRelease(targetPath);return error;
    }
    if(memoryMount || ptyMount) {
        VfsPath targetPath{};int error=VfsPathResolve(lookup.fs.root,lookup.fs.cwd,target,&targetPath);
        if(!error) {
            auto* fsOwner=ProcessUserNamespaceAcquire(process);
            const auto uid=ProcessReadIds(process,false).effective;
            const auto gid=ProcessReadIds(process,true).effective;
            const auto attributes=ptyMount ?
                ((flags&MountRestrictionMask)|MountReadOnly|MountNoSuid|MountNoExec) :
                MountNoSuid|MountNoDev;
            auto* instance=ptyMount ? TmpfsCreatePtyDirectory(uid,gid,fsOwner,ptmxMode,&error) :
                TmpfsCreate(uid,gid,fsOwner,attributes,&error,memoryOptions.mode,memoryOptions.bytes);
            UserNamespaceRelease(fsOwner);
            if(instance) {
                error=VfsMountNamespaceMountFresh(lookup.fs.mountNamespace,targetPath,
                    ptyMount ? "devpts" : "tmpfs",TmpfsOperations(),instance,0,attributes);
                if(error)TmpfsDestroy(instance);
            }
        }
        VfsPathRelease(targetPath);return error;
    }
    if(ntfsMount) {
        // Source names a kernel block device: "usb0p3" or "/dev/usb0p3".
        const char* name=source;
        if(name[0]=='/' && name[1]=='d' && name[2]=='e' && name[3]=='v' && name[4]=='/')name+=5;
        Device* device=name[0]?DeviceFind(name):nullptr;
        if(!device)return -ENOENT;
        if(device->type!=DeviceType::Block)return -15; // ENOTBLK
        VfsPath targetPath{};int error=VfsPathResolve(lookup.fs.root,lookup.fs.cwd,target,&targetPath);
        void* instance=nullptr;
        if(!error)error=NtfsCreateInstance(device,&instance);
        if(!error) {
            error=VfsMountNamespaceMountFresh(lookup.fs.mountNamespace,targetPath,"ntfs",NtfsVfsOperations(),
                instance,0,(flags&MountRestrictionMask)|MountReadOnly|MountNoSuid|MountNoDev);
            if(error)NtfsDestroyInstance(instance);
        }
        VfsPathRelease(targetPath);return error;
    }
    if(privatePropagation) {
        VfsPath targetPath{};
        int error=VfsPathResolve(lookup.fs.root,lookup.fs.cwd,target,&targetPath);
        if(!error)error=VfsMountNamespacePrivatePropagation(lookup.fs.mountNamespace,targetPath);
        VfsPathRelease(targetPath);return error;
    }
    if(!source[0])return -ENOENT;
    return VfsMountNamespaceBindAt(lookup.fs.mountNamespace,lookup.fs.root,lookup.fs.cwd,source,target,(flags&Recursive)!=0);
}
int64_t sys_umount2(uint64_t targetAddr,uint64_t flags,uint64_t,
                    uint64_t,uint64_t,uint64_t)
{
    constexpr uint64_t Detach=2;
    auto* process=ProcessCurrent();if(!process)return -EPERM;
    PathBuffer target;if (int error = CopyUserPath(targetAddr, target)) return error;
    AtLookup lookup;if(int error=lookup.Init(-100,target))return error;
    auto* owner=VfsMountNamespaceUserOwnerAcquire(lookup.fs.mountNamespace);
    bool authorized=ProcessCapable(process,owner,CapSysAdmin);UserNamespaceRelease(owner);
    // Eject from Files: an automounted /media volume, named by its exact
    // absolute path in the initial namespace, by root or the desktop user
    // (umount2(path, 0) or MNT_DETACH; both unmount non-lazily, see volumes.h).
    auto* initial=VfsMountNamespaceInitial();
    const bool initialNamespace=lookup.fs.mountNamespace==initial;
    VfsMountNamespaceRelease(initial);
    if((flags==0 || flags==Detach) && initialNamespace) {
        auto authority=ProcessUserAuthorityAcquire(process);
        const bool desktopUser=!authorized && !authority.ns && !ProcessPidView(process) &&
            authority.uid==DesktopUid;
        UserNamespaceRelease(authority.ns);
        if(authorized || desktopUser) {
            const int result=VolumesUnmount(target,authorized);
            if(result<=0)return result;
        }
    }
    if(!authorized)return -EPERM;
    if(flags!=Detach)return -EINVAL;
    VfsPath path{};int error=VfsPathResolve(lookup.fs.root,lookup.fs.cwd,target,&path);
    if(!error)error=VfsMountNamespaceDetach(lookup.fs.mountNamespace,path);
    VfsPathRelease(path);return error;
}

int64_t sys_pivot_root(uint64_t newRootAddr,uint64_t putOldAddr,uint64_t,uint64_t,uint64_t,uint64_t)
{
    auto* process=ProcessCurrent();if(!process)return -EPERM;
    PathBuffer newName, oldName;
    if (int error = CopyUserPath(newRootAddr, newName)) return error;
    if (int error = CopyUserPath(putOldAddr, oldName)) return error;
    AtLookup lookup;if(int error=lookup.Init(-100,newName))return error;
    auto* owner=VfsMountNamespaceUserOwnerAcquire(lookup.fs.mountNamespace);
    bool authorized=ProcessCapable(process,owner,CapSysAdmin);UserNamespaceRelease(owner);
    if(!authorized)return -EPERM;
    VfsPath newRoot{},putOld{};int error=VfsPathResolve(lookup.fs.root,lookup.fs.cwd,newName,&newRoot);
    if(!error)error=VfsPathResolve(lookup.fs.root,lookup.fs.cwd,oldName,&putOld);
    if(!error)error=VfsMountNamespacePivotRoot(lookup.fs.mountNamespace,lookup.fs.root,newRoot,putOld);
    VfsPathRelease(putOld);VfsPathRelease(newRoot);return error;
}
