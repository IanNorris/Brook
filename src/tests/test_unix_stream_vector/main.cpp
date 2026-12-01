#include <cassert>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <cerrno>
#include <map>
#include <vector>
#include <algorithm>

struct iovec { uint64_t iov_base,iov_len; };
struct UnixSocketData {};
struct FdEntry { void* handle;uint32_t statusFlags; };
static uint32_t FdStatus(const FdEntry* entry) { return entry->statusFlags; }
struct UnixIoSegment { uint64_t base,length; };
static std::map<uint64_t,uint64_t> allocations,readable;
static uint64_t copiedBytes,copyCalls,allocationCalls,failAllocation;
static int transportCalls;
static bool transportNonblock;
static int64_t transportError;
static uint64_t transportLength;
static std::vector<UnixIoSegment> transportVectors;
static iovec* mutateAfterSnapshot;
static void* kmalloc(uint64_t size) {
    if(++allocationCalls==failAllocation)return nullptr;
    void* p=std::malloc(size);assert(p);allocations[reinterpret_cast<uint64_t>(p)]=size;return p;
}
static void kfree(void* p) { assert(allocations.erase(reinterpret_cast<uint64_t>(p))==1);std::free(p); }
static bool contains(const std::map<uint64_t,uint64_t>& ranges,uint64_t address,uint64_t length) {
    auto it=ranges.upper_bound(address);if(it==ranges.begin())return false;--it;
    return address>=it->first && address-it->first<=it->second && length<=it->second-(address-it->first);
}
static bool CopyFromUser(void* target,uint64_t address,uint64_t length) {
    ++copyCalls;
    assert(contains(allocations,reinterpret_cast<uint64_t>(target),length));
    if(!contains(readable,address,length))return false;
    std::memcpy(target,reinterpret_cast<void*>(address),length);copiedBytes+=length;
    if(mutateAfterSnapshot && address==reinterpret_cast<uint64_t>(mutateAfterSnapshot)) {
        mutateAfterSnapshot->iov_base=1;mutateAfterSnapshot->iov_len=~uint64_t{0};mutateAfterSnapshot=nullptr;
    }
    return true;
}
// The transport copies from the user segments itself; it sees the snapshot.
static int64_t UnixSocketWriteVector(UnixSocketData*,bool nonblock,const UnixIoSegment* vectors,uint64_t count,uint64_t length) {
    ++transportCalls;transportNonblock=nonblock;transportLength=length;
    assert(contains(allocations,reinterpret_cast<uint64_t>(vectors),count*sizeof(UnixIoSegment)));
    transportVectors.assign(vectors,vectors+count);
    if(transportError)return transportError;
    return length;
}
#include "../../kernel/src/unix_stream_vector.inc"

static void reset() {
    assert(allocations.empty());readable.clear();transportVectors.clear();copiedBytes=copyCalls=allocationCalls=failAllocation=0;
    transportCalls=0;transportNonblock=false;transportError=0;transportLength=0;mutateAfterSnapshot=nullptr;
}
static void allow(void* p,uint64_t bytes) { readable[reinterpret_cast<uint64_t>(p)]=bytes; }
static int64_t run(FdEntry& fd,std::vector<iovec>& vectors) {
    allow(vectors.data(),vectors.size()*sizeof(iovec));
    auto result=UnixStreamWriteVector(&fd,reinterpret_cast<uint64_t>(vectors.data()),vectors.size());
    assert(allocations.empty());return result;
}
int main() {
    UnixSocketData socket;FdEntry fd{&socket,0x800};std::vector<char> a(16,'H'),b(65536,'B');
    // A header + 33 MB body (X11 PutImage) is one transport call over both
    // segments; the payload is not staged (only the vector is copied).
    reset();
    std::vector<iovec> v{{reinterpret_cast<uint64_t>(a.data()),a.size()},{reinterpret_cast<uint64_t>(b.data()),33177600}};
    assert(run(fd,v)==16+33177600 && transportCalls==1 && transportNonblock && transportLength==16+33177600);
    assert(transportVectors.size()==2 && transportVectors[1].length==33177600);
    assert(copiedBytes==sizeof(iovec)*2 && allocationCalls==1);
    // Totals beyond Linux MAX_RW_COUNT are truncated, never staged.
    reset();v={{reinterpret_cast<uint64_t>(b.data()),0x100000000ULL}};
    assert(run(fd,v)==0x7ffff000 && transportLength==0x7ffff000);
    // User mutation after the snapshot cannot change the vector the transport sees.
    reset();v={{reinterpret_cast<uint64_t>(a.data()),a.size()}};mutateAfterSnapshot=v.data();
    assert(run(fd,v)==16 && transportVectors[0].base==reinterpret_cast<uint64_t>(a.data()) && transportVectors[0].length==16);
    // Empty vectors never reach the transport.
    reset();v={{1,0},{2,0}};assert(run(fd,v)==0 && !transportCalls && allocationCalls==1);
    reset();assert(UnixStreamWriteVector(&fd,1,0)==0 && !allocationCalls);
    assert(UnixStreamWriteVector(&fd,1,1025)==-EINVAL && !allocationCalls);
    assert(UnixStreamWriteVector(&fd,1,1)==-EFAULT && allocations.empty());
    reset();v={{1,0x7fffffffffffffffULL},{1,1}};assert(run(fd,v)==-EINVAL && !transportCalls);
    reset();v={{reinterpret_cast<uint64_t>(a.data()),a.size()}};failAllocation=1;
    assert(run(fd,v)==-ENOMEM && !transportCalls);
    reset();v={{reinterpret_cast<uint64_t>(a.data()),a.size()}};transportError=-EAGAIN;
    assert(run(fd,v)==-EAGAIN && transportCalls==1 && transportNonblock);
    reset();fd.statusFlags=0;v={{reinterpret_cast<uint64_t>(a.data()),a.size()}};
    assert(run(fd,v)==16 && !transportNonblock);
}
