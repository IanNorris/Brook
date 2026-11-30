# BAR1 aperture fault and follow-up audit

With the optional BAR1 aperture, the first CPU touch used to acquire
the mapping fault-range lock and then call `StagePage`. The transaction
panics on that order. The fault handler now stages its borrowed 4 KiB
page while the aperture mutex keeps the slot stable. It then takes the
range lock, revalidates the VMA, and publishes the WC leaf. When the
VMA changed, the transaction destructor discards the staging record.
It only releases a physical page for an unpublished **managed** entry.

The host regression uses the production slot, revocation and fault
code with synthetic BAR memory. It checks the old panic, fresh
publication, a same-slot fault, repeat access, busy slots, eviction,
a stale VMA and alias-record OOM. The NVIDIA aperture is currently
Brook's only lazy Device `deviceFault` producer. There is no existing
QEMU device stand-in for this path.

## User-buffer accesses

The desktop-renderer syscalls and nv-drm ioctl argument paths use the
guarded copies. The copy helper prefaults through the Device handler,
using a synthetic user-mode fault code, then copies through the
exception-table path. Poll and epoll stage their arrays through
guarded copies. Ordinary and PI futexes reject a revocable MMIO word
before the raw atomic operation.

Several syscall paths relevant to the desktop clients still use raw
pointers after prefaulting. In particular:

- `read` and `write` pass raw data to VFS and several FD backends, including
  AF_UNIX. The enclosing user-access lease excludes aperture eviction.
- `readv` and `writev` can dereference the original iovec under an
  enclosing lease. The generic payload path uses the corresponding
  leased scalar syscall. The generic `pread64` and `pwrite64` VFS
  paths also use raw pointers and lack the scalar lease, even when
  called from `preadv` or `pwritev`, whose lease covers the iovec.
- Relevant socket tails include `recvmsg` on AF_UNIX streams, which
  uses the original iovec, payload and ancillary output after
  validation. `getsockopt`, `socketpair` and the mmsg wrappers also
  have direct stores after validation. These checks prefault but do
  not by themselves pin the pages across a raw access.

The unleased raw paths can still take a supervisor fault if a caller
puts a syscall buffer in BAR1 and another thread evicts its slot between
prefault and access. Regular Wayland and X11 message buffers are normal
RAM. No trace places a BAR mapping in one of those syscall buffers.
The remaining raw paths were left for separate uaccess work.

## Interrupts and eviction latency

The two revocation callers are process context. User-mode faults
enable interrupts before resolving mappings. Guarded copies and
GEM_NEW enter through the interrupt-enabled syscall path. Revocation
releases each address-space write lock before its shootdown and
releases those locks before the CPU barrier. The aperture mutex itself
does not keep interrupts disabled. The scratch clear drains BAR1
with IRQs masked but does not call the all-CPU barrier there.

Each barrier waits for all acknowledgements under one deadline of
1000 ms plus one tick, after sending the IPIs. That is per eligible
victim, not per CPU. With the current 48 MiB window and 64 KiB slots
there are 767 reclaimable slots and one scratch slot. In the extreme,
a full sweep of timed-out barriers can consume about 768 seconds of
ACK waits with the aperture mutex held. Alias walks, TLB shootdowns,
and retargets add work. The ICR-busy spin during IPI delivery is
unbounded, so the ACK timeout is no hard upper bound on the total.

## Alignment under pressure

The 4 KiB, 64 KiB and 2 MiB experiment markers all request a
speculative 2 MiB-aligned allocation for qualifying BOs of at least
2 MiB. If alignment alone fails, each qualifying GEM_NEW can sweep
all occupied slots before retrying the requested alignment. The
fallback can sweep again if that allocation also fails. The ordinary
no-marker placement skips the speculative step.

Keep explicit client alignment requirements. For the dynamic aperture,
a speculative large-alignment attempt should use the free list without
reclaim before retrying at the requested alignment. Sweep only when that
retry is genuinely short on space. This preserves large-leaf opportunities
without revoking live aliases solely due to fragmentation.

## EXEC overhead

A sized EXEC with either fixed or dynamic visible BAR1 enabled runs
an all-CPU barrier before the DRM file lock and does one BAR1 read
after the store fence. On a 12-CPU system that is 11 remote IPIs,
local barriers, the shared ACK wait, and a non-posted MMIO read. The
PRIME sync path can incur the same flush. There are no attributable
per-EXEC cost samples from the failed aperture boot. An RTX test can
time the barrier and the BAR read separately and report median and
tail latency with the number of EXECs measured.

## Why the failed boot left no panic record

`KernelPanic` disables interrupts, emits the first record over the
panic serial path, halts the other CPUs, and produces the panic
packet and QR. It does not run the scheduler or network bridge, so
a host TCP receiver cannot recover a packet from the halted stack.
The NVIDIA panic hook attempts to put head 0's slot A back on screen
without waiting. It does not wake a powered-off DP monitor. The
incident notes record the monitors were off, so the optical receiver
had nothing to scan.

The panic packet is built in memory. The durable AHCI panic journal
requires a build that enables and arms it. The RTX USB trial builder
keeps it off. The USB boot-status file tracks trial selection and
offers no panic writer. The source demonstrates the first-touch panic
independently of the unavailable physical record.

For the next aperture trial, confirm the optical path with the monitors
awake or capture the panic UART independently. For unattended trials,
use an explicitly armed, preallocated crash journal on an approved
capture device. Reserve it before tests. Write it through bounded
polled I/O before display work, without normal VFS, network or allocator
dependencies. Use sequenced checksummed records and harvest the last
valid record after reboot. The acceptance case should trigger a panic
with the displays off and the fault path holding its locks.
