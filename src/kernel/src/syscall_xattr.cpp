#include "process_fs.h"
#include "syscall_handlers.h"
#include "syscall_internal.h"
#include "syscall_user_path.h"

namespace brook {

// Mounted filesystems currently expose no xattr operations through Brook VFS.
enum class XattrTarget { Path, Symlink, Descriptor };

static int XattrUnavailable(XattrTarget target,uint64_t location,bool mutation)
{
    if(target==XattrTarget::Descriptor) {
        auto* proc=ProcessCurrent();
        if(!proc)return -EBADF;
        FdRef ref(proc,static_cast<int>(location));
        const auto* entry=ref.get();
        if(!entry || entry->type==FdType::None || entry->type==FdType::Path)return -EBADF;
        if(entry->type==FdType::Vnode)
            return VfsXattrUnsupported(static_cast<Vnode*>(entry->handle),mutation);
        return -95; // Valid synthetic descriptors have no xattr backend.
    }
    PathBuffer path;
    if(int error=CopyUserPath(location,path))return error;
    if(!path[0])return -ENOENT;
    FsSnapshot fs{};
    if(int error=ProcessFsSnapshot(ProcessCurrent(),&fs))return error;
    const int result=VfsXattrUnsupportedAt(fs.root,fs.cwd,path,target==XattrTarget::Path,mutation);
    FsSnapshotRelease(&fs);
    return result;
}

static int ImportXattrName(uint64_t address)
{
    char name[256];
    const int error=CopyUserCStringResult(address,name,sizeof(name));
    if(error)return error==-36 ? -ERANGE : error;
    return name[0] ? 0 : -ERANGE;
}

static int NamedXattr(XattrTarget target,uint64_t location,uint64_t name,bool mutation)
{
    if(int error=ImportXattrName(name))return error;
    return XattrUnavailable(target,location,mutation);
}

static int SetXattr(XattrTarget target,uint64_t location,uint64_t name,uint64_t value,
                     uint64_t size,uint32_t flags)
{
    constexpr uint32_t createOrReplace=3;
    constexpr uint64_t maxValueBytes=65536;
    if(flags & ~createOrReplace)return -EINVAL;
    if(int error=ImportXattrName(name))return error;
    if(size>maxValueBytes)return -E2BIG;
    if(size && !UserBufferReadable(value,size))return -EFAULT;
    return XattrUnavailable(target,location,true);
}

int64_t sys_setxattr(uint64_t target,uint64_t name,uint64_t value,
                     uint64_t size,uint64_t flags,uint64_t)
{
    return SetXattr(XattrTarget::Path,target,name,value,size,static_cast<uint32_t>(flags));
}
int64_t sys_lsetxattr(uint64_t target,uint64_t name,uint64_t value,
                     uint64_t size,uint64_t flags,uint64_t)
{
    return SetXattr(XattrTarget::Symlink,target,name,value,size,static_cast<uint32_t>(flags));
}
int64_t sys_fsetxattr(uint64_t target,uint64_t name,uint64_t value,
                     uint64_t size,uint64_t flags,uint64_t)
{
    return SetXattr(XattrTarget::Descriptor,target,name,value,size,static_cast<uint32_t>(flags));
}
int64_t sys_getxattr(uint64_t target,uint64_t name,uint64_t,uint64_t,uint64_t,uint64_t)
{
    return NamedXattr(XattrTarget::Path,target,name,false);
}
int64_t sys_lgetxattr(uint64_t target,uint64_t name,uint64_t,uint64_t,uint64_t,uint64_t)
{
    return NamedXattr(XattrTarget::Symlink,target,name,false);
}
int64_t sys_fgetxattr(uint64_t target,uint64_t name,uint64_t,uint64_t,uint64_t,uint64_t)
{
    return NamedXattr(XattrTarget::Descriptor,target,name,false);
}
int64_t sys_listxattr(uint64_t target,uint64_t,uint64_t,uint64_t,uint64_t,uint64_t)
{
    return XattrUnavailable(XattrTarget::Path,target,false);
}
int64_t sys_llistxattr(uint64_t target,uint64_t,uint64_t,uint64_t,uint64_t,uint64_t)
{
    return XattrUnavailable(XattrTarget::Symlink,target,false);
}
int64_t sys_flistxattr(uint64_t target,uint64_t,uint64_t,uint64_t,uint64_t,uint64_t)
{
    return XattrUnavailable(XattrTarget::Descriptor,target,false);
}
int64_t sys_removexattr(uint64_t target,uint64_t name,uint64_t,uint64_t,uint64_t,uint64_t)
{
    return NamedXattr(XattrTarget::Path,target,name,true);
}
int64_t sys_lremovexattr(uint64_t target,uint64_t name,uint64_t,uint64_t,uint64_t,uint64_t)
{
    return NamedXattr(XattrTarget::Symlink,target,name,true);
}
int64_t sys_fremovexattr(uint64_t target,uint64_t name,uint64_t,uint64_t,uint64_t,uint64_t)
{
    return NamedXattr(XattrTarget::Descriptor,target,name,true);
}

} // namespace brook
