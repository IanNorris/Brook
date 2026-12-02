#include "xwayland-gpu-wait.h"
#include <assert.h>
#include <stdio.h>

int main(void){
    /* int30g boot: GSP-RM publishes renderD130 ~7 s after Xwayland would start. */
    struct XwaylandGpuWait w={0};
    assert(xwayland_gpu_wait_step(&w,1,0,1,0,1000,XWAYLAND_GPU_WAIT_MS)==XWAYLAND_GPU_WAIT);
    assert(xwayland_gpu_wait_step(&w,1,0,1,0,6000,XWAYLAND_GPU_WAIT_MS)==XWAYLAND_GPU_WAIT);
    assert(xwayland_gpu_wait_step(&w,1,0,1,1,8000,XWAYLAND_GPU_WAIT_MS)==XWAYLAND_GPU_START);
    /* Decided once: a later restart never waits again. */
    assert(xwayland_gpu_wait_step(&w,1,0,1,0,9000,XWAYLAND_GPU_WAIT_MS)==XWAYLAND_GPU_START);
    /* The node never appears: software GLX after the deadline, once. */
    struct XwaylandGpuWait late={0};
    assert(xwayland_gpu_wait_step(&late,1,0,1,0,0xfffff000u,1000)==XWAYLAND_GPU_WAIT);
    assert(xwayland_gpu_wait_step(&late,1,0,1,0,0xfffff000u+999,1000)==XWAYLAND_GPU_WAIT); /* wraps */
    assert(xwayland_gpu_wait_step(&late,1,0,1,0,0xfffff000u+1000,1000)==XWAYLAND_GPU_SOFTWARE);
    assert(xwayland_gpu_wait_step(&late,1,0,1,0,0xfffff000u+2000,1000)==XWAYLAND_GPU_START);
    /* No DRI3 admission, explicit software GLX, or no GPU expected this boot: start now. */
    struct XwaylandGpuWait a={0},b={0},c={0};
    assert(xwayland_gpu_wait_step(&a,0,0,1,0,5,1000)==XWAYLAND_GPU_START);
    assert(xwayland_gpu_wait_step(&b,1,1,1,0,5,1000)==XWAYLAND_GPU_START);
    assert(xwayland_gpu_wait_step(&c,1,0,0,0,5,1000)==XWAYLAND_GPU_START);
    puts("XWAYLAND_GPU_WAIT_PASS");
    return 0;
}
