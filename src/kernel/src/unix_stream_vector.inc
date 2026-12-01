// Included after iovec and the AF_UNIX transport helpers. The caller pins the
// descriptor. The vector is snapshotted once and the transport copies from
// the user iovecs directly (no kernel staging of the payload), so a large
// writev (an X11 PutImage of a whole frame) is one send.
static int64_t UnixStreamWriteVector(FdEntry* entry,uint64_t address,uint64_t count)
{
    if(count>1024)return -EINVAL;
    if(!count)return 0;
    static_assert(sizeof(UnixIoSegment)==sizeof(iovec),"iovec ABI mismatch");
    struct Stage {
        UnixIoSegment* vectors=nullptr;
        ~Stage(){if(vectors)kfree(vectors);}
    } stage;
    stage.vectors=static_cast<UnixIoSegment*>(kmalloc(count*sizeof(UnixIoSegment)));
    if(!stage.vectors)return -ENOMEM;
    if(!CopyFromUser(stage.vectors,address,count*sizeof(UnixIoSegment)))return -EFAULT;
    uint64_t length=0;
    for(uint64_t i=0;i<count;++i) {
        if(stage.vectors[i].length>0x7fffffffffffffffULL-length)return -EINVAL;
        length+=stage.vectors[i].length;
    }
    if(!length)return 0;
    if(length>0x7ffff000ULL)length=0x7ffff000ULL; // Linux MAX_RW_COUNT
    return UnixSocketWriteVector(static_cast<UnixSocketData*>(entry->handle),
        (FdStatus(entry)&0x800)!=0,stage.vectors,count,length);
}
