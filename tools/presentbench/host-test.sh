#!/usr/bin/env bash
# Headless host functional test: own Xvfb and weston (headless backend), never the user's session.
#   tools/presentbench/host-test.sh [ICD json]     (default: lavapipe from the pinned Mesa)
# Checks every path runs, the tear detector sees a forced PutImage tear and none on the atomic path,
# --decode reads a compositor screenshot, and the watchdog reports a stalled compositor.
set -u
root=$(cd "$(dirname "$0")/../.." && pwd)
work=$(mktemp -d "${TMPDIR:-/tmp}/presentbench-host.XXXXXX")
# Wayland socket paths must stay under 108 bytes: a short runtime dir of its own.
rt=$(mktemp -d "${PB_RUNTIME_PARENT:-/tmp}/pbrt.XXXXXX")
chmod 700 "$work" "$rt"
cleanup() { [ -n "${wpid:-}" ] && kill "$wpid" 2>/dev/null; [ -n "${xpid:-}" ] && kill "$xpid" 2>/dev/null; wait 2>/dev/null; rm -rf "$work" "$rt"; }
trap cleanup EXIT
bench=$(nix-build "$root/tools/presentbench" --no-out-link) || exit 2
tools=$(nix-build --no-out-link -E "let p = import $root/nix/nixpkgs.nix {}; in p.symlinkJoin { name = \"pb-host-test\"; paths = [ p.xvfb p.weston p.mesa ]; }") || exit 2
B=$bench/bin/brook-presentbench
export VK_DRIVER_FILES=${1:-$tools/share/vulkan/icd.d/lvp_icd.x86_64.json}
export XDG_RUNTIME_DIR=$rt
unset WAYLAND_DISPLAY DISPLAY MESA_VK_WSI_DEBUG
size=1920x1080 secs=3 fail=0
"$tools/bin/Xvfb" :93 -screen 0 2560x1440x24 -nolisten tcp -noreset > "$work/xvfb.log" 2>&1 & xpid=$!
"$tools/bin/weston" --backend=headless --renderer=gl --debug --socket=pb-host --width=2560 --height=1440 \
    --idle-time=0 > "$work/weston.log" 2>&1 & wpid=$!
sleep 3
field() { sed -n "s/.*\"$1\":\([0-9.]*\).*/\1/p" <<<"$2" | head -1; }
check() { # name expectation(shell test on $rc $pps $torn) args...
    local name=$1 expect=$2; shift 2
    local out rc pps torn
    out=$("$B" "$@" -s $size --duration $secs -q 2>"$work/$name.err"); rc=$?
    pps=$(field presents_per_s "$out"); torn=$(sed -n 's/.*"tear":{"samples":[0-9]*,"torn":\([0-9]*\).*/\1/p' <<<"$out")
    if eval "$expect"; then echo "PASS $name rc=$rc pps=$pps torn=$torn"; else echo "FAIL $name rc=$rc pps=$pps torn=$torn ($expect)"; tail -3 "$work/$name.err"; fail=1; fi
}
DISPLAY=:93 check x11-putimage '[ $rc -le 1 ] && [ ${pps%.*} -gt 0 ]' --path x11-putimage
DISPLAY=:93 check x11-forced-tear '[ $rc = 1 ] && [ $torn -gt 0 ]' --path x11-putimage --chunk-rows 270 --chunk-delay-us 4000 --fps 15 --tear-hz 25
DISPLAY=:93 check x11-atomic-no-tear '[ $rc = 0 ] && [ $torn = 0 ]' --path x11-putimage-atomic --chunk-rows 270 --chunk-delay-us 4000 --fps 15 --tear-hz 25
DISPLAY=:93 check x11-partial-rows '[ $rc -le 1 ] && [ ${pps%.*} -gt 0 ]' --path x11-putimage --damage 200,200,640,360 --putimage-rows
DISPLAY=:93 MESA_VK_WSI_DEBUG=sw check x11-vk-sw '[ $rc -le 1 ] && [ ${pps%.*} -gt 0 ]' --path x11-vk
WAYLAND_DISPLAY=pb-host check wl-shm '[ $rc = 0 ] && [ ${pps%.*} -gt 0 ]' --path wl-shm
WAYLAND_DISPLAY=pb-host check wl-shm-import '[ $rc = 0 ] && [ ${pps%.*} -gt 0 ]' --path wl-shm --shm-import --render-mem same
WAYLAND_DISPLAY=pb-host check wl-shm-cpu '[ $rc = 0 ] && [ ${pps%.*} -gt 0 ]' --path wl-shm --render cpu --buffers 2
WAYLAND_DISPLAY=pb-host check wl-dmabuf-linear '[ $rc = 0 ] && [ ${pps%.*} -gt 0 ]' --path wl-dmabuf --modifier linear
WAYLAND_DISPLAY=pb-host check wl-dmabuf-auto '[ $rc = 0 ] && [ ${pps%.*} -gt 0 ]' --path wl-dmabuf --modifier auto
WAYLAND_DISPLAY=pb-host check wl-vk '[ $rc = 0 ] && [ ${pps%.*} -gt 0 ]' --path wl-vk --mode mailbox
# Decode a compositor capture of a running client.
( cd "$work" && WAYLAND_DISPLAY=pb-host "$B" --path wl-shm -s $size --duration 6 -q >/dev/null 2>&1 & sleep 3
  cd "$work" && WAYLAND_DISPLAY=pb-host "$tools/bin/weston-screenshooter" >/dev/null 2>&1; sleep 4 )
d=$("$B" --decode -s $size "$work"/wayland-screenshot-*.png 2>&1)
case $d in *"consistent=1 torn=0"*) echo "PASS decode-capture" ;; *) echo "FAIL decode-capture: $d"; fail=1 ;; esac
# Watchdog: stop the compositor mid-run, expect STALL and exit 3.
( sleep 2; kill -STOP $wpid; sleep 4; kill -CONT $wpid ) &
out=$(WAYLAND_DISPLAY=pb-host "$B" --path wl-shm -s $size --duration 6 --stall-s 2 -q 2>/dev/null); rc=$?
wait $!
case "$rc:$out" in 3:*"STALL path=wl-shm"*) echo "PASS stall-watchdog" ;; *) echo "FAIL stall-watchdog rc=$rc"; fail=1 ;; esac
[ $fail = 0 ] && echo HOST_TEST_PASS || echo HOST_TEST_FAIL
exit $fail
