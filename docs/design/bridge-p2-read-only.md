# Guest read-only bridge

The v3 guest has one mutating worker on port 1234 and one read-only worker
on port 1237. The read-only listener authenticates the operator with v3,
serves one connection at a time and uses its own bounded request and reply
buffers. A stalled mutating upload does not occupy that listener. Its
allowlist covers the hardware doctor, bounded logs and boot PCI inventory,
status, desktop stats, app/window lists, capture and approved file reads.

Configure a machine's optional `read_only` endpoint in the relay alongside
its existing `command` endpoint. For enrolled machines, every admitted RO
command goes to the dedicated listener. Older machines can keep their P1
routing until their image and relay are ready. The v3 envelope binds a
request to the expected boot. Signed lease binding and fencing remain in P3.

The capture handler uses the protected compositor snapshot path and only
exposes pixel chunks and validated metadata. The file handler accepts existing
artifacts under the approved paths, rejects hidden components, and opens
an exact regular file in the initial mount namespace without following links
or bind mounts. It rejects files with more than one link and validates metadata
both around each read and across successive chunks. Each read has a 64 KiB
payload cap and existing v3 request and reply deadlines. Both handlers run within the RO worker using a separate transfer budget.

Use `tools/fetch.py get` under the managed RO role with an approved guest
path. The existing frame transfer entry point selects the typed path under
the same role. The host saves a receipt and returns a verified artifact
path on completion. Captures consume the usual compositor capture lease,
so a concurrent capture may return busy. An interrupted or changed file
read retains an attempt receipt. Large artifact throughput still needs
an attended measurement and comparison against the existing RWX bulk path.

## Acceptance

Use separate RO and RWX clients through a private relay on a disposable
QEMU image. Hold an authenticated RWX request open while RO performs the
doctor and fetches a known file. Send a mutating verb on a stream declared
as observation and verify that the guest refuses it. Read a multi-chunk
artifact, validate its bytes and verify that a symbolic link, hard link,
FIFO, dot traversal and an outside path are refused. Fetch the boot PCI
snapshot and capture a completed frame as PNG.

For an attended physical check, register port 1237 as `read_only` on one
idle machine carrying this kernel. Repeat the two-slot control test and
verify the capture protection policy, a larger file from `/data/home/prof`,
and an ordinary RWX task after RO disconnects.
