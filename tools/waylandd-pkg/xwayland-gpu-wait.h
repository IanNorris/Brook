#pragma once
#include <stdint.h>

/* When to start the owned Xwayland with nv-xwayland-dri3 admitted.
 *
 * renderD130 is published only after GSP-RM's autostart, which runs seconds
 * after waylandd starts Xwayland at boot. The profile's Xwayland wrapper waits
 * 5 s for the node and then runs software GLX for the whole boot (int30g
 * overnight: GSP-RM started 4.9 s in, renderD130 appeared ~2 s later, so
 * Xwayland had LIBGL_ALWAYS_SOFTWARE=1, no DRI3 and no /dev/dri fd, and the
 * Steam wrapper's DRI3 probe kept every game on the software X11 WSI). waylandd
 * therefore holds the first start until the node exists, bounded by a
 * deadline, and only then lets the wrapper look for it. waylandd's 15 s
 * readiness timeout counts from the actual start.
 *
 * Returns XWAYLAND_GPU_START to start now (no GPU wanted, already software, the
 * node exists, or no GPU is expected on this boot), XWAYLAND_GPU_WAIT to check
 * again later, or XWAYLAND_GPU_SOFTWARE when the deadline passed: start in
 * software GLX mode. */
enum { XWAYLAND_GPU_START=0, XWAYLAND_GPU_WAIT=1, XWAYLAND_GPU_SOFTWARE=2 };
enum { XWAYLAND_GPU_WAIT_MS=60000 };
struct XwaylandGpuWait { uint32_t deadline; int armed, done; };
static inline int xwayland_gpu_wait_step(struct XwaylandGpuWait *w,int dri3,int software,int gpuExpected,
                                         int nodePresent,uint32_t now,uint32_t limitMs){
    if(!w || w->done || !dri3 || software || !gpuExpected || nodePresent){if(w)w->done=1;return XWAYLAND_GPU_START;}
    if(!w->armed){w->armed=1;w->deadline=now+limitMs;}
    if((int32_t)(now-w->deadline)<0)return XWAYLAND_GPU_WAIT;
    w->done=1;
    return XWAYLAND_GPU_SOFTWARE;
}
