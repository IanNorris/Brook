# Brook own-channel Zcull context-switch capability V1

The optional Brook parameter `GP_BROOK_ZCULL_CTXSW_BOUND_V1` has value
`0x42524f4f4b000004ULL`. It follows the three existing private Brook
GETPARAM values ending in 1, 2 and 3. The public Linux v7.0 Nouveau
UAPI header `include/uapi/drm/nouveau_drm.h` assigns GETPARAM values
through 20. This private value is distinct from those and the other
Brook values on the trial branch. Keep it out of upstream Nouveau
changes.

Use the existing 16-byte DRM_NOUVEAU_GETPARAM structure on the DRM file
that created the channel. Supply the positive signed-32-bit application
channel ID returned by CHANNEL_ALLOC in its `value` field. On success
the kernel replaces `value` with the following status.

| Result | Meaning |
| --- | --- |
| 1 | Live own graphics channel, confirmed separate-buffer bind and readback |
| 0 | Live own channel using stock admission, including confirmed refusal, or non-GR |
| EINVAL | Invalid ID or request size, or parameter unknown to an older kernel |
| ENOENT | ID absent from this file, including a freed ID |
| ENODEV | Dead, abandoned, poisoned, retained, uncertain or unavailable channel |
| ENOTTY | Backend does not provide the query |
| EFAULT | User copy failed |

IDs have file scope. Duplicated descriptors share their existing DRM
file identity. A numeric ID on a different open file selects only that
file's own channel, if present. IDs do not wrap or get reused within
a file.

The file mutex serializes lookup with channel allocation, free and
queue pumping. The query copies its input once before the generic
pump and acquires AUX for the live backend snapshot. It neither
advances queue state nor issues firmware controls. The backend
checks the actual channel and VAS slots, ownership, retention,
transport and GR liveness. Only the actual `Stage::Bound` state
can produce a positive result, after confirmed separate-buffer mode
readback in `zcull::Finish`.

Lifetime is tied to that channel. The existing checked teardown
retires the owner before resetting its context, and refusal or
uncertainty during create cannot publish a bound channel. In-boot
GR stop and regolden refuse while a bound or retained context owns
backing. Terminal GR stop can still proceed, so bound-channel
submission now checks the same liveness conditions under AUX before
ring writes. A loss marks the submitting channel failed. RC death,
retention and terminal loss cannot silently convert a previously
confirmed live channel into a stock executable channel.

Retention applies to an entire VAS. A failed sibling creation whose
cleanup has not been confirmed can therefore make another previously
bound channel unavailable. The bound-only gate conservatively fails
that channel's next submission because the VAS mapping may remain
uncertain. The stock submission path and baseline file poison policy
retain their existing semantics. Both status classification and the
bound-only submission decision use the same host-tested pure
liveness predicate.

The NVK client must require successful return and value exactly 1
for every actual graphics submission channel of its logical device,
before allowing context-switch-dependent Zcull load behavior. Any
unsupported query, refusal or error selects conservative behavior.
After channel recreation, the new ID requires a new query. Context
loss continues to mean device/channel failure. Geometry, boot flags
and diagnostic counters are insufficient as admission evidence.

This ABI retains the existing Nouveau version, structure layout and
default-off Zcull bind policy. Ordinary valid GETPARAM requests keep
their existing queue pump. The documented capability is subject to
owner review and matched hardware acceptance before release.
