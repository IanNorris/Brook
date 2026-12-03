# Debug bridge through Mission Control

Status: P1 approved on 3 December 2026. The rollout starts with opt-in
server and client work. The guest listener stays as it is during P1.

## Approved phases

- P1 adds an HTTPS relay, declared-operation registry, wire accounting,
  command log and last-active feeds, and a lease queue for each class.
  The v3 encrypted stream passes through unchanged. Existing direct
  clients can still connect and reported direct activity is labelled unmanaged.
- P2 adds the bounded guest read-only listener, the positive operation
  and artifact allowlist, and dedicated capture/fetch paths outside the
  mutating job pool.
- P3 adds signed grants and guest receipts, boot-bound fencing and
  mandatory relay enforcement. The guest generates a receipt key and
  Ian confirms enrollment of its public half. The signed set carries
  the public verification key for grants.

Priority is operator, coordinator, trial agent, then background. Waiting
adds one level every 15 minutes. An idle lease expires after 10 minutes
and re-queueing is required after four hours. A takeover needs an audit
reason and operator or coordinator authority. P1 can retire its own
streams. Guest fencing or grant expiry provides enforcement in P3.

The first guest read-only fetch policy covers the specified Brook stamps,
desktop and profiler outputs under `/tmp` and the approved
`/data/home/aq-*`, `/data/home/prof` and `/data/home/gfxcap` paths.
Configuration and credential files stay outside that policy. Coordinate
the enforcement cut-over around overnight RTX runs.

## Routing and visibility

Give every enrolled machine a stable Mission Control ID. A route binds that ID to a physical bridge endpoint or a QEMU host worker and VM instance. It also records the observed boot identity. The server selects the destination from its registry. Clients supply a machine ID and typed operation, never an address or arbitrary forward target. QEMU lifecycle operations go through a host worker with a bounded command set for registered instances. A new VM instance or guest boot invalidates old guest stream and artifact handles.

Put relay admission in the shared bridge client below `Hardware()`, the CLI and the MCP adapters. Preserve caller methods and result types. Route `hw_*` and `vm_*` operations through the same admission path, including local VM lifecycle, captures, status and transfers. Use a machine-scoped endpoint for typed admission and bounded binary streams. A lease holder may have separate control and bulk substreams under the same lease. Mission Control independently observes admission, authenticated agent ID and display name, target, connection lifetime, wire bytes, throughput and relay errors. Its clock drives last-active. Queued requests and heartbeats alone do not advance command last-active.

Command names and summaries come from a finite operation registry, with fields such as a preset ID and requested item count. Raw `hw_command` is recorded as a generic command. Do not collect arguments, paths, environment variables, output or credentials. Since v3 payloads stay opaque, a client-declared operation is marked unverified until the guest acknowledges the normalized operation. Use minimal guest-signed receipts for accepted, running and terminal states and, when available, logical transfer progress. Bind each receipt to machine, boot, lease generation, operation, stream and receipt sequence. A QEMU host worker provides equivalent receipts for its own operations. Wire progress and verified logical progress have distinct labels. A lost stream records a transport outcome and leaves the operation outcome unknown until reconciled.

Feed admitted operations and verified state into the command log, machine card and robot popup. Show the active operation, elapsed time, progress, attached agent and named session, plus the recent command history. Publish the minimum display metadata to the guest through a signed control message so presence reflects broker activity. The decision board can link a queued or blocked operation to a question and notify the affected agent when it is answered. A decision-board answer does not confer a lease or guest permission.

## Lease queue and guest enforcement

Each machine has one read/write/execute lease and a separate read-only lease. Each class has its own queue. Use FIFO within declared priority, with the existing request time as a tie-breaker. Show both holders, queues, advisory estimated durations and expiry in Mission Control and the robot popup. Reservation grants notify the next agent and expire if unclaimed. Holders renew by heartbeat and can release a lease early. A coordinator can change priority or take over with a recorded reason. Show a pending takeover until the old holder is fenced.

A short-lived signed admission grant binds the authenticated client, machine, boot, lease generation, role and operation to the guest session. The guest verifies the public key for broker grants separately from v3 client authentication. Mission Control holds no guest operator keys. Guest receipts use a separate enrolled device key whose public half is registered at the broker. The relay never decrypts a v3 payload. A grant cannot substitute for v3 authority. Close or fence direct and legacy listeners when each machine enters managed mode.

The current guest listener serves one connection at a time. Add a bounded second guest session for read-only operations, with its own buffers and deadline budget. Keep the existing mutating-session job and upload limits and cap RO stream concurrency independently. The guest authorizes each dispatched operation against the role and a positive allowlist. RO can inspect doctor/status, stats, logs, screenshots, windows, apps and existing artifacts. Job execution, input, launches, power changes, feature staging, file writes and arbitrary shell commands require the mutating lease. Implement captures and existing-file fetches as typed internal handlers. Where the current client launches a bulk helper through a job, migrate that operation before offering it in RO. Scope artifact handles to the machine and boot, check allowed origin and path and use stable reads. A read-only fetch uses zero mutating job slots.

On expiry, release or takeover, stop accepting streams and fence the old generation in the guest or host worker. Close relay streams and reconcile accepted operations. Hand off mutation only after the guest acknowledges fencing and drains or safely cancels in-flight work, or the old grant expires and the worker can prove the old operations are terminal. Closing the relay socket does not stop a process already executing. If an outcome cannot be recovered, keep that slot unavailable for mutation and expose the reason. A reboot clears old boot-scoped authority. The broker persists queue, fencing generations and admitted-operation identities across restart, then reconciles outstanding work before issuing new mutating grants. No automatic command replay.

## Transfer and interruption

Stream with bounded per-stream buffers, backpressure and separate idle and overall deadlines. Bulk transfers must not block control and RO snapshots. Keep transfer bytes out of logs and disk storage in normal relay operation. An explicit artifact save is a separate operation with its own retention. Keep existing end-to-end checksums and segmented transfers until larger single artifacts have their own bounded resume protocol. The broker reports wire counters without buffering the file or performing a second digest pass.

Retain guest request IDs across retries and keep each host attempt receipt. A reconnect gets a new stream handle under the same operation and guest request ID when the lease permits. After an uncertain result, query status or resume the same request before attempting new work. The guest still reclaims stalled upload slots and recycles fetched terminal jobs through its bounded recent-result cache. Eviction of a terminal record is distinct from an operation that never reached the guest. RO reads use their own streams and do not extend mutation lifetimes.

Default to fail closed when Mission Control is unavailable. Attended recovery through the local console remains available. Any network break-glass override would need a separate review of who can authorize it and how its durable audit record returns to the board. Managed clients never silently reconnect direct.

## Migration and acceptance

1. Publish the operation registry and map caller paths in the Python client, CLI, MCP, Codex tooling, `rtx-smoke`, `fetch.py` and `xfer.py`. Start with disposable QEMU, then add guest v3 admission and typed RO handlers. Preserve request and fetch formats where possible.
2. Exercise the broker against both lease classes and pin machine identity. Compare the command log to terminal receipts and observed transfer bytes. Test wrong-boot and expired grants, role escalation, mislabeled operations, revocation during an upload and handoff after a broker restart.
3. Move host clients and tools together for each machine, starting with observation. Test direct routes and fail-closed behavior after enforcement is switched on. Publish presence from broker state and remove redundant voluntary command reporting after parity.
4. Compare direct and relayed multi-GB transfers using the same checksummed artifact. Record throughput, RSS, control latency and resume after injected disconnects. Exercise RO fetch while a mutating upload is stalled and verify no use of the mutating job pool. Check logs for sensitive fields and verify the robot popup and board agree about the queue and active operation.

Review decisions: agree the guest signing-key enrollment and receipt transport, confirm the first RO artifact and screenshot scopes, and approve priority aging and takeover rules before enforcement.

## Local v3 guest check

Run this on the disposable guarded QEMU fixture with a previously verified
v3 pair and that pair's matching kernel-build directory. The QA step starts
a loopback-only HTTPS relay with ephemeral TLS and broker credentials. It
checks that the real guest command channel and the bulk receiver work
through the broker, using an unusable guest address in the client. The
artifact receipt records only the random test file's hash and relay
metadata.

```bash
BROOK_QEMU_RELAY_QA=1 flock /tmp/brook-qemu.lock nix-shell --run \
  'python3 scripts/check_dell_image_qemu.py --pair "$PAIR" --kernel-build "$KERNEL_BUILD" --output "$OUT" --bridge-v3-qa "$QA_OPERATOR"'
```

Pass requires `GUARD_BRIDGE_RELAY_QEMU_PASS` in the fixture log and
`run-1/relay/verdict.json` in the output.
