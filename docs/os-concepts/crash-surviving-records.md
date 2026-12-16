# Crash-surviving records

Status: filled in by #53 (lastlog_format.h, with the CRC-32 from panic_journal.h).

## What it is
Small fixed-size records an OS writes while it runs so that, after a hang or a crash, the next
boot can read what the previous one was doing. Brook has two: the panic journal (a raw disk area
written from the panic path) and the last-log slots (two ext2 files rewritten every few seconds
with the kernel's recent text output).

## Why an OS cares
A hang leaves no panic message, and the screen may be dark. The only evidence is what reached the
disk before it. The write that is in flight when the machine dies may be cut short (torn), so the
format has to tell a complete record from a partial one, and a partial write must never destroy
the last complete record.

## Data layout or protocol
**Two slots, alternating.** Each record carries a sequence number. Record `n` goes to slot
`n mod 2`, so a write only ever overwrites the older slot. After a crash the reader decodes both
slots and takes the valid one with the higher sequence. Equal sequences in two valid slots cannot
come from one writer, so they are treated as ambiguous. Sequence numbers continue across boots: the next
boot starts at the newest sequence found plus one (1 on blank media), and saturates instead of
wrapping to 0, which reads as blank.

**Fixed size, allocated once.** A last-log file is exactly 65536 bytes, created at full size and
afterwards only overwritten in place. A running boot never allocates blocks or changes a file
size, so a hang in the middle of a write cannot corrupt filesystem metadata.

**Last-log file layout** (little-endian):

| Bytes | Field |
|---|---|
| [0, 8) | magic `BRKLLOG1` |
| [8, 12) | version, 1 |
| [12, 16) | payload bytes, at most 65472 |
| [16, 24) | sequence, never 0 |
| [24, 56) | boot id, ASCII, zero padded (not NUL-terminated when all 32 bytes are used) |
| [56, 60) | CRC-32 of the payload bytes |
| [60, 64) | CRC-32 of header bytes [0, 60) |
| [64, 65536) | payload, then zeros |

A decoder checks, in order: the length covers a header, the magic, the version, the header CRC,
then sequence not 0 and the payload length within both the format and the bytes read, then the
payload CRC. Boot id bytes outside printable ASCII decode as 0.

### Checksums
Both records use the CRC-32 of zlib, PNG and GPT (CRC-32/ISO-HDLC): the IEEE 802.3 polynomial
0x04c11db7, processed least significant bit first (reflected, 0xedb88320), initial value all
ones, final value inverted. The check value, the CRC of the ASCII text `123456789`, is
0xcbf43926. A CRC catches every torn write that changes any covered byte, but not a write that
never reached any covered byte. That is why the header has its own CRC, and why the payload length is in the
header.

## Pitfalls
- **A torn write mixes generations.** A new header over an old payload, or the reverse, must
  fail: the header CRC covers the payload CRC, and the payload CRC covers the payload.
- **Checksum exactly what the old code checksummed.** The C++ encoder computed both CRCs by
  reading back the bytes it had just written. The Rust encoder writes into memory it may not
  read (an uninitialized output buffer), so it computes them from the sources. The payload CRC
  covers the payload alone (not the zero fill after it), and the header CRC covers bytes [0, 60)
  including the boot id's zero padding. Covering one byte more or less changes every record.
- **The writer must not report a stale file as written.** If an encode is refused, the caller
  must skip the disk write: writing the buffer anyway would put the previous record back
  with an old sequence.

## References
- Brook: `src/kernel/src/lastlog_format.h`, `src/kernel/src/lastlog.cpp`,
  `src/kernel/src/panic_journal.h`; Rust `rust/shared/src/utilities/checksums/Crc32.rs` (shared with the GPT checks),
  `rust/kernel/src/diagnostics/login_records/LastLogFormat.rs`.
- CRC-32/ISO-HDLC parameters: the Catalogue of parametrised CRC algorithms (reveng.sourceforge.io/crc-catalogue);
  ISO/IEC 13239 and IEEE 802.3 clause 3.2.9.
