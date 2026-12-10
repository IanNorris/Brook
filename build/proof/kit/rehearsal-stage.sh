#!/usr/bin/env bash
# KVM rehearsal only: stage one finalized kit arm into slot B of a disk image's ESP with mtools,
# as the rescue session does on the mounted ESP: back up, write, edit BROOK.CFG, read back, verify.
# Usage: rehearsal-stage.sh DISK ARM KIT PUBLIC_KEY OPERATOR_POLICY TRIAL_ID BACKUP_DIR
set -euo pipefail
disk=$1 arm=$2 kit=$3 pub=$4 policy=$5 trial_id=$6 backup=$7
here=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
offset=$(( $(sfdisk -J "$disk" | python3 -c 'import json,sys; print(json.load(sys.stdin)["partitiontable"]["partitions"][0]["start"])') * 512 ))
img="$disk@@$offset"
mkdir -m 700 "$backup"
for f in BROOK.CFG BROOK/INSTALL.INV BROOK/STATE/TRIAL.BIN BROOK/SLOTS/B/KERNEL.ELF BROOK/SLOTS/B/INITRD.IMG BROOK/SLOTS/B/PAIR.SIG; do
    mkdir -p "$backup/$(dirname "$f")"; mcopy -n -i "$img" "::/$f" "$backup/$f"
done
(cd "$backup" && find . -type f -print0 | sort -z | xargs -0 sha256sum > ../$(basename "$backup").sha256)
for f in KERNEL.ELF INITRD.IMG PAIR.SIG; do mcopy -o -i "$img" "$kit/$arm/SLOTS-B/$f" "::/BROOK/SLOTS/B/$f"; done
key=$(tr -d '\n' < "$policy")
python3 - "$backup/BROOK.CFG" "$backup/BROOK.CFG.new" "$trial_id" "$key" <<'PY'
import re, sys
text = open(sys.argv[1]).read()
anchor = "\n[slots]\nconfirmed=A\n"
assert text.count(anchor) == 1, "unexpected BROOK.CFG"
assert not re.search(r"(?m)^previous=", text), "slots hold a previous slot"
# A later visit replaces the earlier one-shot trial lines; a trial-id is never reused.
old_ids = re.findall(r"(?m)^trial-id=([0-9]+)\n", text)
assert sys.argv[3] not in old_ids and re.findall(r"(?m)^trial=(.*)$", text) in ([], ["B"])
text = re.sub(r"(?m)^(trial|trial-id)=.*\n", "", text)
assert re.fullmatch(r"[1-9][0-9]*", sys.argv[3]) and re.fullmatch(r"[0-9a-f]{64}", sys.argv[4])
if "[operators]" in text:  # a later visit: the stanza is already present and must be ours
    assert text.count("[operators]") == 1 and f"\nkey={sys.argv[4]}\n" in text, "different operator policy"
    operators = ""
else:
    operators = f"[operators]\nkey={sys.argv[4]}\n"
text = text.replace(anchor, f"{anchor}trial=B\ntrial-id={sys.argv[3]}\n{operators}")
open(sys.argv[2], "w").write(text)
PY
mcopy -o -i "$img" "$backup/BROOK.CFG.new" ::/BROOK.CFG
read=$(mktemp -d); trap 'rm -rf "$read"' EXIT
mcopy -n -i "$img" ::/BROOK.CFG "$read/BROOK.CFG"; cmp "$read/BROOK.CFG" "$backup/BROOK.CFG.new"
mcopy -n -i "$img" ::/BROOK/INSTALL.INV "$read/INSTALL.INV"
for f in KERNEL.ELF INITRD.IMG PAIR.SIG; do mcopy -n -i "$img" "::/BROOK/SLOTS/B/$f" "$read/$f"; done
python3 -B "$here/dell-diag-kit.py" verify-slot "$kit" "$arm" "$read" "$read/INSTALL.INV" --public-key "$pub"
diff "$backup/BROOK.CFG" "$read/BROOK.CFG" || true
