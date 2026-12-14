# BRKVOL1 v1.0 on-disk format (frozen)

Status: **frozen for v1.0, suite 1** (11 Dec). Readers and writers: the C
reference library `src/shared/crypt/brkvol.{h,c}` (kernel and host), the host
tool `tools/brookvol/brkvolctl`, and the Python prototype `tools/brookvol/brookvol.py`.
The test vector `src/tests/test_brkvol/vector.img` (with `vector.softtpm.json`)
and `tools/brookvol/vectors.json` pin every rule below; `test_brkvol` reproduces
them in C. Any change to a byte position, label or derivation here is a new
major version or a new suite, never an edit of v1.0.

All integers are little-endian. "HKDF" is HKDF-SHA-512 (RFC 5869). Strings in
`"quotes"` are ASCII without a terminator.

## 1. Layout inside the partition

| Offset | Size | Contents |
|---|---|---|
| 0 | 64 KiB | header copy A |
| 64 KiB | 64 KiB | header copy B |
| 128 KiB | to data offset | reserved (re-encryption journal, growth) |
| data offset | data bytes | data area: 4096-byte units, XTS-encrypted |

- `data offset` is a multiple of 4096 and at least 128 KiB. Default 16 MiB.
- `data bytes` is a multiple of 4096. The filesystem inside (ext2) sees a device
  of exactly `data bytes`.

## 2. Header copy (65536 bytes)

| Off | Size | Field |
|---|---|---|
| 0 | 8 | magic `BRKVOL1\0` |
| 8 | 2 | version major = 1 |
| 10 | 2 | version minor = 0 |
| 12 | 4 | header copy size = 65536 |
| 16 | 8 | sequence number |
| 24 | 16 | volume UUID (random) |
| 40 | 2 | suite id = 1 |
| 42 | 1 | data-unit shift = 12 |
| 43 | 1 | integrity mode = 0 (none) |
| 44 | 4 | flags: bit 0 = re-encryption in progress; any other bit set = refuse to write |
| 48 | 8 | data offset (bytes) |
| 56 | 8 | data bytes |
| 64 | 2 | slot count = 8 |
| 66 | 2 | slot size = 4096 |
| 68 | 4 | VMK epoch (starts at 1) |
| 72 | 8 | re-encryption pointer (units below it use the current epoch) |
| 80 | 12 | previous-VMK GCM nonce (only while re-encrypting) |
| 92 | 48 | previous VMK (32) + GCM tag (16) |
| 140..447 | | zero (reserved) |
| 448 | 64 | SHA-512 checksum |
| 512 | 64 | HMAC-SHA-512 header MAC |
| 576..4095 | | zero (reserved) |
| 4096 | 8 × 4096 | key slots 0..7 |

- **Checksum** = SHA-512 over the whole 64 KiB copy with bytes [448, 576) zeroed.
  It detects torn writes and corruption before any secret is known.
- **MAC** = HMAC-SHA-512 keyed with `HKDF(ikm = VMK, salt = volume UUID,
  info = "BRKVOL1 header-mac", 64 bytes)` over the copy with [512, 576) zeroed
  (so it covers the checksum).
- **Copy selection:** parse both copies, drop any whose structure or checksum
  fails, take the **highest sequence number only**. After unlock, a MAC
  failure on that copy is tampering (`BRKVOL_E_TAMPER`): never fall back to
  the older copy, which could resurrect removed slots.
- **Commit:** sequence + 1, write copy `(seq odd ? B : A)`, flush, write the
  other copy, flush.

**Header AAD** (56 bytes, the immutable fields) = magic (8) ‖ version major (2)
‖ version minor (2) ‖ copy size (4) ‖ UUID (16) ‖ suite (2) ‖ unit shift (1) ‖
integrity (1) ‖ data offset (8) ‖ data bytes (8) ‖ slot count (2) ‖ slot size (2).

## 3. Key slot (4096 bytes)

| Off | Size | Field |
|---|---|---|
| 0 | 1 | state: 0 empty, 1 active |
| 2 | 2 | factor mask: 1 passphrase/PIN, 2 recovery key, 4 TPM, 8 hybrid KEM (AND) |
| 4 | 16 | slot UUID (random) |
| 20 | 32 | label, UTF-8, zero padded |
| 52 | 4 | VMK epoch wrapped (must equal the header epoch) |
| 56 | 32 | HKDF salt (random) |
| 88 | 4+4+4 | Argon2id m (KiB), t, p (zero without factor 1) |
| 100 | 32 | Argon2id salt |
| 132 | 16 | TPM binding id |
| 148 | 2 | PCR bank (TPM_ALG_SHA256 = 0x000B) |
| 150 | 4 | PCR mask (bit n = PCR n) |
| 156 | 48 | policy digest, zero padded (32 bytes used for SHA-256) |
| 204 | 2 | sealed blob length (≤ 1008) |
| 206 | 1008 | sealed blob |
| 1216 | 48 | KEM recipient fingerprint |
| 1264 | 97 | ECDH P-384 ephemeral point |
| 1368 | 1568 | ML-KEM-1024 ciphertext |
| 2936 | 8 | zero (reserved) |
| 2944 | 12 | wrap nonce (random) |
| 2956 | 48 | wrapped VMK (32) + GCM tag (16) |
| 3004..4095 | | zero (reserved) |

Fields for factors a slot does not use are zero. A reader must not act on them.

**Wrap:** `AES-256-GCM(KEK, nonce, VMK, AAD = header AAD ‖ slot index (1 byte) ‖ slot[0, 2944))`.
The AAD covers the factor mask, KDF costs, PCR mask, policy and blob, so a
rewritten Argon2id cost or PCR mask fails the unwrap.

**KEK** = `HKDF(salt = slot HKDF salt, ikm = concat over set factor bits in
ascending order of (u16 factor id, u16 secret length, secret), info =
"BRKVOL1 kek" ‖ volume UUID ‖ u16 factor mask ‖ slot UUID, 32 bytes)`.

Factor secrets:

| Bit | Secret |
|---|---|
| 1 | Argon2id(password = NFC UTF-8 passphrase or PIN, salt = slot Argon2id salt, m, t, p, ad = "BRKVOL1 passphrase" ‖ volume UUID), 32 bytes, version 0x13, no key |
| 2 | the 32-byte recovery secret |
| 4 | the 32-byte TPM-sealed secret (section 5) |
| 8 | the 64-byte hybrid KEM shared secret (design 5.5; reserved, no v1 writer yet) |

After any successful unwrap the header MAC must verify under the recovered VMK
(key commitment for GCM). Unlock tries active slots in index order and skips,
without any expensive work, every slot needing a factor the caller did not
supply. Readers cap Argon2id memory (kernel: 1 GiB) and skip slots above it.

## 4. Data area

- Unit = 4096 bytes. Unit `n` is at `data offset + n * 4096`.
- Cipher: AES-256-XTS (IEEE 1619), tweak = `n` as a 128-bit little-endian
  integer, no ciphertext stealing (whole units only).
- XTS key = `HKDF(ikm = VMK, salt = volume UUID, info = "BRKVOL1 xts
  AES-256-XTS-4096" ‖ u32 epoch, 64 bytes)`; K1 = bytes 0..31, K2 = 32..63.
  K1 == K2 is refused.
- No integrity tags (Ian, 9 Dec): XTS gives confidentiality only. TRIM is
  allowed and reveals which units are free.

## 5. TPM slots (design 5.4, Ian 11 Dec)

Two enrolments use factor bit 4:

| Mask | Name | Use |
|---|---|---|
| 0x4 | **TPM-only** | **default for dev/test machines**: unlocks with no prompt |
| 0x5 | TPM+PIN | optional: PIN through Argon2id outside the TPM |

- **Binding id** = first 16 bytes of SHA-384(Name of the SRK). The SRK is a
  transient primary in the owner hierarchy from a fixed template, so its Name
  is stable per TPM until an owner clear. A reader offers the local binding id;
  slots with a different id are skipped and **no TPM command is sent for them**.
- **SRK templates** (byte-exact, `tpm2_wire.h`): nameAlg SHA-256; attributes
  fixedTPM | fixedParent | sensitiveDataOrigin | userWithAuth | noDA |
  restricted | decrypt; template 1 = ECC P-384, AES-256-CFB; template 2 = ECC
  P-256, AES-128-CFB (when the TPM lacks P-384). Never created when
  `TPM_PT_PERMANENT.ownerAuthSet` is set (no owner authorization is ever tried).
- **Sealed object**: keyedhash, nameAlg SHA-256, attributes fixedTPM |
  fixedParent | adminWithPolicy | noDA (userWithAuth clear), authPolicy =
  PolicyPCR over the SHA-256 bank, data = 32-byte random secret.
- **Policy** = `PolicyPCR(mask, SHA-256(concat of PCR values in ascending order))`,
  computed in software from the values the enrolling boot observed before its
  cap. Default mask = PCR 4, 7, 12 (0x1090).
- **Sealed blob** = u8 version (1) ‖ u8 SRK template id ‖ TPM2B_PUBLIC ‖ TPM2B_PRIVATE.
- **Unseal**: Load under the SRK, unsalted unbound policy session, PolicyPCR,
  PolicyGetDigest. If the digest differs from the stored policy, Unseal is
  **not sent**. Everything transient is flushed on every path. No NV access,
  no persistent handles, no dictionary-attack-protected authorization.
- **PCR 12** (Brook-defined): extended once per boot with the update authority
  event `"BRKPCR12 authority v1" 0x00 ‖ role ‖ 0x00 ‖ 32-byte update-signer
  public key` (zero key when the image has none), then capped after the unlock
  attempts with `"brook: volume unlocked"`, so nothing later in that boot can
  satisfy the policy again.

After a successful passphrase or recovery-key unlock, the trusted loader may
refresh an existing TPM-only slot bound to the local TPM. It reads PCRs 4, 7
and 12 after verifying and measuring the active authority and before capping
PCR 12. It keeps all other slots, including passphrase, recovery and TPM+PIN,
byte-for-byte. The refresh writes and flushes the non-selected header copy
first, then writes and flushes the selected copy. The original copy remains
available until its replacement is durable. An incomplete refresh is a
separate result from the successful credential unlock. Reread both copies
before retrying a failed write or flush.

A checksum-invalid copy can indicate a torn write. In that case the other
checksum-valid copy can be used. A checksum-valid newest copy with unsupported
format, a failed slot unwrap, or a failed header MAC stops the attempt. An
older copy is ineligible in those cases, even if the supplied credential would
have unlocked it.

### Loader key handoff

The optional BootProtocol v5 extension appends a reference to one isolated,
reserved page. It carries a versioned record with the GPT disk GUID, unique
partition GUID, partition number, exact 512-byte LBA range, BRKVOL volume UUID
and VMK. The trusted loader may publish it only after verifying its selected
authority and capping PCR 12. Legacy boots without the extension keep the
encrypted volume locked.

The kernel validates ownership and the supervisor mapping before reading the
page. It wipes the full page on capture or discard. It permits one matching
consumer and checks live, agreeing GPT copies plus the selected BRKVOL header
MAC before exposing the decrypted device. The initial consumer attaches
read-only. For a managed USB boot, the encrypted volume must be a separate
non-ESP partition beyond the existing ESP and BROOK_SYSTEM entries. It must
match the key on the exact qualified boot parent after an explicit
`usb-uas=on`, a typed transport result of UAS and a clean /nix activation.
Repair, no-mount, failed and BOT boots discard the key. The encrypted view
holds no write lease and does not forward writes, device-control operations
or flushes to the parent.

For an attended trial with a matched loader, kernel and test partition, stage
`usb-uas=on` and `volume-encryption=on` in the Build popup's Features
section. The [operator feature command](design-feature-flags.md#operator-commands)
can stage the same overrides. The normal feature trial writes to the boot
partition and takes effect at reboot. It requires no change to
`/etc/usb-system`, the BROOK_SYSTEM extent, or the /nix configuration.
Once the checked /nix mount is ready, verify that /mnt/crypt contains the
test file and is read-only. A missing policy, BOT fallback, or pending
repair must keep /mnt/crypt unmounted.

Files lists the volume as "Encrypted" through a second attachment of the same
filesystem at /media/Encrypted (`/media/Encrypted-2` if a removable volume
already uses the name). GIO lists local mounts only under /media,
/run/media/$USER and $HOME. It names each mount after its directory and does
not read x-gvfs-show or x-gvfs-name, so mount options cannot expose
/mnt/crypt. The view keeps the volume's read-only state and adds nosuid and
nodev. The desktop user cannot unmount it: Files' Unmount button gets EPERM
from the kernel, and util-linux then refuses with "must be superuser to
unmount". If a
writable mount finds the volume root still root:root 0755, as the formatter
and mkfs leave it, the kernel gives the root to uid 1000 (gid 100). Any other
owner or mode is left alone. See `src/kernel/src/cryptvol_desktop.h`.

## 6. Recovery key

`0x01 ‖ secret (32) ‖ first 2 bytes of SHA-512("BRKVOL1 recovery-check" ‖ 0x01 ‖ secret)`
= 35 bytes = 56 Crockford base32 characters (the key material). Input ignores
case, hyphens, spaces and line breaks; O reads as 0, I and L as 1.

Three presentations of the same material; the header does not record which,
and any key can be shown in any of them (`brkvolctl recovery-v3` and
`brkvolctl recovery-v2` convert, reading the key from stdin or
`BROOKVOL_RECOVERY`, never argv):

- **v1** (keys made before 13 Dec 2026): the 56 characters as 14 groups of 4.
  Always starts with `0` (the top bits of 0x01).
- **v2** (written 12–13 Dec 2026; still accepted): 71 characters, 14 groups of
  5 plus one trailing check character. Character 0 of group g (g = 0..13) and
  the trailing check (g = 14) are check characters: Damm over GF(32)
  (x^5 + x^2 + 1; interim i ← x·(i XOR d)) of the symbols g, then the 4 data
  characters of group g−1. Group 0 uses the tag symbol 2 in place of data, so
  its lead is always `4`. A typo is caught only at the next group's first
  character.
- **v3** (written by `brkvol format` and `brkvolctl` from 13 Dec 2026): 70
  characters, 14 groups of 5, no trailing check. Group g (g = 0..13) is valid
  when the Damm run (same step) over the symbol g followed by the group's 5
  characters ends at 0; each group carries one check character chosen to make
  that so. Groups 1..13 are a leading check plus material characters
  4g..4g+3. The material's first character is always `0`, so v3 does not
  write it: group 0 is the format character `3`, its check, then material
  characters 1..3.

The first character tells the formats apart (`0` v1, `4` v2, `3` v3) and the
length confirms it (56, 71, 70). A v2 or v3 decoder verifies every check (any
mismatch is a checksum error), drops the check characters (v3: and the format
character, restoring the leading `0`), and decodes the 56 material characters
as v1, including the whole-key check.

Each Damm run catches every single substitution and every adjacent
transposition in its sequence. In v3 the sequence is the group's own position
and characters, so the loader refuses a typo when the group's last character
is typed (the group flashes red), never later; a transposition across a group
boundary changes the earlier group's last character and is refused there. A
dropped, repeated or moved group lands at another position, which differs
only in the position symbol, so it is always refused at the end of the group
where it lands. (v2: refused at the next group's first character; a dropped
group fails the next check with probability 31/32 and always the one after.)
An edit inside a complete group that breaks it is refused. Keys are displayed
on three lines of about equal group counts (5 + 5 + 4 groups; v2's trailing
check ends the last).

## 7. Rekey (VMK rotation)

Begin: epoch + 1, flag bit 0 set, pointer 0, previous VMK wrapped with
`AES-256-GCM(HKDF(new VMK, UUID, "BRKVOL1 prev-vmk" ‖ u32 new epoch, 32),
nonce, old VMK, AAD = header AAD)`, every slot cleared (the writer rebuilds the
survivors against the new VMK before committing). Units below the pointer use
the new epoch key, units at or above it the previous one. Finish: flag cleared,
pointer 0, previous-VMK fields zeroed. Removing a slot alone does not
revoke a copied header; only a rekey does.

## 8. Versioning

- Unknown suite: refuse. Unknown major: refuse. Higher minor: readable, since
  added fields live in reserved space. (The v1.0 writer does not yet refuse
  to write a higher minor; listed in REVIEW-BRIEF.md.)
- Unknown flag bits: read-only (`BRKVOL_E_READONLY` on any write).
