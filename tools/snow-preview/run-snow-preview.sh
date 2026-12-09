#!/usr/bin/env bash
# Offline Snow preview: builds tools/snow-preview against the read-only
# renderer sources in tools/vulkan-compositor-pkg and renders the screenshot
# set at 3840x2160 on Mesa lavapipe (headless, no display).
#
#   tools/snow-preview/run-snow-preview.sh [--out DIR] [tool options]
#
# Tool options (passed through):
#   --params FILE        a brook-snow-tune parameter file (key=value lines)
#   --set key=value      one tuning multiplier (repeatable; same keys and
#                        clamps as brook-snow-tune: speed wind sway density
#                        size near front settle_rate max_height melt sparkle
#                        grip burst gravity brush)
#   --seed N             flake-field and shower seed (default 0x325ca3)
#   --only a,b           only scenarios whose names start with a or b
#                        (01- 02- 03- ... 11- x1- x2- x3-)
#   --no-timing          skip the llvmpipe per-pass timing renders
# Environment overrides: SNOW_PREVIEW_BUILD, CC, VULKAN_LIB, VULKAN_HEADERS,
# GLSLANG, LVP_ICD.
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd)
root=$(cd "$here/../.." && pwd)
pkg="$root/tools/vulkan-compositor-pkg"
build=${SNOW_PREVIEW_BUILD:-$root/build/snow-preview-tool}
out=/data/Programming/Brook/notes/night-9dec/snow-preview
args=()
while (($#)); do
    if [[ $1 == --out ]]; then out=$2; shift 2; else args+=("$1"); shift; fi
done

unset WAYLAND_DISPLAY DISPLAY XDG_SESSION_TYPE
first() { for p in "$@"; do [[ -e $p ]] && { echo "$p"; return; }; done; return 1; }
CC=${CC:-$(first /nix/store/qd70v8g0561vm8m33kmnp79z00cgyi5n-gcc-wrapper-15.2.0/bin/gcc "$(command -v gcc)")}
VULKAN_LIB=${VULKAN_LIB:-$(first /nix/store/zs7y2aadk71bawprdcn000az9y05s8nf-vulkan-loader-1.4.341.0/lib /nix/store/*-vulkan-loader-1.4.*[0-9]/lib)}
VULKAN_HEADERS=${VULKAN_HEADERS:-$(first /nix/store/qdyra8ii6kpvwx8cqvg7fradkydxjmyd-vulkan-headers-1.4.341.0/include /nix/store/*-vulkan-headers-1.4.*/include)}
GLSLANG=${GLSLANG:-$(first /nix/store/71dwbrlqk40vzmbd1nsgi0zaxym6s565-glslang-16.2.0-bin/bin/glslangValidator /nix/store/*-glslang-*-bin/bin/glslangValidator)}
LVP_ICD=${LVP_ICD:-$(first /nix/store/9kypdl7xqn01sis0ly591wmnsa7hm509-mesa-26.0.6/share/vulkan/icd.d/lvp_icd.x86_64.json /nix/store/*-mesa-*/share/vulkan/icd.d/lvp_icd.x86_64.json)}

mkdir -p "$build" "$out"
exec 9>/tmp/brook-build.lock
flock 9
cd "$build"
# Every shader exactly as tools/vulkan-compositor-pkg/default.nix builds it
# (the real snow_draw stages included), then default.nix's own header generator.
sl() { "$GLSLANG" -V --target-env vulkan1.1 "$@" >/dev/null; }
sl "$pkg/composite.comp" -o composite.spv
sl -DBROOK_EXTERNAL_SOURCE=1 "$pkg/composite.comp" -o composite_external.spv
sl -DBROOK_MULTI_SOURCE=1 "$pkg/composite.comp" -o composite_multi.spv
sl -DBROOK_MULTI_SOURCE=1 -DBROOK_EXTERNAL_OUTPUT=1 "$pkg/composite.comp" -o composite_output.spv
sl "$pkg/graphics_layers.frag" -o graphics_layers.spv
sl "$pkg/graphics_scene.frag" -o graphics_scene.spv
sl "$pkg/graphics_pass.vert" -o graphics_pass_vertex.spv
sl "$pkg/quad.vert" -o quad_vertex.spv
sl "$pkg/quad.frag" -o quad_fragment.spv
sl -DBROOK_QUAD_BLUR=1 "$pkg/quad.frag" -o quad_blur.spv
sl -DBROOK_BACKDROP_CAPTURE=1 "$pkg/quad_backdrop.frag" -o quad_backdrop_capture.spv
sl "$pkg/quad_backdrop.frag" -o quad_backdrop_filter.spv
for mode in AIR CAP BURST; do
    for stage in vert frag; do sl -DSNOW_$mode=1 "$pkg/snow_draw.$stage" -o "snow_$mode.$stage.spv"; done
done
sl "$here/preview_layer.vert" -o preview_layer.vert.spv
sl "$here/preview_layer.frag" -o preview_layer.frag.spv
python3 - "$pkg/default.nix" <<'PY'
import sys
from pathlib import Path
text = Path(sys.argv[1]).read_text().split("    python3 - <<'PY'\n", 1)[1].split("\n    PY\n", 1)[0]
exec('\n'.join(line[4:] for line in text.splitlines()))
PY
python3 - <<'PY'
from pathlib import Path
text = ''
for stage, suffix in (('vert', 'Vertex'), ('frag', 'Fragment')):
    data = Path(f'preview_layer.{stage}.spv').read_bytes()
    words = [int.from_bytes(data[i:i + 4], 'little') for i in range(0, len(data), 4)]
    text += 'static const uint32_t previewLayer' + suffix + '[] = {\n' + ',\n'.join('0x%08xu' % w for w in words) + '\n};\n'
Path('preview_layer_spv.h').write_text(text)
PY
# The shared headers default.nix copies in (not all of src/shared: it has its own freestanding libc headers).
python3 - "$pkg/default.nix" "$build/shared" <<'PY'
import re, shutil, sys
from pathlib import Path
config, target = Path(sys.argv[1]), Path(sys.argv[2])
target.mkdir(exist_ok=True)
for relative in re.findall(r'cp \$\{(\.\./\.\./src/shared/[^}]+)\}', config.read_text()):
    shutil.copyfile((config.parent / relative).resolve(), target / Path(relative).name)
PY
common=(-std=c11 -O2 -Wall -Wextra -Werror -isystem "$VULKAN_HEADERS" -I"$build" -I"$pkg" -I"$build/shared")
"$CC" "${common[@]}" -c "$pkg/graphics_image.c" -o graphics_image.o
"$CC" "${common[@]}" -Wno-unused-function "$here/snow_preview.c" graphics_image.o \
    -L"$VULKAN_LIB" -Wl,-rpath,"$VULKAN_LIB" -lvulkan -lm -o snow-preview
[[ -f wallpaper-3840x2160.rgb ]] || python3 "$here/images.py" wallpaper "$root/data/wallpaper/brook-dawn.png" wallpaper-3840x2160.rgb 3840 2160
flock -u 9

rm -f "$out"/*.ppm
VK_DRIVER_FILES="$LVP_ICD" VK_ICD_FILENAMES="$LVP_ICD" ./snow-preview --wallpaper wallpaper-3840x2160.rgb --out "$out" "${args[@]}"
python3 "$here/images.py" png "$out"
echo "SNOW_PREVIEW_OUTPUT $out"
