#include "../../kernel/src/process.h"
#include "../../kernel/src/process_user_namespace.h"
// Write-trace equivalence for the production Ext2 backend (storage cache design,
// section 14 M3 and section 15 item 10), and for the port to Rust.
//
// One scripted workload (fixed seed, 5,000 operations: create, write, append,
// overwrite, truncate, rename within and across directories, replace, unlink,
// mkdir, rmdir, symlink, link, fallocate, plus reads, metadata changes and
// syncs) runs against the real ext2 code on a RAM disk that records every
// device write: offset, length and bytes, in order, with the device flushes
// between them. A refactor of the caches above the device must reproduce the
// recorded trace exactly; device reads are not recorded and may change.
//
//   test_ext2_write_trace run <fixture.img> <mode 0|1|2> [--dump <file>] [--checkpoints <file>]
//       Runs the workload on a private copy of the fixture, checks every file
//       against an in-memory model, writes the final image to <fixture.img>.out
//       and prints one summary line (records, digests). --dump writes the full
//       trace; --checkpoints writes the running digest every 512 records.
//   test_ext2_write_trace compare <dump A> <dump B>
//       Prints the first differing record (index, kind, offset, length, first
//       differing byte) and exits 1, or exits 0 when the traces are identical.
//
// Taken from work/storage-cache (1d8572df9) and re-based on the driver of
// rust/integration for the Rust port: the reference (reference/*.txt) is the
// behaviour of the C++ driver at 07073755e. It must not be regenerated to make
// a change pass. Library mode (EXT2_WRITE_TRACE_LIBRARY) lends the shims and
// the recording disk to test_ext2_replay.
//
// Host shims supply the memory disk, allocation, locks and a clock that depends
// only on the operation number; all filesystem logic is production code.
#include <cassert>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iterator>
#include <map>
#include <memory>
#include <mutex>
#include <random>
#include <set>
#include <shared_mutex>
#include <string>
#include <vector>
#include <atomic>
#include "retained_path_walk.h"
#include "vfs_path.h"
#include "fs_context.h"
#include "mount_namespace.h"
// test_ext2_replay/mutants.py builds the driver with deliberate faults.
#ifndef EXT2_DRIVER_SOURCE
#define EXT2_DRIVER_SOURCE "../../kernel/src/ext2_vfs.cpp"
#endif
#include EXT2_DRIVER_SOURCE

namespace {
// --- SHA-256 (FIPS 180-4), streaming -------------------------------------------
struct Sha256 {
    uint32_t h[8]={0x6a09e667,0xbb67ae85,0x3c6ef372,0xa54ff53a,0x510e527f,0x9b05688c,0x1f83d9ab,0x5be0cd19};
    uint8_t block[64];uint32_t fill=0;uint64_t total=0;
    static uint32_t Rotr(uint32_t x,unsigned n){return (x>>n)|(x<<(32-n));}
    void Compress(const uint8_t* p){
        static const uint32_t k[64]={
            0x428a2f98,0x71374491,0xb5c0fbcf,0xe9b5dba5,0x3956c25b,0x59f111f1,0x923f82a4,0xab1c5ed5,
            0xd807aa98,0x12835b01,0x243185be,0x550c7dc3,0x72be5d74,0x80deb1fe,0x9bdc06a7,0xc19bf174,
            0xe49b69c1,0xefbe4786,0x0fc19dc6,0x240ca1cc,0x2de92c6f,0x4a7484aa,0x5cb0a9dc,0x76f988da,
            0x983e5152,0xa831c66d,0xb00327c8,0xbf597fc7,0xc6e00bf3,0xd5a79147,0x06ca6351,0x14292967,
            0x27b70a85,0x2e1b2138,0x4d2c6dfc,0x53380d13,0x650a7354,0x766a0abb,0x81c2c92e,0x92722c85,
            0xa2bfe8a1,0xa81a664b,0xc24b8b70,0xc76c51a3,0xd192e819,0xd6990624,0xf40e3585,0x106aa070,
            0x19a4c116,0x1e376c08,0x2748774c,0x34b0bcb5,0x391c0cb3,0x4ed8aa4a,0x5b9cca4f,0x682e6ff3,
            0x748f82ee,0x78a5636f,0x84c87814,0x8cc70208,0x90befffa,0xa4506ceb,0xbef9a3f7,0xc67178f2};
        uint32_t w[64];
        for(int i=0;i<16;++i)w[i]=uint32_t(p[4*i])<<24|uint32_t(p[4*i+1])<<16|uint32_t(p[4*i+2])<<8|p[4*i+3];
        for(int i=16;i<64;++i){
            const uint32_t s0=Rotr(w[i-15],7)^Rotr(w[i-15],18)^(w[i-15]>>3);
            const uint32_t s1=Rotr(w[i-2],17)^Rotr(w[i-2],19)^(w[i-2]>>10);
            w[i]=w[i-16]+s0+w[i-7]+s1;
        }
        uint32_t a=h[0],b=h[1],c=h[2],d=h[3],e=h[4],f=h[5],g=h[6],hh=h[7];
        for(int i=0;i<64;++i){
            const uint32_t t1=hh+(Rotr(e,6)^Rotr(e,11)^Rotr(e,25))+((e&f)^(~e&g))+k[i]+w[i];
            const uint32_t t2=(Rotr(a,2)^Rotr(a,13)^Rotr(a,22))+((a&b)^(a&c)^(b&c));
            hh=g;g=f;f=e;e=d+t1;d=c;c=b;b=a;a=t1+t2;
        }
        h[0]+=a;h[1]+=b;h[2]+=c;h[3]+=d;h[4]+=e;h[5]+=f;h[6]+=g;h[7]+=hh;
    }
    void Update(const void* data,uint64_t bytes){
        auto* p=static_cast<const uint8_t*>(data);total+=bytes;
        while(bytes){
            if(!fill && bytes>=64){Compress(p);p+=64;bytes-=64;continue;}
            const uint32_t take=uint32_t(bytes<64-fill?bytes:64-fill);
            std::memcpy(block+fill,p,take);fill+=take;p+=take;bytes-=take;
            if(fill==64){Compress(block);fill=0;}
        }
    }
    std::string Hex() const {              // digest of everything so far; the state is not disturbed
        Sha256 copy=*this;
        const uint64_t bits=copy.total*8;uint8_t pad[72]={0x80};
        const uint32_t padding=(copy.fill<56?56:120)-copy.fill;
        copy.Update(pad,padding);
        uint8_t length[8];for(int i=0;i<8;++i)length[i]=uint8_t(bits>>(56-8*i));
        copy.Update(length,8);
        char out[65];for(int i=0;i<8;++i)std::snprintf(out+8*i,9,"%08x",copy.h[i]);
        return out;
    }
};

// --- The recording RAM disk ------------------------------------------------------
std::map<brook::KRwLock*,std::unique_ptr<std::shared_mutex>> fsLocks;
brook::Process process{};
std::vector<unsigned char> disk;
uint64_t g_operation=0;                    // the clock: nothing else moves time
#ifdef EXT2_WRITE_TRACE_LIBRARY
// test_ext2_crash_prefix records every device write and flush with its bytes.
void (*g_recordHook)(char kind,uint64_t offset,const void* bytes,uint64_t length)=nullptr;
// The speed measurement of test_ext2_replay counts writes without hashing them.
bool g_countOnly=false;
#endif
struct Trace {
    Sha256 writes;                         // 'W' records only
    Sha256 all;                            // 'W' and 'F' (flush) records
    uint64_t records=0,writeRecords=0,flushRecords=0,writeBytes=0,deviceReads=0;
    FILE* dump=nullptr;FILE* checkpoints=nullptr;
    void Header(Sha256& digest,char kind,uint64_t offset,uint64_t length){
        uint8_t header[17];header[0]=uint8_t(kind);
        for(int i=0;i<8;++i){header[1+i]=uint8_t(offset>>(8*i));header[9+i]=uint8_t(length>>(8*i));}
        digest.Update(header,sizeof(header));
    }
    void Record(char kind,uint64_t offset,const void* bytes,uint64_t length){
#ifdef EXT2_WRITE_TRACE_LIBRARY
        if(g_countOnly){if(kind=='W')++writeRecords;else ++flushRecords;return;}
        if(g_recordHook)g_recordHook(kind,offset,bytes,length);
#endif
        if(kind=='W'){Header(writes,kind,offset,length);writes.Update(bytes,length);++writeRecords;writeBytes+=length;}
        else ++flushRecords;
        Header(all,kind,offset,length);all.Update(bytes,length);
        if(dump){
            uint8_t header[17];header[0]=uint8_t(kind);
            for(int i=0;i<8;++i){header[1+i]=uint8_t(offset>>(8*i));header[9+i]=uint8_t(length>>(8*i));}
            assert(std::fwrite(header,1,sizeof(header),dump)==sizeof(header));
            assert(!length || std::fwrite(bytes,1,length,dump)==length);
        }
        ++records;
        if(checkpoints && records%512==0)
            std::fprintf(checkpoints,"%llu %.16s\n",static_cast<unsigned long long>(records),all.Hex().c_str());
    }
} trace;
#ifdef EXT2_WRITE_TRACE_LIBRARY
// test_ext2_checkpoint includes this file for its shims and workload, and
// injects device errors here: a hook returning false fails that write (after
// letting `partial` bytes reach the disk) or that flush.
bool (*g_writeHook)(uint64_t offset,uint64_t bytes,uint64_t* partial)=nullptr;
bool (*g_flushHook)()=nullptr;
// test_ext2_replay: a hook returning false makes that kmalloc or page
// allocation fail.
bool (*g_allocationHook)()=nullptr;
#endif
// The RAM disk and the trace are shared by threads in test_ext2_checkpoint's
// group-commit case (checkpoint I/O runs without the ext2 lock).
std::recursive_mutex diskLock;
int readDisk(brook::Device*,uint64_t offset,void* out,uint64_t bytes){
    std::lock_guard<std::recursive_mutex> guard(diskLock);
    if(offset>disk.size() || bytes>disk.size()-offset)return -5;
    ++trace.deviceReads;std::memcpy(out,disk.data()+offset,bytes);return int(bytes);
}
int writeDisk(brook::Device*,uint64_t offset,const void* in,uint64_t bytes){
    std::lock_guard<std::recursive_mutex> guard(diskLock);
    if(offset>disk.size() || bytes>disk.size()-offset)return -5;
#ifdef EXT2_WRITE_TRACE_LIBRARY
    uint64_t partial=0;
    if(g_writeHook && !g_writeHook(offset,bytes,&partial)){
        std::memcpy(disk.data()+offset,in,partial<bytes?partial:bytes);return -5;
    }
#endif
    trace.Record('W',offset,in,bytes);
    std::memcpy(disk.data()+offset,in,bytes);return int(bytes);
}
// 0 off, 1 on: answer as cryptvol does (stream I/O with 1 MiB transactions).
bool g_streamDevice=false;
int ioctlDisk(brook::Device*,uint32_t command,void*){
    if(!g_streamDevice)return 0;
    if(command==brook::DEVICE_IOCTL_EXT2_STREAM_IO)return 1;
    if(command==brook::DEVICE_IOCTL_PREFERRED_READ_BYTES)return 1<<20;
    if(command==brook::DEVICE_IOCTL_FLUSH)return 0;
    return -95;
}
const brook::DeviceOps diskOps={readDisk,writeDisk,ioctlDisk,nullptr};
void closeNode(brook::Vnode* node){assert(node);auto* object=node->backendObject;node->ops->close(node);brook::kfree(node);if(object)brook::VfsObjectRelease(object);}
}
namespace brook {
bool ProcessCapable(Process* p,UserNamespace* target,unsigned capability) {
    return p && UserNamespaceCapable({p->userNamespace,p->euid,p->egid,p->capabilities.effective},target,capability);
}
extern "C" void KernelPanic(const char* fmt, ...) {
    va_list args;va_start(args, fmt);std::vfprintf(stderr, fmt, args);va_end(args);
    std::fputc('\n', stderr);std::abort();
}
extern "C" void* kmalloc(uint64_t size){
#ifdef EXT2_WRITE_TRACE_LIBRARY
    if(g_allocationHook && !g_allocationHook())return nullptr;
#endif
    // Kernel memory arrives dirty: an uninitialised byte must reach the trace.
    void* p=std::malloc(size);if(p)std::memset(p,0xcc,size);return p;
}
extern "C" void kfree(void* p){std::free(p);}
PhysicalAddress PmmAllocPage(MemTag,uint16_t){
#ifdef EXT2_WRITE_TRACE_LIBRARY
    if(g_allocationHook && !g_allocationHook())return PhysicalAddress(0);
#endif
    void* p=nullptr;assert(posix_memalign(&p,4096,4096)==0);std::memset(p,0xcc,4096);return PhysicalAddress(reinterpret_cast<uint64_t>(p));
}
PhysicalAddress PmmAllocPageAccounted(MemTag tag,uint16_t pid,PmmOwner){return PmmAllocPage(tag,pid);}
void PmmFreePage(PhysicalAddress p){if(p)std::free(reinterpret_cast<void*>(p.raw()));}
void KRwLockInit(KRwLock* lock){*lock={};fsLocks[lock]=std::make_unique<std::shared_mutex>();}
void KRwLockReadLock(KRwLock* lock){fsLocks.at(lock)->lock_shared();}
void KRwLockReadUnlock(KRwLock* lock){fsLocks.at(lock)->unlock_shared();}
void KRwLockWriteLock(KRwLock* lock){fsLocks.at(lock)->lock();lock->writerActive=1;}
void KRwLockWriteUnlock(KRwLock* lock){lock->writerActive=0;fsLocks.at(lock)->unlock();}
bool KRwLockTryWriteLock(KRwLock* lock) {
    if (!fsLocks.at(lock)->try_lock()) return false;
    lock->writerActive=1;
    return true;
}
void FileObjectInit(FileObject* object){*object={};}
int FileObjectRead(FileObject*,Vnode* vn,void* out,uint64_t bytes,uint64_t* offset){return vn->ops->read(vn,out,bytes,offset);}
int FileObjectReadTagged(FileObject* object,Vnode* vn,void* out,uint64_t bytes,uint64_t* offset,UsbReadSource) {
    return FileObjectRead(object,vn,out,bytes,offset);
}
int FileObjectWrite(FileObject*,Vnode* vn,const void* in,uint64_t bytes,uint64_t* offset){return vn->ops->write(vn,in,bytes,offset);}
int FileObjectTruncateUnmapped(FileObject*,Vnode* vn,uint64_t size){return vn->ops->truncate(vn,size);}
int FileObjectGrowMapped(FileObject*,Vnode*,uint64_t){assert(false);return -95;}
void FileObjectDispose(FileObject*){}
Process* ProcessCurrent(){return &process;}
int ProcessFsMask(Process*){return 022;}
CredentialIds ProcessReadIds(Process* p,bool group){return group?CredentialIds{p->gid,p->egid,p->sgid}:CredentialIds{p->uid,p->euid,p->suid};}
FileCredentialAccess ProcessFileAccess(Process* p,uint32_t owner,uint32_t group,uint16_t mode,bool realIds){
    auto uid=realIds?p->uid:p->euid;auto gid=realIds?p->gid:p->egid;
    bool root=uid==0;uint8_t bits=root?7:uid==owner?(mode>>6)&7:gid==group?(mode>>3)&7:mode&7;
    return {root,uid==owner,gid==group,bits};
}
int ProcessCheckFileAccess(Process* p,uint32_t owner,uint32_t group,uint16_t mode,uint8_t required,bool realIds){
    auto access=ProcessFileAccess(p,owner,group,mode,realIds);
    return (access.permissions&required)==required?0:-13;
}
uint8_t ProcessFilePermissions(Process* p,uint32_t owner,uint32_t group,uint16_t mode){return ProcessFileAccess(p,owner,group,mode).permissions;}
uint32_t FilePageCacheAllocateNamespace(){static uint32_t next=0;return ++next;}
// Time is a function of the operation number alone, so the number of clock
// reads (which changes with the number of device reads) cannot reach the disk.
// One second per four operations: neighbouring operations often share a
// timestamp, which is the case where an inode write is skipped or merged.
// The nanosecond clock (the queue's age) advances 4 ms per operation, so the
// 1 s age limit is 250 operations.
uint64_t RtcNow(){return 1792627200+g_operation/4;}
uint64_t RtcNowNs(){return (g_operation+1)*4000000ull;}
int DeviceFlush(Device*){
    std::lock_guard<std::recursive_mutex> guard(diskLock);
#ifdef EXT2_WRITE_TRACE_LIBRARY
    if(g_flushHook && !g_flushHook())return -5;
#endif
    trace.Record('F',0,nullptr,0);return 0;
}
extern "C" int DeviceWrite(Device* device,uint64_t offset,const void* bytes,uint64_t size){return device->ops->write(device,offset,bytes,size);}
extern "C" void SerialPrintf(const char*,...){}
extern "C" void KPrintf(const char*,...){}
void SerialPuts(const char*){}
}

using namespace brook;
namespace {
Ext2Mount* g_mount=nullptr;
Device g_device{&diskOps,"host-ext2-write-trace",DeviceType::Block,nullptr};

VfsObject* Child(VfsObject* dir,const char* name){
    VfsObject* out=nullptr;int e=Ext2ObjectChild(dir,name,&out);return e?nullptr:out;
}

// --- The model ---------------------------------------------------------------------
struct Inode {
    std::vector<uint8_t> data;             // regular file contents
    bool symlink=false;std::string target;
    // A file with a block mapped through the triply indirect tree: too large
    // to model densely. Only the far extent is checked, when it is written.
    bool sparse=false;
};
struct Dir {
    int parent=-1;std::string name;VfsObject* object=nullptr;bool live=false;
    std::map<std::string,std::shared_ptr<Inode>> files;
    std::set<int> children;
};
enum Op : unsigned {
    OpCreate,OpWrite,OpAppend,OpOverwrite,OpTruncate,OpRenameWithin,OpRenameAcross,OpReplace,OpUnlink,
    OpMkdir,OpRmdir,OpSymlink,OpLink,OpFallocate,OpRead,OpReaddir,OpStat,OpChmod,OpChown,OpTimes,
    OpFsync,OpBackground,OpBigAppend,OpFarWrite,OpUnlinkOpen,OpRenameDir,OpReadlink,OpCount
};
const char* const opNames[OpCount]={
    "create","write","append","overwrite","truncate","rename-within","rename-across","replace","unlink",
    "mkdir","rmdir","symlink","link","fallocate","read","readdir","stat","chmod","chown","times",
    "fsync","background","big-append","far-write","unlink-open","rename-dir","readlink"};
// Weights sum to 1000.
const unsigned opWeights[OpCount]={
    131,110,90,40,60,70,70,40,80,
    25,20,25,30,30,60,15,20,10,8,10,
    3,6,22,5,8,7,5};

struct Workload {
    std::mt19937_64 rng{0x42726f6f6b4d33ull};  // fixed seed
    std::vector<Dir> dirs;
    uint64_t counter=0,liveBytes=0;
    unsigned done[OpCount]{};
    uint32_t blockSize=0;

    uint64_t Rand(uint64_t n){return n?rng()%n:0;}   // no <random> distributions: they differ between libraries
    std::vector<int> LiveDirs(){std::vector<int> out;for(size_t i=0;i<dirs.size();++i)if(dirs[i].live)out.push_back(int(i));return out;}
    // Two directories take most of the files so that they span many blocks.
    int PickDir(){
        auto live=LiveDirs();
        if(live.size()>2 && Rand(100)<55)return live[1+Rand(2)];
        return live[Rand(live.size())];
    }
    bool PickFile(int& dir,std::string& name,bool regular,bool dense=true){
        for(int attempt=0;attempt<24;++attempt){
            dir=PickDir();auto& files=dirs[dir].files;
            if(files.empty())continue;
            auto it=std::next(files.begin(),long(Rand(files.size())));
            if(regular && (it->second->symlink || (dense && it->second->sparse)))continue;
            name=it->first;return true;
        }
        return false;
    }
    std::string NewName(const char* stem="f"){
        const uint64_t n=counter++;char buffer[300];
        switch(Rand(10)){
        case 0:case 1:case 2:std::snprintf(buffer,sizeof(buffer),"%s%llu",stem,static_cast<unsigned long long>(n));break;
        case 3:{                              // long: up to 200 bytes
            int length=std::snprintf(buffer,sizeof(buffer),"%s%llu_",stem,static_cast<unsigned long long>(n));
            const int want=60+int(Rand(140));
            while(length<want){buffer[length]=char('a'+(length*7+n)%26);++length;}
            buffer[length]=0;break;
        }
        default:std::snprintf(buffer,sizeof(buffer),"sharedassets_%s_%06llu_%08x.bundle",stem,
                              static_cast<unsigned long long>(n),uint32_t(n*2654435761u^0x9e3779b9u));
        }
        return buffer;
    }
    Vnode* Open(int dir,const std::string& name,int flags){
        auto* child=Child(dirs[dir].object,name.c_str());assert(child);
        int e=0;Vnode* node=Ext2ObjectOpen(child,flags,&e);assert(node && !e);
        VfsObjectRelease(child);return node;
    }
    // As the kernel's FileObjectWrite does: at most FileObject::writeBurst per
    // backend call, 64 KiB or (cryptvol) 1 MiB.
    void WriteRaw(Vnode* node,const uint8_t* bytes,uint64_t offset,uint64_t length){
        const uint64_t burst=g_streamDevice?1u<<20:65536u;
        while(length){
            const uint64_t chunk=length<burst?length:burst;uint64_t at=offset;
            const int r=node->ops->write(node,bytes,chunk,&at);
            assert(r==int(chunk) && at==offset+chunk);
            bytes+=chunk;offset+=chunk;length-=chunk;
        }
    }
    void WriteAt(Vnode* node,Inode& inode,uint64_t offset,uint64_t length){
        std::vector<uint8_t> bytes(length);
        for(uint64_t i=0;i<length;i+=8){const uint64_t word=rng();std::memcpy(bytes.data()+i,&word,length-i<8?length-i:8);}
        WriteRaw(node,bytes.data(),offset,length);
        if(inode.data.size()<offset+length){liveBytes+=offset+length-inode.data.size();inode.data.resize(offset+length);}
        std::memcpy(inode.data.data()+offset,bytes.data(),length);
    }
    uint64_t Length(){
        switch(Rand(12)){
        case 0:return 0;
        case 1:case 2:case 3:case 4:return 1+Rand(4000);
        case 5:case 6:return 1+Rand(70000);
        case 7:return blockSize*(1+Rand(24));            // whole blocks
        case 8:return 65536*(1+Rand(3));                 // the batched append path without the queue
        case 9:return 65536+Rand(200000);
        default:return 1+Rand(20000);
        }
    }
    void Verify(int dir,const std::string& name){
        auto& inode=*dirs[dir].files.at(name);
        auto* child=Child(dirs[dir].object,name.c_str());assert(child);
        VnodeStat st{};assert(!child->ops->stat(child,&st));
        if(inode.symlink){
            char target[300];const int r=Ext2ObjectReadlink(child,target,sizeof(target));
            assert(r==int(inode.target.size()) && !std::memcmp(target,inode.target.data(),inode.target.size()));
            VfsObjectRelease(child);return;
        }
        VfsObjectRelease(child);
        if(inode.sparse)return;
        assert(st.size==inode.data.size());
        Vnode* node=Open(dir,name,VFS_O_READ);
        std::vector<uint8_t> out(inode.data.size()+16);
        uint64_t offset=0;
        while(offset<inode.data.size()){
            uint64_t chunk=1+Rand(65536);                 // unaligned pieces of every size
            const uint64_t before=offset;
            const int r=node->ops->read(node,out.data()+offset,chunk,&offset);
            assert(r>0 && offset==before+uint64_t(r));
        }
        uint64_t end=offset;assert(node->ops->read(node,out.data(),16,&end)==0);
        assert(offset==inode.data.size() && !std::memcmp(out.data(),inode.data.data(),inode.data.size()));
        closeNode(node);
    }
    void Drop(std::shared_ptr<Inode>& inode){
        if(inode.use_count()==1 && !inode->symlink && !inode->sparse)liveBytes-=inode->data.size();
    }
    bool InSubtree(int dir,int root){for(;dir>=0;dir=dirs[dir].parent)if(dir==root)return true;return false;}

    void Create(){
        const int dir=PickDir();const std::string name=NewName();
        int e=0;Vnode* node=Ext2ObjectCreate(dirs[dir].object,name.c_str(),VFS_O_WRITE,0644,&e);assert(node && !e);
        auto inode=std::make_shared<Inode>();
        uint64_t length=Length();if(length>300000)length=300000;
        WriteAt(node,*inode,0,length);
        closeNode(node);dirs[dir].files[name]=inode;
    }
    bool Mutate(Op op){
        int dir;std::string name;
        if(!PickFile(dir,name,true))return false;
        auto& inode=*dirs[dir].files.at(name);
        Vnode* node=Open(dir,name,VFS_O_WRITE);
        const uint64_t size=inode.data.size();
        if(op==OpWrite){
            uint64_t offset=Rand(size+1);
            if(Rand(3)==0)offset&=~uint64_t(blockSize-1);
            if(Rand(16)==0)offset=size+Rand(3*blockSize);  // leaves a hole after the old end
            uint64_t length=1+Length()%40000;
            if(offset+length>(1u<<20))length=offset<(1u<<20)?(1u<<20)-offset:1;
            WriteAt(node,inode,offset,length);
        } else if(op==OpAppend){
            uint64_t length=Length();if(!length)length=1;
            if(size+length>(1u<<20))length=1+Rand(4096);
            WriteAt(node,inode,size,length);
        } else if(op==OpOverwrite){
            WriteAt(node,inode,0,size?size:1+Rand(8192));
        } else if(op==OpTruncate){
            uint64_t target;
            switch(Rand(6)){
            case 0:target=0;break;
            case 1:target=size+Rand(40*blockSize);break;   // grow: a sparse tail
            case 2:target=Rand(size+1)&~uint64_t(blockSize-1);break;
            default:target=Rand(size+1);
            }
            if(target>(1u<<20))target=1u<<20;
            assert(!node->ops->truncate(node,target));
            if(target<size)liveBytes-=size-target;else liveBytes+=target-size;
            inode.data.resize(target);                     // zero-filled growth
        } else if(op==OpFallocate){
            // Holes inside the size: grow sparsely first when there is none.
            if(size<8*blockSize){
                const uint64_t grown=size+blockSize*(8+Rand(64));
                assert(!node->ops->truncate(node,grown));liveBytes+=grown-size;inode.data.resize(grown);
            }
            const uint64_t now=inode.data.size();
            const uint64_t offset=Rand(now);const uint64_t length=1+Rand(now-offset);
            uint64_t reached=0;
            assert(!node->ops->fallocate(node,offset,length,&reached) && reached==offset+length);
        }
        closeNode(node);
        if(Rand(4)==0)Verify(dir,name);
        return true;
    }
    bool Rename(Op op){
        int dir;std::string name;
        if(!PickFile(dir,name,false))return false;
        int target=dir;
        if(op!=OpRenameWithin){
            auto live=LiveDirs();if(live.size()<2)return false;
            do target=live[Rand(live.size())];while(op==OpRenameAcross && target==dir);
        }
        std::string newName;
        if(op==OpReplace){
            // Over an existing name: a regular file or a symlink, never itself.
            auto& files=dirs[target].files;if(files.empty())return false;
            auto it=std::next(files.begin(),long(Rand(files.size())));
            if(target==dir && it->first==name)return false;
            if(it->second==dirs[dir].files.at(name))return false;   // two names of one inode: a no-op in POSIX
            newName=it->first;Drop(it->second);
        } else newName=NewName("r");
        assert(!Ext2ObjectRename(dirs[dir].object,name.c_str(),dirs[target].object,newName.c_str()));
        auto inode=dirs[dir].files.at(name);
        dirs[dir].files.erase(name);dirs[target].files[newName]=inode;
        if(Rand(4)==0)Verify(target,newName);
        return true;
    }
    bool Unlink(){
        int dir;std::string name;
        if(!PickFile(dir,name,false))return false;
        assert(!Ext2ObjectRemove(dirs[dir].object,name.c_str(),false));
        Drop(dirs[dir].files.at(name));dirs[dir].files.erase(name);
        return true;
    }
    bool UnlinkOpen(){
        int dir;std::string name;
        if(!PickFile(dir,name,true))return false;
        std::shared_ptr<Inode> inode=dirs[dir].files.at(name);
        Vnode* node=Open(dir,name,VFS_O_WRITE);
        assert(!Ext2ObjectRemove(dirs[dir].object,name.c_str(),false));
        dirs[dir].files.erase(name);
        const uint64_t offset=Rand(inode->data.size()+1),length=1+Rand(9000);
        if(inode.use_count()>1)WriteAt(node,*inode,offset,length);   // another name keeps the inode
        else {
            // The orphan stays writable and readable until its last close.
            liveBytes-=inode->data.size();
            std::vector<uint8_t> bytes(length);for(auto& b:bytes)b=uint8_t(rng());
            WriteRaw(node,bytes.data(),offset,bytes.size());
            std::vector<uint8_t> back(bytes.size());uint64_t at=offset;
            assert(node->ops->read(node,back.data(),back.size(),&at)==int(back.size()) && back==bytes);
        }
        closeNode(node);
        return true;
    }
    int Mkdir(int parent=-1){
        if(parent<0){auto live=LiveDirs();parent=live[Rand(live.size())];}
        const std::string name=NewName("d");
        assert(!Ext2ObjectMkdir(dirs[parent].object,name.c_str(),0755));
        Dir dir;dir.parent=parent;dir.name=name;dir.live=true;
        dir.object=Child(dirs[parent].object,name.c_str());assert(dir.object);
        dirs.push_back(dir);dirs[parent].children.insert(int(dirs.size()-1));
        return int(dirs.size()-1);
    }
    void Rmdir(){
        int victim=-1;
        for(size_t i=3;i<dirs.size();++i)
            if(dirs[i].live && dirs[i].files.empty() && dirs[i].children.empty()){victim=int(i);if(Rand(2))break;}
        if(victim<0)victim=Mkdir();        // none empty: make one and remove it
        auto& dir=dirs[victim];
        VfsObjectRelease(dir.object);dir.object=nullptr;
        assert(!Ext2ObjectRemove(dirs[dir.parent].object,dir.name.c_str(),true));
        dirs[dir.parent].children.erase(victim);dir.live=false;
    }
    bool RenameDir(){
        auto live=LiveDirs();
        int dir=-1,target=-1;
        for(int attempt=0;attempt<16 && dir<0;++attempt){
            const int candidate=live[Rand(live.size())],parent=live[Rand(live.size())];
            if(candidate<3 || InSubtree(parent,candidate))continue;
            dir=candidate;target=parent;
        }
        if(dir<0)return false;
        const std::string name=NewName("d");
        assert(!Ext2ObjectRename(dirs[dirs[dir].parent].object,dirs[dir].name.c_str(),dirs[target].object,name.c_str()));
        dirs[dirs[dir].parent].children.erase(dir);dirs[target].children.insert(dir);
        dirs[dir].parent=target;dirs[dir].name=name;
        return true;
    }
    void Symlink(){
        const int dir=PickDir();const std::string name=NewName("l");
        auto inode=std::make_shared<Inode>();inode->symlink=true;
        // Under 60 bytes the target lives in the inode; longer ones take a block.
        const unsigned length=Rand(2)?1+unsigned(Rand(59)):60+unsigned(Rand(190));
        for(unsigned i=0;i<length;++i)inode->target.push_back(i%17==16?'/':char('a'+Rand(26)));
        assert(!Ext2ObjectSymlink(dirs[dir].object,inode->target.c_str(),name.c_str()));
        dirs[dir].files[name]=inode;
    }
    bool Link(){
        int dir;std::string name;
        if(!PickFile(dir,name,true,false))return false;
        const int target=PickDir();const std::string newName=NewName("h");
        auto* source=Child(dirs[dir].object,name.c_str());assert(source);
        assert(!Ext2ObjectLink(dirs[target].object,source,newName.c_str()));
        VfsObjectRelease(source);
        dirs[target].files[newName]=dirs[dir].files.at(name);
        return true;
    }
    bool Metadata(Op op){
        int dir;std::string name;
        if(!PickFile(dir,name,true,false))return false;
        auto* child=Child(dirs[dir].object,name.c_str());assert(child);
        if(op==OpStat){}
        else if(op==OpChmod)assert(!Ext2ObjectChmod(child,uint16_t(0600|Rand(0200))));
        else if(op==OpChown)assert(!Ext2ObjectChown(child,uint32_t(Rand(70000)),uint32_t(Rand(70000))));
        else {
            VnodeTime times[2]={{int64_t(1700000000+Rand(1000000)),0},{int64_t(1700000000+Rand(1000000)),0}};
            if(Rand(3)==0)times[0].nsec=VFS_UTIME_OMIT;
            if(Rand(3)==0)times[1].nsec=VFS_UTIME_NOW;
            assert(!Ext2ObjectTimes(child,times));
        }
        VnodeStat st{};assert(!child->ops->stat(child,&st));
        VfsObjectRelease(child);
        return true;
    }
    void Readdir(){
        const int dir=PickDir();
        int e=0;Vnode* node=Ext2ObjectOpen(dirs[dir].object,0,&e);assert(node && !e);
        std::set<std::string> names,expected;DirEntry entry{};uint32_t cookie=0;
        while(node->ops->readdir(node,&entry,&cookie)==1)assert(names.insert(entry.name).second);
        node->ops->close(node);kfree(node);
        names.erase(".");names.erase("..");
        if(dir==0)names.erase("lost+found");
        for(auto& file:dirs[dir].files)expected.insert(file.first);
        for(int child:dirs[dir].children)expected.insert(dirs[child].name);
        assert(names==expected);
        for(int i=0;i<4;++i)assert(!Child(dirs[dir].object,("absent_"+std::to_string(Rand(1000))).c_str()));
    }
    // One file per run grows through the singly into the doubly indirect tree.
    void BigAppend(){
        auto& files=dirs[0].files;
        const uint64_t cap=blockSize==4096?6u<<20:2u<<20;
        if(!files.count("big")){
            int e=0;Vnode* node=Ext2ObjectCreate(dirs[0].object,"big",VFS_O_WRITE,0644,&e);assert(node && !e);
            closeNode(node);files["big"]=std::make_shared<Inode>();
        }
        auto& inode=*files.at("big");
        Vnode* node=Open(0,"big",VFS_O_WRITE);
        if(inode.data.size()>cap){
            const uint64_t target=Rand(cap/2);
            assert(!node->ops->truncate(node,target));liveBytes-=inode.data.size()-target;inode.data.resize(target);
        }
        WriteAt(node,inode,inode.data.size(),(blockSize==4096?300000:100000)+Rand(400000));
        closeNode(node);
        if(Rand(8)==0)Verify(0,"big");
    }
    // A sparse file with one extent mapped through the triply indirect tree.
    void FarWrite(){
        const uint64_t pointers=blockSize/4;
        const uint64_t offset=(12+pointers+pointers*pointers+Rand(3*pointers))*blockSize+Rand(blockSize);
        const std::string name=NewName("far");
        int e=0;Vnode* node=Ext2ObjectCreate(dirs[0].object,name.c_str(),VFS_O_WRITE|VFS_O_READWRITE,0644,&e);assert(node && !e);
        std::vector<uint8_t> bytes(1+Rand(3*blockSize));for(auto& b:bytes)b=uint8_t(rng());
        WriteRaw(node,bytes.data(),offset,bytes.size());
        std::vector<uint8_t> back(bytes.size());uint64_t at=offset;
        assert(node->ops->read(node,back.data(),back.size(),&at)==int(back.size()) && back==bytes);
        at=offset-blockSize*5;                                // a hole reads as zeros
        assert(node->ops->read(node,back.data(),16,&at)==16 && !back[0] && !back[15]);
        closeNode(node);
        auto inode=std::make_shared<Inode>();inode->sparse=true;dirs[0].files[name]=inode;
    }
    void Sync(){
        // Alternately a whole-mount sync and one file's fsync.
        int dir;std::string name;
        if(Rand(2) && PickFile(dir,name,true,false)){
            Vnode* node=Open(dir,name,VFS_O_READ);assert(!node->ops->fsync(node));closeNode(node);
        } else assert(!Ext2FsSync(g_mount));
    }
    // What the ext2-writeback worker does: drain a queue whose oldest record
    // is 1 s old; every fourth call is its 5 s safety pass.
    void Background(){
        KRwLockWriteLock(&g_ext2Lock);
        assert(!Ext2BackgroundMaybeSync(g_mount,RtcNowNs(),done[OpBackground]%4==3));
        KRwLockWriteUnlock(&g_ext2Lock);
    }

    void Run(unsigned operations){
        blockSize=g_mount->blockSize;
        Dir root;root.live=true;
        assert(!Ext2RootObject(g_mount,0,&root.object));
        dirs.push_back(root);
        Mkdir(0);Mkdir(0);Mkdir(1);Mkdir(0);
        for(g_operation=1;g_operation<=operations;++g_operation){
            unsigned pick=unsigned(Rand(1000));Op op=OpCreate;
            for(unsigned i=0;i<OpCount;++i){if(pick<opWeights[i]){op=Op(i);break;}pick-=opWeights[i];}
            // Keep the volume from filling: above the budget, creation and
            // growth turn into removal.
            if(liveBytes>(40u<<20) && (op==OpCreate || op==OpAppend || op==OpWrite || op==OpBigAppend))op=OpUnlink;
            if(LiveDirs().size()>24 && op==OpMkdir)op=OpRmdir;
            bool ok=true;
            switch(op){
            case OpCreate:Create();break;
            case OpWrite:case OpAppend:case OpOverwrite:case OpTruncate:case OpFallocate:ok=Mutate(op);break;
            case OpRenameWithin:case OpRenameAcross:case OpReplace:ok=Rename(op);break;
            case OpUnlink:ok=Unlink();break;
            case OpUnlinkOpen:ok=UnlinkOpen();break;
            case OpMkdir:Mkdir();break;
            case OpRmdir:Rmdir();break;
            case OpRenameDir:ok=RenameDir();break;
            case OpSymlink:Symlink();break;
            case OpLink:ok=Link();break;
            case OpRead:case OpReadlink:{int dir;std::string name;ok=PickFile(dir,name,false);if(ok)Verify(dir,name);break;}
            case OpReaddir:Readdir();break;
            case OpStat:case OpChmod:case OpChown:case OpTimes:ok=Metadata(op);break;
            case OpFsync:Sync();break;
            case OpBackground:Background();break;
            case OpBigAppend:BigAppend();break;
            case OpFarWrite:FarWrite();break;
            default:assert(false);
            }
            if(!ok){Create();op=OpCreate;}     // nothing suitable to act on yet
            ++done[op];
        }
        // Everything the model holds, read back through the caches and the queue.
        for(size_t i=0;i<dirs.size();++i){
            if(!dirs[i].live)continue;
            std::vector<std::string> names;for(auto& file:dirs[i].files)names.push_back(file.first);
            for(auto& name:names)Verify(int(i),name);
        }
        for(auto& dir:dirs)if(dir.live){VfsObjectRelease(dir.object);dir.object=nullptr;}
    }
};

std::vector<unsigned char> ReadFile(const char* path){
    std::ifstream input(path,std::ios::binary);
    if(!input){std::fprintf(stderr,"cannot read %s\n",path);std::exit(2);}
    return std::vector<unsigned char>((std::istreambuf_iterator<char>(input)),std::istreambuf_iterator<char>());
}

int RunMode(int argc,char** argv){
    if(argc<4){std::fprintf(stderr,"usage: %s run <fixture.img> <mode 0|1|2> [--dump f] [--checkpoints f]\n",argv[0]);return 2;}
    const int mode=std::atoi(argv[3]);           // 0 direct, 1 write-behind queue, 2 cryptvol stream device
    const bool queue=mode==1;g_streamDevice=mode==2;
    for(int i=4;i+1<argc;i+=2){
        if(!std::strcmp(argv[i],"--dump"))trace.dump=std::fopen(argv[i+1],"wb");
        else if(!std::strcmp(argv[i],"--checkpoints"))trace.checkpoints=std::fopen(argv[i+1],"w");
        else {std::fprintf(stderr,"unknown option %s\n",argv[i]);return 2;}
    }
    disk=ReadFile(argv[2]);
    Sha256 fixture;fixture.Update(disk.data(),disk.size());
    // 2 MiB, so that the queue fills (and drains in the caller) between syncs.
    g_ext2WritebackMiB=queue?2:0;
    g_ext2Devices[0]=&g_device;void* priv=nullptr;assert(Ext2FsMount(0,&priv));
    g_mount=static_cast<Ext2Mount*>(priv);g_mount->skipPermChecks=true;
    assert(!!g_mount->writeback.bytes==queue);
    const uint32_t blockSize=g_mount->blockSize;
    Workload workload;
    workload.Run(5000);
    const auto capacityDrains=g_mount->writeback.capacityDrains;
    const auto merges=g_mount->writeback.merges;
    ++g_operation;
    assert(Ext2FsUnmount(g_mount)==0);g_mount=nullptr;
    for(unsigned i=0;i<OpCount;++i)assert(workload.done[i]);   // every kind of operation ran
    // The queue merged records, and (4 KiB blocks) filled and was drained by
    // the writer. With 1 KiB blocks the automatic sync after every 256
    // allocations always drains it first.
    if(queue)assert(merges && (capacityDrains || blockSize!=4096));
    if(trace.dump)std::fclose(trace.dump);
    if(trace.checkpoints)std::fclose(trace.checkpoints);
    std::ofstream((std::string(argv[2])+".out").c_str(),std::ios::binary)
        .write(reinterpret_cast<const char*>(disk.data()),std::streamsize(disk.size()));
    std::printf("block=%u mode=%d fixture=%s records=%llu writes=%llu flushes=%llu write-bytes=%llu "
                "writes-sha256=%s trace-sha256=%s\n",blockSize,mode,fixture.Hex().c_str(),
                static_cast<unsigned long long>(trace.records),static_cast<unsigned long long>(trace.writeRecords),
                static_cast<unsigned long long>(trace.flushRecords),static_cast<unsigned long long>(trace.writeBytes),
                trace.writes.Hex().c_str(),trace.all.Hex().c_str());
    std::fprintf(stderr,"device reads %llu; queue merges %llu, capacity drains %llu;",
                 static_cast<unsigned long long>(trace.deviceReads),static_cast<unsigned long long>(merges),
                 static_cast<unsigned long long>(capacityDrains));
    for(unsigned i=0;i<OpCount;++i)std::fprintf(stderr," %s %u",opNames[i],workload.done[i]);
    std::fputc('\n',stderr);
    return 0;
}

struct DumpRecord{char kind;uint64_t offset,length;std::vector<uint8_t> bytes;};
bool NextRecord(FILE* file,DumpRecord& out){
    uint8_t header[17];
    if(std::fread(header,1,sizeof(header),file)!=sizeof(header))return false;
    out.kind=char(header[0]);out.offset=out.length=0;
    for(int i=0;i<8;++i){out.offset|=uint64_t(header[1+i])<<(8*i);out.length|=uint64_t(header[9+i])<<(8*i);}
    out.bytes.resize(out.length);
    assert(std::fread(out.bytes.data(),1,out.length,file)==out.length);
    return true;
}
int CompareMode(int argc,char** argv){
    if(argc!=4){std::fprintf(stderr,"usage: %s compare <dump A> <dump B>\n",argv[0]);return 2;}
    FILE* a=std::fopen(argv[2],"rb");FILE* b=std::fopen(argv[3],"rb");
    if(!a || !b){std::fprintf(stderr,"cannot open the dumps\n");return 2;}
    DumpRecord ra,rb;
    for(uint64_t index=0;;++index){
        const bool hasA=NextRecord(a,ra),hasB=NextRecord(b,rb);
        if(!hasA && !hasB){std::printf("identical: %llu records\n",static_cast<unsigned long long>(index));return 0;}
        if(hasA!=hasB){
            auto& r=hasA?ra:rb;
            std::printf("record %llu: only in %s: %c offset=%llu length=%llu\n",static_cast<unsigned long long>(index),
                        hasA?"A":"B",r.kind,static_cast<unsigned long long>(r.offset),static_cast<unsigned long long>(r.length));
            return 1;
        }
        if(ra.kind==rb.kind && ra.offset==rb.offset && ra.length==rb.length && ra.bytes==rb.bytes)continue;
        std::printf("record %llu differs\n  A: %c offset=%llu (block %llu +%llu) length=%llu\n  B: %c offset=%llu (block %llu +%llu) length=%llu\n",
                    static_cast<unsigned long long>(index),
                    ra.kind,static_cast<unsigned long long>(ra.offset),static_cast<unsigned long long>(ra.offset/4096),
                    static_cast<unsigned long long>(ra.offset%4096),static_cast<unsigned long long>(ra.length),
                    rb.kind,static_cast<unsigned long long>(rb.offset),static_cast<unsigned long long>(rb.offset/4096),
                    static_cast<unsigned long long>(rb.offset%4096),static_cast<unsigned long long>(rb.length));
        if(ra.kind==rb.kind && ra.offset==rb.offset && ra.length==rb.length)
            for(uint64_t i=0;i<ra.length;++i)if(ra.bytes[i]!=rb.bytes[i]){
                std::printf("  first differing byte at +%llu: A=%02x B=%02x\n",static_cast<unsigned long long>(i),ra.bytes[i],rb.bytes[i]);
                break;
            }
        return 1;
    }
}
}

#ifndef EXT2_WRITE_TRACE_LIBRARY
int main(int argc,char** argv){
    if(argc>=2 && !std::strcmp(argv[1],"run"))return RunMode(argc,argv);
    if(argc>=2 && !std::strcmp(argv[1],"compare"))return CompareMode(argc,argv);
    std::fprintf(stderr,"usage: %s run|compare ...\n",argv[0]);
    return 2;
}
#endif
