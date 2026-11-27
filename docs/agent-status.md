# On-screen agent status

The status panel is a small overlay in the primary output's upper right. It uses the desktop's current scale and colours, stays above fullscreen windows, and keeps the app focused. Only its controls consume a click, and the text box owns keyboard input while chat is open. If a game has captured the pointer, use Ctrl+Alt+Esc to release it first.

The panel is included in completed desktop frames, including `framez`. Clear it before taking a clean screenshot or timing an unmodified scanout path. An overlapping panel requires composition, so direct scanout may be unavailable while it is shown. Window-buffer captures contain the application buffer only. A checked restart prompt has priority over agent status.

Use an existing authenticated v3 session. Pick one fresh ID for the whole run, and reuse it for every update.

```sh
run=$(python3 -c 'import uuid; print(uuid.uuid4().hex)')
agent() { python3 tools/agent_status.py --session "$session" --id "$run" "$@"; }
agent set "Confirm build abc123"
agent step "Glass off stress test" --expected 30
agent next "Glass on stress test"
agent progress 50
agent step "Glass on stress test" --expected 30 --previous ok
agent next "BG3 load into scene"
agent prompt "Click Continue in BG3, then press Done" --extra skip --wait 90
agent finish "Trial complete"
```

A prompt prints a JSON result of `done`, `skipped`, `cancelled` or `timeout`. Handle each explicitly before advancing. A wait timeout exits with status 2 and leaves the prompt open. Use `wait PROMPT_ID` to resume polling the same prompt, or `clear` to cancel and dismiss the run. `finish` releases the run and shows the result for five seconds. A run with no updates expires after 10 minutes. The active indicator represents the status lease and grants no additional bridge permissions.

The guest accepts `bridge hardware agent-status` with `begin`, `step`, `next`, `progress`, `prompt`, `status`, `finish` and `clear`. The helper supplies the boot guard through the existing bridge session. Each mutation is limited to one per 100 ms, and text fields hold up to 48 printable ASCII bytes, hex-encoded on the wire. Prompt IDs are assigned in the guest. Waiting polls with separate short requests, so other bridge operations can continue.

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
