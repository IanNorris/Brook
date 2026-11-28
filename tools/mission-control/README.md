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

Collections: `agents`, `machines`, `tasks`, `events`, `shots` (the server stamps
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

## Screenshots

    mc shot shot.png --task <task-id> [--agent <id>] --caption "what it shows"
    some-capture-cmd | mc shot --from-stdin --task <task-id> --caption "…"

Uploads the image (PNG/JPEG/WebP, magic bytes checked, max 8 MB) via
`POST /api/media?task=&agent=&caption=` (token required; fields may also be
`X-MC-Task/Agent/Caption` headers, percent-encoded) and posts a feed event
`who=<agent or $MC_WHO>`, `text=<caption>` carrying `shot=<id>` (`--no-event` skips it).
Rows live in the `shots` collection (`{task?, agent?, caption, at, file, w?, h?}`);
files are served openly at `GET /media/<id>` (immutable cache) and shown as
thumbnails on task rows, in "Latest screenshots", and in the feed, with a
keyboard-friendly lightbox (Esc, left/right). Thumbnails are the originals
scaled by CSS.

Files are stored in `<MC_DATA_DIR>/media/`. Only the newest 300 shots stay
listed; older ones are archived, never deleted: file moved to
`media/archive/YYYY-MM/`, row appended to `media/archive.jsonl`, browsable at
`GET /archive` (by month). A plain `DELETE /api/shots/<id>` archives too;
`?purge=1` really deletes (for mistakes, e.g. a private screenshot).

Desktop agents: the bridge's frame capture (framez/screenshot via the
brook-vm tools) saves PNGs on the host; pass the path to `mc shot` or pipe it.
Do not upload screenshots showing private content (sign-in pages, personal
messages, tokens); crop them or skip them.

## Test

    python3 test_mission_control.py
