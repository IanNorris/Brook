# Mission Control relay cut-over packet

Coordinator-owned rollout. Wait until the RTX, Dell and existing QEMU jobs are
idle. Preserve the current Mission Control state and capture the old commit and
client entry points before changing any of them. The rollout changes host
routing only. The hardware read-only smoke uses existing guest firmware.

## Revision and entry points

Use the commit containing this packet from `codex/bridge-via-mc-p1`. The live
checkout at preparation time was `a8d86aed`. Verify that it is an ancestor and
fast-forward. Keep the server, client and worker at the same revision.

| Entry point | Required change |
| --- | --- |
| Live Mission Control | Fast-forward `/data/Programming/Brook/mission-control`. The user service runs `tools/mission-control/server.py` there. |
| Hardware and command-line tools | Load `tools/vm_bridge/hardware.py` and its transport modules from the same live revision. Replace references to these files in older worktrees and long-running Python interpreters. |
| MCP and Codex hardware tools | Point the Brook VM server registration at the live checkout's `tools/vm_bridge/server.py`. Restart the MCP after setting its managed environment. The same file supplies the `--call` CLI. |
| RTX maintenance and receivers | Run `scripts/rtx_smoke_update.py`, `scripts/hardware_upload.py`, and `scripts/hardware_promote_slot.py` from the live revision. Install the matching bulk, update and store protocol modules from that revision. |
| RTX bin helpers and `xfer.py` | They prepend relative `tools` directories. Run them with working directory `/data/Programming/Brook/mission-control` and the RTX machine ID. |
| `fetch.py` and bulk workflow | Use `tools/fetch.py` and `tools/hardware_bulk_workflow.py` from the live revision. Keep past fetch receipts in their original locations. Reattach each recorded physical guest for its machine identity before continuing a run. |
| Development VMs | Route `tools/vm_bridge/server.py` to a broker-owned registry. The active QEMU process and run artifacts remain on the same host as the broker. |
| Portable QEMU | Install the matching portable MCP and transport modules. Set its machine ID to a broker entry in `portable_descriptors`. |

The robot endpoint `GET /api/relay/robot/<machine>` supplies the current
command, lease and queue, and ten recent operations. It accepts an agent's
relay credential or the paired desktop device explicitly bound to that
machine. The desktop consumer should use its paired device credential. The
taskbar consumer is developed separately.

## Stage configuration

1. Record the old live commit and current checkout paths, service environment
   and tool registration. Save the existing service environment privately.
   Stage the exact source revision in the live checkout once the rollout window
   opens. Use `git merge --ff-only <reviewed-revision>`.
2. Create a private JSON file and set `MC_RELAY_CONFIG` to its path in
   `~/.config/brook-mission-control.env`. Give each relay agent its own
   generated bearer file and configure the hash under
   `agents.<id>.bearer_sha256`, plus `display_name` and `priority`.
   Record verified physical endpoints under `machines.<id>`, using the
   channels `command`, `bulk`, `update` and `store` where available.
   Pin each development VM machine to an absolute directory under
   `vm_registries`. Pin each portable VM to the broker-visible absolute
   private descriptor path under `portable_descriptors`. Bind desktop device names to machines under
   `robot_devices`. Use the existing Mission Control TLS identity. Guest
   operator credentials remain on the client.
3. Stage the client environment in each managed process
   `BROOK_MC_RELAY_URL` (the HTTPS origin), `BROOK_MC_RELAY_CA` (the pinned CA
   file), `BROOK_MC_RELAY_TOKEN_FILE` (private agent file),
   `BROOK_MC_RELAY_REQUIRED=1`, and `MC_MACHINE`. Set
   `BROOK_MC_RELAY_SESSION` to describe the work. Use
   `BROOK_MC_RELAY_CLASS=ro` for the physical doctor smoke.
4. Restart `brook-mission-control.service` using `systemctl --user restart`.
   Check its journal and the paired board. Restart the MCP and any other
   persistent client. Once the smoke passes, create a persistent
   `${XDG_CONFIG_HOME:-$HOME/.config}/brook/relay-required` for each managed
   account so a shell with a missing environment still refuses direct access.

## Rollout smoke

- On the staged revision, run the isolated TLS and guarded QEMU smoke first.
  Exercise `vm_sessions` through the typed relay and verify an RO
  physical-style doctor, authenticated v3 command and exact-hash bulk put/get
  against the disposable QEMU guest. Check that each operation appears on
  the machine card and robot feed.
- In the idle coordinated window, attach and run only `hw_doctor` on each
  physical machine. Use its known machine ID and its existing operator
  credential. Verify the bridge boot identity, Dell Intel graphics and RTX
  NVIDIA identity. Check that the board shows each status probe as observed
  relay activity. A failed or ambiguous identity stops the rollout.
- In a disposable managed shell, unset the URL and verify that the updated
  client refuses direct access. A rejected TLS, route or lease attempt should
  also fail without dialing the supplied machine address.
- Inspect command history and the robot feed for observed counts and lease
  labels. Opaque v3 results describe transport only. Guest-side enforcement
  of the physical read-only class is a P2 gate.

## Rollback

Stop new dispatch and let current streams drain. Retain the new Mission
Control state and activity log. Restore the previous service revision and
environment from step 1, restart the service, and restore the previous client
entry points and environments as one unit. Remove only the managed marker
created for this rollout. Recheck the paired board and read-only doctor using
the restored clients.

For an emergency direct call while the managed revision is installed, set
`BROOK_MC_DIRECT_OVERRIDE` to a short incident reference for that invocation.
The client records the reason, timestamp and operation in its private
`brook/direct-access.jsonl` before opening the direct path. Include the audit
in the coordinator record when Mission Control returns. Preserve the local log.
