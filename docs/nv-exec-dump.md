# NVIDIA EXEC capture

Use an authenticated hardware bridge session on an RTX set with GSP-RM and
renderD130 enabled. Start BG3 and get its PID, then arm near the scene of
interest. Use a path that does not yet exist.

```text
bridge hardware nv-gsp gpu exec dump <BG3 pid> 64 /data/home/exec-bg3.bin
bridge hardware nv-gsp gpu exec dump status
bridge hardware nv-gsp gpu exec dump cancel
```

The byte limit defaults to 16 MiB. An optional final argument selects 1–64
MiB, and the job count must be 1–256. Only one capture can be active. Poll
`status` until it reports `done`, then fetch the file through the operator
bridge. The status request seals and writes the file when the requested job
count or byte cap is reached. It gives outstanding fences up to one second.
Zero timestamps mark unobserved submit or completion events. Use `cancel`
to discard an active capture. A failed write can leave a partial file at
the chosen path. The next arm should use a new path.

```sh
python3 scripts/nv_exec_decode.py exec-bg3.bin --width 1920 --height 1080 -o exec-bg3.json
```

Use the workload's actual readback dimensions for the frame markers. The
decoder marks any CE or 2D transfer to GART within 15% of that byte size,
including multiple transfers in one job. These are candidates for X11
present readback. With no dimensions, it checks 720p, 1080p, 1440p and 4K.
Job timing measures acceptance, submission and the driver observing the
semaphore. The per-readback sum can include overlapping GPU work.

Capture runs at EXEC acceptance under the target file lock. It copies
mapped GART push bytes from their pinned kernel aliases. A push can span
multiple mappings. VRAM, missing or unreadable ranges are recorded with a
reason. The capture does not change GPU submissions or wait for a GPU read
to obtain words. Its additional work includes copying data and taking
mapping snapshots under the file lock. Use an unarmed run for performance
measurements.

The first job in each DRM file captures its initial mappings. The last job
captures its file's final mappings at acceptance. Finalization takes
best-effort snapshots of other participating files with the same
reference-and-try-lock pattern as the page census. The capture distinguishes
file-local BO handles. The decoder reports conflicting endpoint mappings as
unresolved and labels matches found at only one endpoint. Changes that occur
and revert between endpoints are invisible. GART uses 4 KiB mappings.
The capture does not claim a VRAM page size from these records.

Report the JSON with the broker status. The practical checks are
`draws_with_gart_vertex_or_index`, `draws_with_gart_constant`,
`gart_engine_bos`, `resource_counts` and `copy_bytes_by_direction`.
A TU104 NVK bindless constant-buffer macro contains the address of a
descriptor. Its residency is reported as `constant_descriptor`. The
capture also reads the eight-byte descriptor at EXEC acceptance when
it is in safely readable GART. Records are keyed by job and descriptor
VA. VRAM and unreadable descriptors retain a reason and leave the final
target unresolved. This samples the contents at acceptance. The GPU
can observe a later descriptor update. The decoder still accepts old
push-only captures and leaves those targets unresolved.

The optional descriptors section is capped at 16,384 records. An
unknown GPU-supplied indirect count is reported with the command's
upper bound. `bindless_binds_per_draw` is emitted when the draw count
is known. A non-indexed draw never inherits index residency, and
vertex residency at draw time requires a known enabled slot. Texture
and sampler results describe the pools. Image data referenced through
texture descriptors is outside this capture.
Bindings established before the first captured job are visible only if the
capture contains a subsequent state update. Unavailable push data can also
leave state unknown.

The source citations in `scripts/nv_exec_methods.py` and the decoder refer
to the pinned Mesa 26.0.6 tree
`/nix/store/ys38bxz24vfpjzc9f8xy05lnl454ngdz-source`. The file format is
defined in `src/kernel/src/nv_exec_dump.h`. Section offsets are relative to
the first byte after the JSON header newline. Push offsets are relative to
the words section.

Keep the raw capture within the operator session. It contains the target
application's command streams and can include inline data. The capture
file is created exclusively with mode 0600.
