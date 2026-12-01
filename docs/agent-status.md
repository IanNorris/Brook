# On-screen agent status

The status panel is a small overlay in the primary output's upper right. It uses the desktop's current scale and colours, stays above fullscreen windows, and keeps the app focused. Only its controls consume a click, and the text box owns keyboard input while chat is open. If a game has captured the pointer, use Ctrl+Alt+Esc to release it first.

The panel is included in completed desktop frames, including `framez`. Clear it before taking a clean screenshot or timing an unmodified scanout path. An overlapping panel requires composition, so direct scanout may be unavailable while it is shown. Window-buffer captures contain the application buffer only. A checked restart prompt has priority over agent status.

Use an existing authenticated v3 session. The helper defaults to a fixed status ID derived from the operator's public key. A restarted runner with the same operator key recovers the active panel with `id` or `status`. An explicit `--id` still selects a separately recorded run.

```sh
agent() { python3 tools/agent_status.py --session "$session" "$@"; }
agent set "Confirm build abc123"
agent step "Glass off stress test" --expected 30
agent next "Glass on stress test"
agent progress 50
agent step "Glass on stress test" --expected 30 --previous ok
agent next "BG3 load into scene"
agent prompt "Click Continue in BG3, then press Done" --extra skip --wait 90
agent finish "Trial complete"
```

A prompt prints a JSON result of `done`, `skipped`, `cancelled` or `timeout`. Handle each explicitly before advancing. A wait timeout exits with status 2 and leaves the prompt open. Use `wait PROMPT_ID` to resume waiting for the same prompt, or `clear` to cancel and dismiss the run. `finish` releases the run and shows the result for five seconds. A run with no updates expires after 10 minutes. The active indicator represents the status lease and grants no additional bridge permissions. A completed or expired fixed ID can be used for a new run with `set`. Calling `set` on the active ID preserves its existing state.

The guest accepts `bridge hardware agent-status` with `begin`, `step`, `next`, `progress`, `prompt`, `status`, `finish`, `clear`, `say`, `messages`, `ack` and `wait`. The helper supplies the boot guard through the existing bridge session. Each mutation is limited to one per 100 ms, and text fields hold up to 48 printable ASCII bytes, hex-encoded on the wire. Prompt IDs are assigned in the guest.

## Waiting for panel events

`hw_agent_status_wait(session, status_id, timeout_s, events, since)` makes one authenticated, boot-pinned request and waits in the guest. `status_id` defaults to the fixed operator ID. `hw_agent_status_id(session)` returns that ID without contacting the guest. The default timeout is 60 seconds and accepts values from zero through 60. The default events are `message`, `pause`, `resume`, `done`, `skip`, `ill_do_it` and `give_back`.

```sh
agent id
agent status
agent wait --timeout 60 --since 12
agent wait --timeout 30 --since 13 --events message pause
```

Every status response carries `event_cursor`. Pass the last observed cursor as `since` to await later events, then retain the returned cursor. A zero cursor includes retained events from the current run, which helps recover after a runner restart. The guest remembers the newest sequence for each event type and returns the matching types in `events`. Repeated events of one type coalesce. Use `messages --since MESSAGE_ID` to retrieve text from the separate eight-message queue. Operator replies do not emit `message`. A cursor ahead of the guest's sequence is rejected. Starting a new run clears old event matches and retains the monotonic sequence for this boot.

`wait_result` is `event`, `timeout` or `inactive`. CLI exit codes are 0, 2 and 3 respectively. The reply also contains the current panel state. Waits leave the lease, prompt and Pause state unchanged. A quick local Resume remains pending until the current Pause is acknowledged, and emits `resume` when input actually resumes. After a `pause` event, stop new work and acknowledge the exact `pause_id` before waiting for Resume.

Legacy `wait PROMPT_ID --timeout SECONDS` and `prompt --wait SECONDS` retain their 600-second limit by issuing successive guest waits of at most 60 seconds. Waiting requires the matching guest kernel with `event_cursor` and `wait` support. An older guest receives a clear compatibility error. Publish the helper and kernel together.

The guest checks events under the panel lock and sleeps with the lock released, at intervals of at most 20 ms. The existing bridge serves one command connection at a time, so a wait occupies that lane until a matching event, inactivity or timeout. Local controls remain usable. Use short waits when other bridge work is needed, and include `pause` in ordinary input waits. A narrow filter can deliberately leave Pause pending until its timeout. A transport failure does not retry the wait. Reconnect to the same boot and use the saved cursor to recover. The stable ID identifies a panel and grants no authority beyond the existing authenticated bridge policy. Older randomly assigned IDs still need their saved value.

For the desktop smoke runner, set `DB_AGENT_STATUS_HELPER` to the absolute path to this checkout's helper. The runner publishes its phases on the verified trial boot and checks input ownership and chat between actions.

## Local takeover, Pause and chat

**I'll do it** transfers the current step to the local seat. **Done** marks it
complete and returns input, and **Give back** returns input without marking it
complete. Poll `check --wait-local SECONDS` between steps and before input
bursts or restarts. Exit status 3 means input is still local at the deadline.
Exit status 4 means Pause is pending. The status reply includes `input`,
`step_id`, `pause_id`, `pause_acknowledged` and the newest chat message ID.

**Pause** stops new agent input and opens chat for a reason. It remains set
through an in-flight command. Acknowledge the exact pause with
`ack --pause-id ID`; the panel says **Paused: waiting for you**. Read the reason
with `messages --since ID` and reply with `say TEXT`. Only the local **Resume**
button resumes input. If it was clicked before the acknowledgement, the request
takes effect as soon as that pause is acknowledged. Any earlier prompt remains
available, and the elapsed step timer excludes the pause interval.

No rollback is implied. The agent can adjust its plan with the person at the
machine, including stopping and arranging an explicitly requested rollback.
A pause rejects new bridge input and restart or commit commands, but cannot
cancel a command or reboot already dispatched. Input releases can still drain
a previously delivered press. Do not treat chat text as a shell command.

Press **Super+A** or the **Chat** button to edit a message. Enter sends,
PgUp/PgDn scroll through retained lines, and Esc or Super+A returns keyboard
input to the app. A captured mouse can be released with Ctrl+Alt+Esc.
The ordinary app remains focused. The local seat's chat keys and button presses
do not reach the app, and bridge-injected events cannot post local-seat
messages. Chat retains the latest eight messages for the current run.

Use `messages --since ID` to poll in increasing order. Each entry has an ID,
a monotonic guest tick in milliseconds, and its source. If the oldest retained
ID is later than your cursor plus one, a message fell out of the queue. Use
`say TEXT` to reply. The local-seat and operator text is input to the agent
and grants no new authority. Submitted text appears in the boot log and may
appear in captures. The smoke runner records received messages
in the trial's JSONL audit file and waits at checkpoints during Pause. Keep `DB_AGENT_STATUS_HELPER` unset for
unmodified performance measurements.

## AD wait verification

The 28 November 2026 fixture passed on four-vCPU KVM using the authenticated v3 kernel. Each of the seven events woke a blocked wait after local USB mouse or keyboard input. Each wait issued exactly one guest request. The recorded input-to-return intervals were 0.20–0.49 seconds, including the fixture's deliberate mouse/key delays. A 150 ms timeout returned in 245 ms including authentication and transport. Cursor replay checks, a fresh client's recovery of the active fixed ID, prompt completion, Pause acknowledgement, input and restart refusal, chat and panel expiry passed. Evidence is in `build/qemu-wait-proof/verdict.json` in the `work/agent-status-wait` checkout.

Both focused C++ tests passed, including the real guest wait function with deterministic sleep and local-input hooks. All 84 focused Python wait, hardware and MCP protocol tests passed. The normal and authenticated Release builds succeeded, and compiled entry and scheduler audits passed for the authenticated kernel. Logs are in `build/wait-proof/`. This evidence covers a disposable QEMU guest and host fixtures. Physical hardware was not exercised.
