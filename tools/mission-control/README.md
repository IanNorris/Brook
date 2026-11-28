# Brook Mission Control

A small status board for the build host. Agents, scripts and machines push
status in over HTTP; browsers on the LAN watch it update live over a
WebSocket. Standard-library Python 3, one asyncio process, no dependencies.

- Page: `http://<build-host>:9150/` (LAN and localhost)
- Read API: `GET /api/state`, `GET /api/<collection>`, `GET /api/<collection>/<id>`, `GET /healthz`
- Write API (needs `Authorization: Bearer <token>`):
  `PUT /api/<collection>/<id>` (replace), `PATCH` (merge; a `null` value
  removes a field), `DELETE`, `POST /api/events` with `{who, text}` (server
  stamps `at`), `POST /api/import` with `{collection: {id: row}}` (verbatim).
- WebSocket `/ws`: a `{"type":"state"}` snapshot on connect, then
  `{"type":"put"|"delete", collection, id, row?}` deltas.

Collections: `agents`, `machines`, `tasks`, `events` (the server stamps
`updated` on agents and machines, and keeps the newest 500 events).

State and token live outside the repo, in `MC_DATA_DIR`
(default `/data/Programming/Brook/notes/mission-control/`): `state.json`
(atomic temp+rename writes) and `token` (mode 600, generated on first run).
If `state.json` is missing at start, rows under `seed/[data/mc/]<collection>/<id>.json`
are imported.

## Run

    ./install.sh                                   # user unit, enabled and started
    systemctl --user stop|start|restart brook-mission-control
    journalctl --user -u brook-mission-control

`install.sh` points the unit at the checkout it lives in; re-run it after the
checkout moves. Overrides (`MC_PORT`, `MC_BIND`, `MC_DATA_DIR`) go in
`~/.config/brook-mission-control.env`. By hand: `./server.py --port 9150 --bind 0.0.0.0`
(`--bind 127.0.0.1` for local only).

## Report with `mc`

    mc agent <id> --name "Desktop agent" --machine rtx --status running --task "…" --progress 40 --detail "…"
    mc machine rtx --state busy --build "…" --activity "…"
    mc task <id> --title "…" --owner Codex --lane Compat --status ready --priority high --note "…"
    mc event --who "Desktop agent" "message"
    mc get [collection [id]];  mc delete <collection> <id>;  mc import <file.json|seed-dir>

Row commands merge; `--replace` sends the whole row, `--unset f` drops a field,
`--set k=v` sets any other field. Env: `MC_URL` (default
`http://127.0.0.1:9150`), `MC_TOKEN_FILE` or `MC_TOKEN`.

## Test

    python3 test_mission_control.py
