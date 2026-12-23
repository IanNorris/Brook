// Replays a text list of file operations against the ext2 driver on a RAM disk
// and records every device write and flush, so that a second implementation
// (the port to Rust) can be held to the same results, the same tree and the
// same write order.
//
// The driver is reached only through its VfsFsOps, VnodeOps and VfsObjectOps
// tables and the functions of ext2_vfs.h; the few places that need driver
// internals are in the Driver namespace below. A Rust driver replaces that
// namespace, nothing else.
//
//   test_ext2_replay replay <image> <operations> <out-dir> <mode> [--fail-allocation N] [--fail-write N]
//       Writes <out-dir>/final.img, results.txt (one result per line of the
//       operation list) and log.bin (see Recorder).
//   test_ext2_replay walk <image> <0|1 change it> <out image>
//       For damaged images: mount, read everything, optionally create and
//       remove files, unmount. Refusing is as good as surviving.
//   test_ext2_replay bounds <image>
//       Counts per group that a mounted volume must never have: the searches
//       for a free bit may not leave the bitmap (address sanitizer build).
//   test_ext2_replay bench <image> <mode>
//       Prints operations per second and device commands per operation.
//
// run.py documents the operation list and owns every judgement.
#define EXT2_WRITE_TRACE_LIBRARY
#include "../test_ext2_write_trace/main.cpp"
#include <chrono>
#include <functional>
#include <sstream>

namespace {
// --- Everything that knows which driver is under test ------------------------------
namespace Driver {
const VfsFsOps& Operations(){return g_ext2FsOps;}
void Configure(int mode){g_ext2WritebackMiB=mode==1?2:0;g_streamDevice=mode==2;}
// The five-second safety pass of the ext2-writeback worker.
int Background(void* mount){
    KRwLockWriteLock(&g_ext2Lock);
    const int error=Ext2BackgroundMaybeSync(static_cast<Ext2Mount*>(mount),RtcNowNs(),true);
    KRwLockWriteUnlock(&g_ext2Lock);return error;
}
}

constexpr uint64_t DirectBurst=64*1024,StreamBurst=1024*1024;   // FileObject::writeBurst
constexpr int IoError=-5,BadHandle=-9,BadCommand=-10000;

// log.bin: records of a kind byte, two little-endian 64-bit numbers and data.
//   'W' offset length bytes   a device write
//   'F' 0 0                   a device flush
//   'O' line result           the operation on that line has returned
FILE* g_log=nullptr;
void LogRecord(char kind,uint64_t first,const void* bytes,uint64_t second,uint64_t stored){
    if(!g_log)return;
    uint8_t header[17];header[0]=uint8_t(kind);
    for(int i=0;i<8;++i){header[1+i]=uint8_t(first>>(8*i));header[9+i]=uint8_t(second>>(8*i));}
    assert(std::fwrite(header,1,sizeof(header),g_log)==sizeof(header));
    assert(!stored || std::fwrite(bytes,1,stored,g_log)==stored);
}
void RecordDevice(char kind,uint64_t offset,const void* bytes,uint64_t length){LogRecord(kind,offset,bytes,length,length);}

long g_allocationsLeft=-1,g_writesLeft=-1;
bool FailOneAllocation(){return g_allocationsLeft<0 || g_allocationsLeft--!=0;}
bool FailOneWrite(uint64_t,uint64_t,uint64_t* partial){*partial=0;return g_writesLeft<0 || g_writesLeft--!=0;}

// The bytes of a write depend on the seed and the file offset only, so run.py
// can compute them without the log.
uint8_t PatternByte(uint32_t seed,uint64_t offset){
    const uint64_t word=(offset>>3)*0x9e3779b97f4a7c15ull^uint64_t(seed)*0xc2b2ae3d27d4eb4full;
    return uint8_t(word>>(8*(offset&7)))^uint8_t(word>>61);
}
std::vector<uint8_t> Pattern(uint32_t seed,uint64_t offset,uint64_t length){
    std::vector<uint8_t> bytes(length);
    for(uint64_t i=0;i<length;++i)bytes[i]=PatternByte(seed,offset+i);
    return bytes;
}

struct Session {
    void* mount=nullptr;VfsObject* root=nullptr;uint64_t burst=DirectBurst;
    std::map<std::string,Vnode*> open;
    std::vector<uint8_t> fixedBytes;   // Bench: write these, so that making a pattern is not measured
    std::vector<uint8_t> readBuffer;
    const VfsFsOps& ops=Driver::Operations();

    bool Mount(int mode){
        Driver::Configure(mode);burst=mode==2?StreamBurst:DirectBurst;
        assert(Ext2BindDevice(0,&g_device));
        if(!ops.mount(0,&mount))return false;
        if(ops.root_object(mount,0,&root)){root=nullptr;return false;}
        return true;
    }
    int Unmount(){
        for(auto& [name,node]:open)closeNode(node);
        open.clear();
        if(root)VfsObjectRelease(root);
        root=nullptr;
        return ops.unmount(mount);
    }
    // The object of a path's parent directory, and the last name.
    int Parent(const std::string& path,VfsObject** out,std::string* leaf){
        VfsObject* current=root;VfsObjectRetain(current);
        size_t at=1;
        for(;;){
            const size_t slash=path.find('/',at);
            if(slash==std::string::npos)break;
            VfsObject* next=nullptr;
            const int error=current->ops->lookup(current,path.substr(at,slash-at).c_str(),&next,false);
            VfsObjectRelease(current);
            if(error)return error;
            current=next;at=slash+1;
        }
        *out=current;*leaf=path.substr(at);return 0;
    }
    int Object(const std::string& path,VfsObject** out){
        if(path=="/"){VfsObjectRetain(root);*out=root;return 0;}
        VfsObject* parent=nullptr;std::string leaf;
        if(int error=Parent(path,&parent,&leaf))return error;
        const int error=parent->ops->lookup(parent,leaf.c_str(),out,false);
        VfsObjectRelease(parent);return error;
    }
    template<class Use> int InParent(const std::string& path,Use use){
        VfsObject* parent=nullptr;std::string leaf;
        if(int error=Parent(path,&parent,&leaf))return error;
        const int result=use(parent,leaf.c_str());VfsObjectRelease(parent);return result;
    }
    template<class Use> int OnObject(const std::string& path,Use use){
        VfsObject* object=nullptr;
        if(int error=Object(path,&object))return error;
        const int result=use(object);VfsObjectRelease(object);return result;
    }
    template<class Use> int64_t OnFile(const std::string& path,Use use){
        if(path[0]!='/')return open.count(path)?use(open[path]):BadHandle;   // its open was made to fail
        int error=0;Vnode* node=ops.open_mode_checked(mount,0,path.c_str(),VFS_O_WRITE|VFS_O_READWRITE,0,&error);
        if(!node)return error?error:IoError;
        const int64_t result=use(node);closeNode(node);return result;
    }
    int64_t Write(Vnode* node,uint64_t offset,uint64_t length,uint32_t seed){
        if(!fixedBytes.empty()){assert(length<=fixedBytes.size());return WriteBytes(node,offset,fixedBytes.data(),length);}
        return WriteBytes(node,offset,Pattern(seed,offset,length).data(),length);
    }
    int64_t WriteBytes(Vnode* node,uint64_t offset,const uint8_t* bytes,uint64_t length){
        uint64_t done=0;
        while(done<length){
            const uint64_t chunk=length-done<burst?length-done:burst;uint64_t at=offset+done;
            const int r=node->ops->write(node,bytes+done,chunk,&at);
            if(r<0)return done?int64_t(done):r;
            done+=uint64_t(r);
            if(uint64_t(r)<chunk)break;
        }
        return int64_t(done);
    }
    static uint64_t Size(Vnode* node){VnodeStat st{};assert(!node->ops->stat(node,&st));return st.size;}

    int64_t Run(std::istringstream& line,const std::string& verb){
        std::string path,other;uint64_t a=0,b=0;uint32_t seed=0;
        if(verb=="sync")return ops.sync(mount);
        if(verb=="background")return Driver::Background(mount);
        line>>path;
        if(verb=="close"){
            if(!open.count(path))return BadHandle;
            closeNode(open[path]);open.erase(path);return 0;
        }
        if(verb=="open" || verb=="opendir"){
            line>>other;int error=0;
            Vnode* node=ops.open_mode_checked(mount,0,other.c_str(),verb=="open"?VFS_O_WRITE|VFS_O_READWRITE:VFS_O_READ,0,&error);
            if(!node)return error?error:IoError;
            open[path]=node;return 0;
        }
        if(verb=="create"){
            line>>std::oct>>a>>std::dec;
            return InParent(path,[&](VfsObject* parent,const char* leaf){
                int error=0;Vnode* node=parent->ops->create(parent,leaf,VFS_O_WRITE,uint16_t(a),&error);
                if(node)closeNode(node);
                return node?0:error;
            });
        }
        if(verb=="fifo" || verb=="socket"){
            line>>std::oct>>a>>std::dec;
            return InParent(path,[&](VfsObject* parent,const char* leaf){
                int error=0;Vnode* node=(verb=="fifo"?parent->ops->create_fifo:parent->ops->create_socket)(parent,leaf,uint16_t(a),&error);
                if(node)closeNode(node);
                return node?0:error;
            });
        }
        if(verb=="mkdir"){
            line>>std::oct>>a>>std::dec;
            return InParent(path,[&](VfsObject* p,const char* leaf){return p->ops->mkdir(p,leaf,uint16_t(a));});
        }
        if(verb=="unlink" || verb=="rmdir")
            return InParent(path,[&](VfsObject* p,const char* leaf){return p->ops->remove(p,leaf,verb=="rmdir");});
        if(verb=="rename"){
            line>>other;
            return InParent(path,[&](VfsObject* p,const char* leaf){
                return InParent(other,[&](VfsObject* q,const char* newLeaf){return p->ops->rename(p,leaf,q,newLeaf);});
            });
        }
        if(verb=="link"){
            line>>other;
            return OnObject(path,[&](VfsObject* source){
                return InParent(other,[&](VfsObject* p,const char* leaf){return p->ops->link(p,source,leaf);});
            });
        }
        if(verb=="symlink"){                      // symlink <new name> <target>
            line>>other;
            return InParent(path,[&](VfsObject* p,const char* leaf){return p->ops->symlink(p,other.c_str(),leaf);});
        }
        if(verb=="chmod"){line>>std::oct>>a>>std::dec;return OnObject(path,[&](VfsObject* o){return o->ops->chmod(o,uint16_t(a));});}
        if(verb=="chown"){line>>a>>b;return OnObject(path,[&](VfsObject* o){return o->ops->chown(o,uint32_t(a),uint32_t(b));});}
        if(verb=="list"){                         // the number of names, from the start
            const auto count=[](Vnode* node){
                DirEntry entry{};uint32_t cookie=0;int names=0,r;
                while((r=node->ops->readdir(node,&entry,&cookie))==1)++names;
                return r?r:names;
            };
            if(open.count(path))return count(open[path]);
            return OnObject(path,[&](VfsObject* o){
                int error=0;Vnode* node=o->ops->open(o,0,&error);if(!node)return error;
                const int names=count(node);closeNode(node);return names;
            });
        }
        if(verb=="write" || verb=="osync"){
            line>>a>>b>>seed;
            return OnFile(path,[&](Vnode* n)->int64_t{
                const int64_t done=Write(n,a,b,seed);
                if(done<0 || verb=="write")return done;
                const int error=n->ops->write_sync(n,VfsWriteSyncMode::Sync);return error?error:done;
            });
        }
        if(verb=="append" || verb=="log"){
            line>>b>>seed;
            return OnFile(path,[&](Vnode* n)->int64_t{
                const int64_t done=Write(n,Size(n),b,seed);
                if(done<0 || verb=="append")return done;
                const int error=n->ops->write_sync(n,VfsWriteSyncMode::Append);return error?error:done;
            });
        }
        if(verb=="fill"){                         // append <chunk> bytes until the disk is full
            line>>a>>seed;
            return OnFile(path,[&](Vnode* n)->int64_t{
                int64_t total=0;
                for(;;){
                    const int64_t done=Write(n,Size(n),a,seed);
                    if(done<=0)return done==-28?total:done;
                    total+=done;
                }
            });
        }
        if(verb=="truncate"){line>>a;return OnFile(path,[&](Vnode* n){return n->ops->truncate(n,a);});}
        if(verb=="allocate"){
            line>>a>>b;uint64_t reached=0;
            return OnFile(path,[&](Vnode* n)->int64_t{
                // As VfsFallocate: grow, allocate, and shrink again on failure.
                // It keeps the part that fitted; here the old size, so that a
                // failed operation changes nothing in model.py either.
                const uint64_t before=Size(n);
                if(before<a+b)if(int error=n->ops->truncate(n,a+b))return error;
                const int error=n->ops->fallocate(n,a,b,&reached);
                if(error && before<a+b)(void)n->ops->truncate(n,before);
                return error?error:int64_t(reached);
            });
        }
        if(verb=="fsync")return OnFile(path,[&](Vnode* n){return n->ops->fsync(n);});
        if(verb=="read"){                         // Bench only: read without comparing
            line>>a>>b;
            return OnFile(path,[&](Vnode* n)->int64_t{
                if(readBuffer.size()<b)readBuffer.resize(b);
                uint64_t at=a;
                while(at<a+b){const int r=n->ops->read(n,readBuffer.data()+(at-a),a+b-at,&at);if(r<=0)return r?r:IoError;}
                return int64_t(b);
            });
        }
        if(verb=="verify"){                       // the bytes a write of this seed left there
            line>>a>>b>>seed;
            return OnFile(path,[&](Vnode* n)->int64_t{
                std::vector<uint8_t> got(b);uint64_t at=a;
                while(at<a+b){const int r=n->ops->read(n,got.data()+(at-a),a+b-at,&at);if(r<=0)return r?r:IoError;}
                return got==Pattern(seed,a,b)?int64_t(b):IoError;
            });
        }
        return BadCommand;
    }
};

bool SaveDisk(const std::string& path){
    std::ofstream out(path,std::ios::binary);
    out.write(reinterpret_cast<const char*>(disk.data()),std::streamsize(disk.size()));return bool(out);
}

int Replay(int argc,char** argv){
    const std::string outDir=argv[4];const int mode=std::atoi(argv[5]);
    long failAllocation=-1,failWrite=-1;
    for(int i=6;i+1<argc;i+=2){
        if(!std::strcmp(argv[i],"--fail-allocation"))failAllocation=std::atol(argv[i+1]);
        else if(!std::strcmp(argv[i],"--fail-write"))failWrite=std::atol(argv[i+1]);
    }
    disk=ReadFile(argv[2]);
    g_recordHook=RecordDevice;g_log=std::fopen((outDir+"/log.bin").c_str(),"wb");assert(g_log);
    Session session;assert(session.Mount(mode));
    // Faults start after the mount: a mount that cannot allocate just refuses.
    g_allocationsLeft=failAllocation;g_writesLeft=failWrite;
    g_allocationHook=FailOneAllocation;g_writeHook=FailOneWrite;
    std::ifstream list(argv[3]);assert(list);
    std::ofstream results(outDir+"/results.txt");
    std::string text;uint64_t number=0;
    while(std::getline(list,text)){
        ++number;++g_operation;
        text=text.substr(0,text.find('#'));
        std::istringstream line(text);std::string verb;
        if(!(line>>verb))continue;
        const int64_t result=session.Run(line,verb);
        if(result==BadCommand){std::fprintf(stderr,"line %llu: bad command\n",static_cast<unsigned long long>(number));return 2;}
        results<<number<<' '<<result<<'\n';
        LogRecord('O',number,nullptr,uint64_t(result),0);
    }
    // A failed device write leaves the mount in error for good: unmount refuses.
    const int unmounted=session.Unmount();
    results<<"unmount "<<unmounted<<'\n';
    results<<"faults-left "<<(g_allocationsLeft>=0)<<' '<<(g_writesLeft>=0)<<'\n';
    std::fclose(g_log);g_log=nullptr;
    return SaveDisk(outDir+"/final.img")?0:1;
}

// Reads everything reachable; a damaged directory loop ends at the depth limit.
constexpr unsigned WalkDepth=24,WalkEntries=4000;
constexpr uint64_t WalkFileBytes=8u<<20;
struct WalkCounts{unsigned entries=0,errors=0;};
void WalkTree(Session& session,VfsObject* object,unsigned depth,WalkCounts& counts){
    VnodeStat st{};
    if(object->ops->stat(object,&st)){++counts.errors;return;}
    if(st.isSymlink){char target[4096];if(object->ops->readlink(object,target,sizeof(target))<0)++counts.errors;return;}
    int error=0;Vnode* node=object->ops->open(object,0,&error);
    if(!node){++counts.errors;return;}
    if(!st.isDir){
        if(node->ops->read){
            std::vector<uint8_t> buffer(DirectBurst);uint64_t at=0;
            while(at<WalkFileBytes){const int r=node->ops->read(node,buffer.data(),buffer.size(),&at);if(r<0)++counts.errors;if(r<=0)break;}
        }
        closeNode(node);return;
    }
    DirEntry entry{};uint32_t cookie=0;std::vector<std::string> names;int r=0;
    while(counts.entries<WalkEntries && (r=node->ops->readdir(node,&entry,&cookie))==1){names.push_back(entry.name);++counts.entries;}
    if(r<0)++counts.errors;
    closeNode(node);
    if(depth>=WalkDepth)return;
    for(const auto& name:names){
        VfsObject* child=nullptr;
        if(object->ops->lookup(object,name.c_str(),&child,false)){++counts.errors;continue;}
        WalkTree(session,child,depth+1,counts);VfsObjectRelease(child);
    }
}
int Walk(char** argv){
    disk=ReadFile(argv[2]);
    g_countOnly=true;                    // no trace is compared here
    Session session;
    if(!session.Mount(0)){std::printf("refused\n");return 0;}
    WalkCounts counts;WalkTree(session,session.root,0,counts);
    VfsSpace space{};
    int error=0;Vnode* node=session.root->ops->open(session.root,0,&error);
    if(node){(void)node->ops->space(node,&space);closeNode(node);}
    if(std::atoi(argv[3])){
        const char* const script[]={"create /damage-a 644","write /damage-a 0 200000 7","mkdir /damage-d 755",
            "create /damage-d/b 644","append /damage-d/b 70000 9","truncate /damage-a 5000","unlink /tree/large","unlink /tree/small",
            "rename /damage-a /damage-c","unlink /damage-c","sync"};
        for(const char* text:script){
            std::istringstream line(text);std::string verb;line>>verb;
            if(session.Run(line,verb)<0)++counts.errors;
        }
    }
    const int unmounted=session.Unmount();
    std::printf("mounted entries=%u errors=%u unmount=%d\n",counts.entries,counts.errors,unmounted);
    return SaveDisk(argv[4])?0:1;
}

// The mount refuses such counts (damage.py), so they are set behind its back.
int Bounds(char** argv){
    disk=ReadFile(argv[2]);
    Session session;assert(session.Mount(0));
    auto* mount=static_cast<Ext2Mount*>(session.mount);
    KRwLockWriteLock(&g_ext2Lock);
    for(uint32_t group=0;group<mount->groupCount;++group){
        std::memset(Ext2GetBlockBitmap(mount,group),0xff,mount->blockSize);
        std::memset(Ext2GetInodeBitmap(mount,group),0xff,mount->blockSize);
        mount->bgdt[group].bg_free_blocks_count=mount->bgdt[group].bg_free_inodes_count=1;
        mount->nextFreeBlockHint[group]=mount->nextFreeInodeHint[group]=0;
    }
    const uint32_t tooMany=mount->blockSize*8*4;
    const uint32_t blocks=mount->blocksPerGroup,inodes=mount->inodesPerGroup,total=mount->totalBlocks;
    mount->blocksPerGroup=mount->inodesPerGroup=tooMany;mount->totalBlocks=tooMany*mount->groupCount;
    const bool ok=!Ext2AllocBlock(mount) && !Ext2AllocInode(mount,false) &&
        !Ext2FreeBlock(mount,tooMany-1) && !Ext2FreeInode(mount,tooMany-1,false);
    mount->blocksPerGroup=blocks;mount->inodesPerGroup=inodes;mount->totalBlocks=total;
    KRwLockWriteUnlock(&g_ext2Lock);
    (void)session.Unmount();
    std::printf("bounds %s\n",ok?"kept":"left");
    return ok?0:1;
}

int Bench(char** argv){
    using Clock=std::chrono::steady_clock;
    disk=ReadFile(argv[2]);const int mode=std::atoi(argv[3]);
    g_countOnly=true;
    Session session;assert(session.Mount(mode));
    session.fixedBytes=Pattern(5,0,1<<20);session.readBuffer.resize(1<<20);
    const auto run=[&](const char* name,unsigned count,uint64_t bytes,const std::function<std::string(unsigned)>& make){
        std::vector<std::string> lines;for(unsigned i=0;i<count;++i)lines.push_back(make(i));
        const uint64_t writes=trace.writeRecords,reads=trace.deviceReads,flushes=trace.flushRecords;
        const auto began=Clock::now();
        for(const auto& text:lines){
            ++g_operation;std::istringstream line(text);std::string verb;line>>verb;
            if(session.Run(line,verb)<0){std::fprintf(stderr,"bench %s failed: %s\n",name,text.c_str());std::exit(1);}
        }
        const double seconds=std::chrono::duration<double>(Clock::now()-began).count();
        std::printf("%s count=%u ns_per_op=%.0f mib_per_s=%.1f writes_per_op=%.3f reads_per_op=%.3f flushes_per_op=%.3f\n",
                    name,count,seconds*1e9/count,bytes?double(bytes)*count/seconds/(1<<20):0.0,
                    double(trace.writeRecords-writes)/count,double(trace.deviceReads-reads)/count,double(trace.flushRecords-flushes)/count);
    };
    const auto number=[](unsigned i){return std::to_string(i);};
    run("mkdir",20,0,[&](unsigned i){return "mkdir /d"+number(i)+" 755";});
    run("create",2000,0,[&](unsigned i){return "create /d"+number(i%20)+"/file-"+number(i)+" 644";});
    run("write-4k",2000,4096,[&](unsigned i){return "write /d"+number(i%20)+"/file-"+number(i)+" 0 4096 3";});
    run("create-big",1,0,[&](unsigned){return std::string("create /big 644");});
    run("append-1m",64,1<<20,[&](unsigned){return std::string("append /big 1048576 5");});
    run("read-1m",64,1<<20,[&](unsigned i){return "read /big "+std::to_string(uint64_t(i)<<20)+" 1048576";});
    run("overwrite-4k",2000,4096,[&](unsigned i){return "write /big "+std::to_string(uint64_t(i*7919u%16384)*4096)+" 4096 5";});
    run("lookup-list",200,0,[&](unsigned i){return "list /d"+number(i%20);});
    run("osync-100",200,100,[&](unsigned i){return "osync /d0/file-0 "+number(i*100)+" 100 8";});
    run("rename",2000,0,[&](unsigned i){return "rename /d"+number(i%20)+"/file-"+number(i)+" /d"+number((i+1)%20)+"/moved-"+number(i);});
    run("unlink",2000,0,[&](unsigned i){return "unlink /d"+number((i+1)%20)+"/moved-"+number(i);});
    run("truncate-big",1,0,[&](unsigned){return std::string("truncate /big 0");});
    return session.Unmount()?1:0;
}
}

int main(int argc,char** argv){
    const std::string command=argc>1?argv[1]:"";
    if(command=="replay" && argc>=6)return Replay(argc,argv);
    if(command=="walk" && argc==5)return Walk(argv);
    if(command=="bounds" && argc==3)return Bounds(argv);
    if(command=="bench" && argc==4)return Bench(argv);
    std::fprintf(stderr,"usage: %s replay|walk|bounds|bench ... (see the head of main.cpp)\n",argv[0]);
    return 2;
}
