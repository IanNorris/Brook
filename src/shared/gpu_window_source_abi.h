#pragma once

#define BROOK_GPU_WINDOW_NV_SOCKET "/tmp/brook-nv-glass-source.sock"
#include <stdint.h>
/* Validate that a connected, accepted provider socket originated from the
 * current owner incarnation of this OS window. Arguments: socket fd, window
 * slot, nonzero window incarnation, 0, 0, 0. No fd or lease is transferred. */
#define BROOK_SYS_GPU_WINDOW_VALIDATE 0xB1D
/* AUTH pins the attached renderer on the provider's connecting endpoint.
 * On the matching accepted endpoint, RETIRE shuts down the old connection
 * and records that the renderer has stopped selecting its offers and closed
 * their source descriptors. The renderer must not export them elsewhere.
 * DRAIN on the authorized provider endpoint requires this receipt or reaping
 * of the exact renderer group, plus successful per-buffer GPU/scanout
 * retirement. EAGAIN means retry, EIO means uncertain or failed.
 * RESTART requires the current connecting process to be the boot-pinned
 * provider or an initial administrator. Only the verified guarded boot
 * launch pins INTLWL. Exec revokes the pin. A relaunched INTLWL gets EPERM
 * in gpu_channel.restart_errno and continues DRAIN under the same receipt
 * or reaping and per-buffer requirements. ENOTCONN reports loss of renderer
 * ownership; EAGAIN defers to the renderer's bounded recovery grace. */
#define BROOK_GPU_WINDOW_PEER_RECOVERY_GRACE_MS 60000
/* Linux x86-64 SIGUSR2 wait status, forced by the kernel even if masked or
 * ignored by the renderer. The supervisor uses it only for retry timing. */
#define BROOK_GPU_WINDOW_RESTART_SIGNAL 12
#define BROOK_SYS_GPU_WINDOW_PEER_RECOVERY 0xB1E
#define BROOK_GPU_WINDOW_PEER_AUTH 0
#define BROOK_GPU_WINDOW_PEER_DRAIN 1
#define BROOK_GPU_WINDOW_PEER_RETIRE 2
#define BROOK_GPU_WINDOW_PEER_RESTART 3
/* Provider atomically publishes its completed CPU VFB with the nonzero
 * surface commit it contains; only the owner of the exact window may tag it.
 * A renderer can then query that tag only for an exact window incarnation and
 * captured publication generation. Untagged or superseded content fails. */
#define BROOK_SYS_WM_PUBLISH_SOURCE_COMMIT 0xB1F
#define BROOK_SYS_WM_QUERY_SOURCE_COMMIT 0xB20
/* Invalidate the previous proof before modifying a shared VFB. A crash during
 * writing leaves it untagged until the owner publishes a completed snapshot. */
#define BROOK_SYS_WM_BEGIN_SOURCE_WRITE 0xB21
/* Third argument. Without it the call returns EAGAIN while a renderer capture
 * is copying the VFB; with it the write proceeds and that capture is retried. */
#define BROOK_WM_SOURCE_WRITE_FORCE 1
/* The owner's window whatever its incarnation (pass 0): for a provider that only
 * needs the capture exclusion and publishes untagged. */
#define BROOK_WM_SOURCE_WRITE_CURRENT 2
/* A content identity, never a window title or a reusable slot alone. The
 * provider obtains the incarnation from the OS and the commit from its
 * retained surface tree. Device/inode identifies the retained DMA-BUF across
 * fd transfer; zero values are invalid. This identity does not transfer an fd,
 * prove GPU completion, or grant a producer/consumer ownership lease. */
struct BrookGpuWindowIdentity {
    uint32_t window,reserved;
    uint64_t incarnation,commit,device,inode;
};
static inline int brook_gpu_window_identity_valid(const struct BrookGpuWindowIdentity *id){
    return id && id->window && !id->reserved && id->incarnation && id->commit && id->inode;
}
static inline int brook_gpu_window_identity_equal(const struct BrookGpuWindowIdentity *a,const struct BrookGpuWindowIdentity *b){
    return brook_gpu_window_identity_valid(a) && brook_gpu_window_identity_valid(b) &&
        a->window==b->window && a->incarnation==b->incarnation && a->commit==b->commit &&
        a->device==b->device && a->inode==b->inode;
}
