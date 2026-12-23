// A traced program's path argument is data it chose: the serial strace must copy
// it like any other user string, also when the call itself failed.
#include "harness.h"
#include "syscall_internal.h"
#include "syscall_strace.cpp"

using namespace harness;
using namespace brook;
namespace brook { SyscallFn g_syscallTable[SYSCALL_MAX]; }
namespace {
int64_t RefusedCall(uint64_t,uint64_t,uint64_t,uint64_t,uint64_t,uint64_t) { return -brook::EFAULT; }
void Trace(uint64_t number,uint64_t first,uint64_t second) {
    g_serialText[0]=0;g_captureSerial=true;
    CHECK(brook::SyscallDispatchTraced(number,first,second,0,0,0,0)==-brook::EFAULT);
    g_captureSerial=false;
}
}

void RunStraceTests() {
    Reset();ResetProcess();
    const uint64_t refused[]={SYS_OPEN,SYS_OPENAT,SYS_EXECVE};
    for(uint64_t number:refused)brook::g_syscallTable[number]=RefusedCall;
    const char secret[]="kernel-secret",path[]="/etc/hosts";
    __builtin_memcpy(g_kernel.bytes,secret,sizeof(secret));
    __builtin_memcpy(reinterpret_cast<void*>(UserAddress(0)),path,sizeof(path));
    Trace(SYS_OPEN,g_kernel.Address(),0);
    CHECK(__builtin_strstr(g_serialText,"\"?\"") && !__builtin_strstr(g_serialText,secret));
    Trace(SYS_OPENAT,3,g_kernel.Address());
    CHECK(__builtin_strstr(g_serialText,"\"?\"") && !__builtin_strstr(g_serialText,secret));
    Trace(SYS_EXECVE,g_kernel.Address(),0);
    CHECK(__builtin_strstr(g_serialText,"\"?\"") && !__builtin_strstr(g_serialText,secret));
    Trace(SYS_OPEN,UserAddress(0),0);
    CHECK(__builtin_strstr(g_serialText,path));
    Trace(SYS_OPENAT,4,0);
    CHECK(__builtin_strstr(g_serialText,"(null)"));
    g_kernel.Fill();
}
