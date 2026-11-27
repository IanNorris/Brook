# On-screen agent status

The status panel is a small overlay in the primary output's upper right. It uses the desktop's current scale and colours, stays above fullscreen windows, and takes no keyboard focus. Only the prompt buttons consume a click. If a game has captured the pointer, use Ctrl+Alt+Esc to release it first.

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

For the desktop smoke runner, set `DB_AGENT_STATUS_HELPER` to the absolute path to this checkout's helper. The runner publishes its current phase and finish state only on the verified trial boot.
