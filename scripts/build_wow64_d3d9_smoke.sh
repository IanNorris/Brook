#!/usr/bin/env bash
# Build the CRT-free Win32 D3D9 probe with the pinned Wine SDK headers.
set -euo pipefail
if [[ $# != 2 ]]; then
    echo "Usage: $0 WINE_PACKAGE OUTPUT_DIRECTORY" >&2
    exit 2
fi
wine=$1
out=$2
root=$(cd -- "$(dirname -- "$0")" && pwd)
mkdir -p -- "$out"

cat > "$out/kernel32.def" <<'DEF'
LIBRARY kernel32.dll
EXPORTS
    GetModuleHandleA@4
    ExitProcess@4
    GetStdHandle@4
    WriteFile@20
DEF
cat > "$out/user32.def" <<'DEF'
LIBRARY user32.dll
EXPORTS
    RegisterClassA@4
    CreateWindowExA@48
    DestroyWindow@4
    DefWindowProcA@16
DEF
cat > "$out/d3d9.def" <<'DEF'
LIBRARY d3d9.dll
EXPORTS
    Direct3DCreate9@4
DEF
for lib in kernel32 user32 d3d9; do
    "${LLVM_DLLTOOL:-llvm-dlltool}" -m i386 -k -d "$out/$lib.def" -l "$out/$lib.lib"
done
clang --target=i686-pc-windows-msvc -ffreestanding -fno-stack-protector -O2 \
    -Wall -Wextra -Werror -isystem "$wine/include/wine/windows" \
    -isystem "$wine/include/wine/msvcrt" \
    -c "$root/workloads/wow64_d3d9_smoke.c" -o "$out/d3d9-smoke.obj"
lld-link /machine:x86 /nodefaultlib /subsystem:console /entry:mainCRTStartup \
    /out:"$out/d3d9-smoke.exe" "$out/d3d9-smoke.obj" \
    "$out/d3d9.lib" "$out/user32.lib" "$out/kernel32.lib"
