# The RTX NVK ICD with Brook compression: opt-in only since T31 (Steam's default
# is the stock desktop NVK ICD again; see rtx-t30-profile.nix for how to opt in).
# nix-build nix/rtx-nvk-compress-icd.nix --no-out-link
#
# tools/mesa-nvk-pages-pkg with `compression = true` (brook-compression.patch).
# NVK then compresses dedicated colour/depth images when the kernel answers the
# private GETPARAM 0x42524f4f4b000002 with 1 (nv-drm-compression admitted);
# NVK_BROOK_NO_COMPRESSION=1 turns it off per process. The nouveau uAPI stays
# 1.4.0 (1.4.1+ would also enable NVK's transfer queue, which Brook lacks).
#
# The full package's only reference beyond its runtime libraries is the drirc
# directory of its own Mesa build (which drags in LLVM, ~1.4 GB). Point that
# string at the byte-identical drirc of the desktop profile's Mesa instead,
# which the RTX profile already carries, so the profile adds one ~20 MB path.
{ pkgs ? import ./nixpkgs.nix {}
, profileMesa ? "/nix/store/9kypdl7xqn01sis0ly591wmnsa7hm509-mesa-26.0.6" }:
let
  full = import ../tools/mesa-nvk-pages-pkg { inherit pkgs; compression = true; };
  desktopMesa = builtins.storePath profileMesa;
in pkgs.runCommand "brook-nvk-compress-icd-26.0.6" {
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
assert b'NVK_BROOK_NO_COMPRESSION' in data and b'-mesa-26.0.6/share/drirc.d' in data
open(dst, 'wb').write(data)
PY
  chmod 555 "$out/lib/libvulkan_nouveau.so"
  substitute ${full}/share/vulkan/icd.d/nouveau_icd.x86_64.json \
    "$out/share/vulkan/icd.d/nouveau_icd.x86_64.json" \
    --replace-fail "${full}/lib/libvulkan_nouveau.so" "$out/lib/libvulkan_nouveau.so"
''
