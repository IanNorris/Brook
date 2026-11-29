#!/usr/bin/env bash
# Run brook-presentbench over a matrix of cases and write results.jsonl plus a table.
#   presentbench-matrix --quick                    BG3-relevant preset, about 60 s
#   presentbench-matrix --paths "wl-shm wl-dmabuf" --placements "gart vram" --buffers "2 3" --seconds 10
#   presentbench-matrix --case 'tear|--path x11-putimage --chunk-rows 540 --chunk-delay-us 3000 --fps 10'
# Everything after -- is passed to every case. Exit 0 when every case ran (torn frames are reported,
# not fatal), 3 if any case stalled, 2 if any case failed to set up.
set -u
here=$(cd "$(dirname "$0")" && pwd)
BIN=${PRESENTBENCH_BIN:-}
if [ -z "$BIN" ]; then
    for c in "$here/brook-presentbench" "$here/bin/brook-presentbench" brook-presentbench; do
        if [ -x "$c" ] || command -v "$c" >/dev/null 2>&1; then BIN=$c; break; fi
    done
fi
seconds=10 size=3840x2160 out="" quick=0
paths="x11-putimage x11-putimage-atomic x11-vk wl-shm wl-dmabuf wl-vk"
placements="gart vram" buffers="3"
cases=() extra=()
while [ $# -gt 0 ]; do
    case "$1" in
    --quick) quick=1 ;;
    --seconds) seconds=$2; shift ;;
    --size|-s) size=$2; shift ;;
    --paths) paths=$2; shift ;;
    --placements) placements=$2; shift ;;
    --buffers) buffers=$2; shift ;;
    --out) out=$2; shift ;;
    --bin) BIN=$2; shift ;;
    --case) cases+=("$2"); shift ;;
    --) shift; extra=("$@"); break ;;
    -h|--help) sed -n '2,8p' "$0"; exit 0 ;;
    *) echo "presentbench-matrix: unknown option $1" >&2; exit 2 ;;
    esac
    shift
done
[ -n "$BIN" ] || { echo "presentbench-matrix: brook-presentbench not found (set PRESENTBENCH_BIN)" >&2; exit 2; }
[ -n "$out" ] || out=presentbench-$(date +%Y%m%d-%H%M%S 2>/dev/null || echo run)
mkdir -p "$out" || exit 2

if [ $quick = 1 ] && [ ${#cases[@]} = 0 ]; then
    s=7
    cases=(
        "x11-putimage|--path x11-putimage"
        "x11-putimage-atomic|--path x11-putimage-atomic"
        "x11-vk|--path x11-vk"
        "wl-shm|--path wl-shm --buffers 3"
        "wl-dmabuf-linear-gart|--path wl-dmabuf --modifier linear --placement gart --buffers 3"
        "wl-dmabuf-linear-vram|--path wl-dmabuf --modifier linear --placement vram --buffers 3"
        "wl-vk|--path wl-vk --buffers 3 --wsi-debug none"
    )
    seconds=$s
elif [ ${#cases[@]} = 0 ]; then
    first_place=${placements%% *} first_buf=${buffers%% *}
    for p in $paths; do
        case $p in
        x11-putimage|x11-putimage-atomic) pl=$placements bl=$first_buf ;; # buffers unused; placement = staging
        x11-vk|wl-vk) pl=$first_place bl=$buffers ;;                       # WSI owns placement
        *) pl=$placements bl=$buffers ;;
        esac
        for place in $pl; do
            for b in $bl; do
                case $p in
                x11-vk|wl-vk) cases+=("$p-b$b|--path $p --buffers $b") ;;
                x11-putimage*) cases+=("$p-$place|--path $p --placement $place") ;;
                *) cases+=("$p-$place-b$b|--path $p --placement $place --buffers $b") ;;
                esac
            done
        done
    done
fi

# Brook images may lack grep: first line of $2 starting with $1.
first_with() { local l; while IFS= read -r l; do case $l in "$1"*) printf '%s\n' "$l"; return 0 ;; esac; done < "$2"; return 1; }

results=$out/results.jsonl
: > "$results"
worst=0
echo "presentbench-matrix: ${#cases[@]} cases, ${seconds}s each, size $size, out $out" >&2
for c in "${cases[@]}"; do
    label=${c%%|*} args=${c#*|}
    # shellcheck disable=SC2086
    "$BIN" $args -s "$size" --duration "$seconds" --label "$label" -q --out-dir "$out" "${extra[@]}" \
        > "$out/$label.out" 2> "$out/$label.err" &
    pid=$!
    ( sleep $((${seconds%.*} + 60)); kill -9 $pid 2>/dev/null ) &
    guard=$!
    wait $pid
    rc=$?
    kill $guard 2>/dev/null
    wait $guard 2>/dev/null
    line=$(first_with '{"schema":"brook-presentbench' "$out/$label.out")
    if [ -n "$line" ]; then
        printf '%s\n' "${line%\}},\"rc\":$rc}" >> "$results"
    else
        printf '{"schema":"brook-presentbench/1","label":"%s","rc":%d,"error":"no result"}\n' "$label" "$rc" >> "$results"
    fi
    case $rc in 0|1) ;; 3) worst=3 ;; *) [ $worst = 3 ] || worst=2 ;; esac
    first_with STALL "$out/$label.out" >&2
    echo "  $label rc=$rc" >&2
done

table=$out/table.txt
PY=$(command -v python3 2>/dev/null || { [ -x /nix/profile/bin/python3 ] && echo /nix/profile/bin/python3; })
if [ -n "$PY" ]; then
    "$PY" - "$results" > "$table" <<'EOF'
import json, sys
rows = [json.loads(l) for l in open(sys.argv[1]) if l.strip()]
hdr = ['case', 'rc', 'pres/s', 'p50', 'p95', 'p99', 'max', 'alt%', 'cpu/f', 'present', 'bufwait', 'cbwait', 'gpuwait',
       'cpucopy', 'chunks', 'torn', 'domain']
out = [hdr]
def m(r, k, f='mean'):
    v = r.get(k)
    return '%.2f' % v[f] if isinstance(v, dict) and f in v else '-'
for r in rows:
    if 'error' in r:
        out.append([r['label'], str(r['rc']), 'FAILED'] + [''] * (len(hdr) - 3)); continue
    iv = r.get('interval_ms', {})
    t = r.get('tear', {})
    torn = '%d/%d' % (t.get('torn', 0), t.get('samples', 0)) if t.get('samples') else '-'
    if r.get('stall'): torn = 'STALL'
    out.append([r['label'], str(r.get('rc', '')), '%.1f' % r.get('presents_per_s', 0),
                *['%.1f' % iv[k] if k in iv else '-' for k in ('p50', 'p95', 'p99', 'max', 'alt_pct')],
                '%.2f' % r['cpu_ms_per_frame']['process'], m(r, 'present_ms'), m(r, 'wait_buffer_ms'),
                m(r, 'wait_callback_ms'), m(r, 'gpu_wait_ms'), m(r, 'cpu_copy_ms'), '%.1f' % r.get('chunks_per_frame', 0),
                torn, r.get('domain') or '-'])
w = [max(len(row[i]) for row in out) for i in range(len(hdr))]
for row in out: print('  '.join(c.ljust(w[i]) for i, c in enumerate(row)).rstrip())
EOF
else # no python (QEMU store): a bash table of the main fields
    num() { [[ $2 =~ \"$1\":([0-9.]+) ]] && printf '%s' "${BASH_REMATCH[1]}" || printf -- '-'; }
    {
        printf '%-28s %-3s %-8s %-7s %-7s %-7s %-7s %-8s %-8s %s\n' case rc pres/s p50 p99 max cpu/f present chunks torn
        while IFS= read -r l; do
            [[ $l =~ \"label\":\"([^\"]*)\" ]] && lab=${BASH_REMATCH[1]} || lab=?
            [[ $l =~ \"rc\":([0-9]+) ]] && rc=${BASH_REMATCH[1]} || rc=?
            [[ $l =~ \"interval_ms\":\{[^}]*\"p50\":([0-9.]+)[^}]*\"p99\":([0-9.]+),\"max\":([0-9.]+) ]] && iv="${BASH_REMATCH[1]} ${BASH_REMATCH[2]} ${BASH_REMATCH[3]}" || iv="- - -"
            [[ $l =~ \"process\":([0-9.]+) ]] && cpu=${BASH_REMATCH[1]} || cpu=-
            [[ $l =~ \"present_ms\":\{[^}]*\"mean\":([0-9.]+) ]] && pr=${BASH_REMATCH[1]} || pr=-
            [[ $l =~ \"tear\":\{\"samples\":([0-9]+),\"torn\":([0-9]+) ]] && tn="${BASH_REMATCH[2]}/${BASH_REMATCH[1]}" || tn=-
            [[ $l =~ \"stall\":1 ]] && tn=STALL
            [[ $l =~ \"error\" ]] && { printf '%-28s %-3s FAILED\n' "$lab" "$rc"; continue; }
            read -r p50 p99 mx <<<"$iv"
            printf '%-28s %-3s %-8s %-7s %-7s %-7s %-7s %-8s %-8s %s\n' "$lab" "$rc" "$(num presents_per_s "$l")" "$p50" "$p99" "$mx" \
                "$cpu" "$pr" "$(num chunks_per_frame "$l")" "$tn"
        done < "$results"
    } > "$table"
fi
cat "$table"
echo "presentbench-matrix: results $results table $table" >&2
exit $worst
