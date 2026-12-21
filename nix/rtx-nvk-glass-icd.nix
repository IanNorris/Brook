# The Glass compositor's large-page NVK ICD for the RTX (T36, 18 Dec page audit).
# nix-build nix/rtx-nvk-glass-icd.nix --no-out-link
#
# tools/mesa-nvk-pages-pkg with `largeVa = true; largeVaOnly = true;`: stock Mesa
# 26.0.6 NVK plus prefer-large-va.patch only, none of the game-side patches. The
# patch is inert unless NVK_BROOK_LARGE_VA=1, which the desktop supervisor sets
# for Glass only from /tmp/brook-nv-glass-large-va or /etc/nv-glass-large-va.
#
# As in rtx-nvk-compress-icd.nix, the library's only reference beyond its runtime
# libraries is its own Mesa build's drirc directory (which drags in LLVM). Point
# it at the byte-identical drirc of the desktop profile's Mesa, which the RTX
# already carries, so the library resolves against store paths already on the
# RTX and can be staged on its own (T36 stages it under /data/home/glass-lv and
# selects it at runtime with /tmp/brook-nv-glass-icd).
{ pkgs ? import ./nixpkgs.nix {}
, profileMesa ? "/nix/store/9kypdl7xqn01sis0ly591wmnsa7hm509-mesa-26.0.6" }:
let
  full = import ../tools/mesa-nvk-pages-pkg { inherit pkgs; largeVa = true; largeVaOnly = true; };
  desktopMesa = builtins.storePath profileMesa;
in pkgs.runCommand "brook-nvk-glass-icd-26.0.6" {
  nativeBuildInputs = [ pkgs.python3 ];
} ''
  mkdir -p "$out/lib" "$out/share/vulkan/icd.d"
  python3 - ${full}/lib/libvulkan_nouveau.so "$out/lib/libvulkan_nouveau.so" ${desktopMesa} <<'PY'
import re, sys
src, dst, desktop = sys.argv[1:4]
data = open(src, 'rb').read()
old = set(re.findall(rb'/nix/store/[0-9a-z]{32}-mesa-26\.0\.6(?=/share/drirc\.d)', data))
assert len(old) == 1, old
old = old.pop(); new = desktop.encode()
assert len(old) == len(new) and old != new
assert open(desktop + '/share/drirc.d/00-mesa-defaults.conf', 'rb').read() == \
       open(old.decode() + '/share/drirc.d/00-mesa-defaults.conf', 'rb').read()
data = data.replace(old, new)
assert b'NVK_BROOK_LARGE_VA' in data and b'-mesa-26.0.6/share/drirc.d' in data
assert b'NVK_BROOK_NO_COMPRESSION' not in data and b'NVK_BROOK_ZCULL' not in data
open(dst, 'wb').write(data)
PY
  chmod 555 "$out/lib/libvulkan_nouveau.so"
  substitute ${full}/share/vulkan/icd.d/nouveau_icd.x86_64.json \
    "$out/share/vulkan/icd.d/nouveau_icd.x86_64.json" \
    --replace-fail "${full}/lib/libvulkan_nouveau.so" "$out/lib/libvulkan_nouveau.so"
''
