# Input injection

Status: filled in by #49 (inject_parse.h, the C-string example of #103).

## What it is
Synthetic input events a test harness sends to the OS instead of a person: key presses, mouse
buttons and pointer motion that the OS delivers exactly as it would deliver a real device's.
Brook takes them as `inject ...` commands on its debug channel.

## Why an OS cares
Automated tests of a desktop need input. Injected events must look like real ones (a relative
mouse motion reaches pointer-locked games as raw motion, not as a cursor warp), and the parser that
reads them faces whatever the channel delivers, so it must refuse anything malformed instead of
guessing.

## Data layout or protocol
Each command is one text line of at most 255 bytes (the 256-byte command buffers also hold the
terminator). The arguments parsed here:

| Command | Arguments | Accepted |
|---|---|---|
| `inject button B D` | `B` one digit, `D` a word | `B` is 0 (left), 1 (right) or 2 (middle), then exactly one space; `D` is exactly `down` or `up` |
| `inject rel DX DY` | two signed decimals | an optional `+` or `-`, digits, exactly one space between, nothing after; each in -4096..4096 |

A number's magnitude is checked against 1000000 after every digit, so a long run of digits is
refused before it can overflow; leading zeros are allowed in any number. Outputs are produced only
for a fully valid command.

## Pitfalls
- The arguments arrive as a NUL-terminated C string. The Rust port never looks for the NUL: the
  C++ facade measures the string, reading at most 256 bytes, and text longer than 255 bytes is
  refused (rust/README.md step 1b, "NUL-terminated strings").
- The original C++ wrote some outputs (the first delta, the button) before it knew the command was
  valid. Its callers ignored them on failure; the port writes nothing unless the whole parse succeeds.
- Separators are exact: a tab, two spaces or a trailing space make the command invalid.

## References
- Brook code: src/kernel/src/inject_parse.h (C++ original), rust/kernel/src/input/injection/InjectParse.rs,
  src/kernel/src/rust_facade/InjectParse.h, the `inject` verbs in src/kernel/src/net.cpp.
- USB HID usage tables, Generic Desktop page (pointer X and Y as relative values) and Button page
  (button 1 primary, 2 secondary, 3 tertiary).
