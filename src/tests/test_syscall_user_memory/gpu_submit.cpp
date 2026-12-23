// The virtio GPU calls hand the driver one private copy of the program's bytes.
#include "harness.h"
#include <initializer_list>
#include "syscall_brook_gpu.cpp"

using namespace harness;
namespace {
constexpr int32_t Context=5;
constexpr uint32_t Checked=0x11111111,Changed=0x22222222;
uint64_t g_programBytes;
unsigned g_driverCalls;
// The driver validates a stream and then reads it again. The program writes
// in between; both reads must agree.
bool SameOnBothReads(const void* bytes) {
    ++g_driverCalls;
    const auto* words=static_cast<const volatile uint32_t*>(bytes);
    const uint32_t validated=words[0];
    *reinterpret_cast<uint32_t*>(g_programBytes)=Changed;
    return validated==Checked && words[0]==Checked;
}
int32_t Submit(int32_t context,const uint32_t* words,uint32_t count) {
    CHECK(context==Context && count==4);
    return SameOnBothReads(words)?0:-1;
}
int32_t Upload(int32_t context,const void* bytes,uint32_t length) {
    CHECK(context==Context && length==16);
    return SameOnBothReads(bytes)?77:-1;
}
}

void RunGpuSubmitTests() {
    static brook::GpuAppOps ops{};ops.Submit3D=Submit;ops.BufferUpload=Upload;
    for(bool upload:{false,true}) {
        Reset();ResetProcess();g_gpuApp=&ops;g_driverCalls=0;
        CurrentProcess()->gpuAppCtx=Context;
        const auto call=[&](uint64_t address) {
            return upload?brook::sys_brook_gpu_upload_buffer(Context,address,16,0,0,0)
                         :brook::sys_brook_gpu_submit(Context,address,4,0,0,0);
        };
        g_programBytes=UserAddress(0);
        *reinterpret_cast<uint32_t*>(g_programBytes)=Checked;
        CHECK(call(g_programBytes)==(upload?77:0));
        CHECK(g_driverCalls==1 && *reinterpret_cast<uint32_t*>(g_programBytes)==Changed);
        // Refused addresses never reach the driver.
        CHECK(call(g_kernel.Address())==-brook::EFAULT);
        Protect(0,PageSize,Access::None);
        CHECK(call(g_programBytes)==-brook::EFAULT);
        CHECK(g_driverCalls==1);
    }
    g_gpuApp=nullptr;
}
