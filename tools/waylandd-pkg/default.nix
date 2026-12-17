{ stdenv ? (import ../../nix/nixpkgs.nix {}).stdenv
, wayland ? (import ../../nix/nixpkgs.nix {}).wayland
, wayland-scanner ? (import ../../nix/nixpkgs.nix {}).wayland-scanner
, wayland-protocols ? (import ../../nix/nixpkgs.nix {}).wayland-protocols
, patchelf ? (import ../../nix/nixpkgs.nix {}).patchelf
, xkbcomp ? (import ../../nix/nixpkgs.nix {}).xorg.xkbcomp
, libxkbfile ? (import ../../nix/nixpkgs.nix {}).xorg.libxkbfile
, libXcursor ? (import ../../nix/nixpkgs.nix {}).libxcursor
, libX11 ? (import ../../nix/nixpkgs.nix {}).xorg.libX11
, libxcb ? (import ../../nix/nixpkgs.nix {}).libxcb
, libxcb-cursor ? (import ../../nix/nixpkgs.nix {}).libxcb-cursor
, xorgserver ? (import ../../nix/nixpkgs.nix {}).xorg.xorgserver
, python3 ? (import ../../nix/nixpkgs.nix {}).python3
, enableVulkanCompositor ? false
, glslang ? (import ../../nix/nixpkgs.nix {}).glslang
, vulkanHeaders ? (import ../../nix/nixpkgs.nix {}).vulkan-headers
, vulkanLoader ? (import ../../nix/nixpkgs.nix {}).vulkan-loader
}:

# Package the Brook Wayland server.
# Builds waylandd.c against libwayland-server from the Nix closure,
# generates xdg-shell server bindings via wayland-scanner, then
# patchelf's the result so the dynamic linker on Brook resolves
# wayland + libc out of the Nix disk image.

let
  cursors = import ../brook-cursor-theme {};
  extraProtocols = "cursor-shape-v1-protocol.c tablet-v2-protocol.c brook-glass-material-v1-protocol.c xdg-output-unstable-v1-protocol.c single-pixel-buffer-v1-protocol.c";
  cursorFlags = "-I${libXcursor.dev}/include '-DBROOK_WAYLAND_CURSOR_DIR=\"${cursors}/share/icons/default/cursors\"'";
in stdenv.mkDerivation {
  pname = "waylandd-brook";
  version = "0.1-brook";

  src = ./.;

  postUnpack = ''
    cp ${../../src/shared/surface_geometry.h} "$sourceRoot/surface-geometry.h"
    cp ${../../src/shared/dmabuf_layout.h} "$sourceRoot/dmabuf-layout.h"
    cp ${../../src/shared/brook_caption_strip.h} "$sourceRoot/brook-caption-strip.h"
    cp ${../../src/shared/brook_glass_body.h} "$sourceRoot/brook_glass_body.h"
    cp ${../../src/shared/wm_input_abi.h} "$sourceRoot/wm-input-abi.h"
    cp ${../../src/shared/brook_outputs.h} "$sourceRoot/brook-outputs.h"
    cp ${../../src/shared/input_preferences.h} "$sourceRoot/input_preferences.h"
    cp ${../../src/shared/brook_desktop_scale.h} "$sourceRoot/brook_desktop_scale.h"
    cp ${../../src/shared/wm_window_state.h} "$sourceRoot/wm-window-state.h"
    cp ${../../src/kernel/src/gpu_scene_abi.h} "$sourceRoot/gpu-scene-abi.h"
    cp ${../../src/shared/gpu_buffer_abi.h} "$sourceRoot/gpu_buffer_abi.h"
    cp ${../../src/shared/gpu_window_source_abi.h} "$sourceRoot/gpu_window_source_abi.h"
    cp ${../../src/shared/gpu_window_channel.h} "$sourceRoot/gpu_window_channel.h"
    cp ${../../src/shared/nv_block_linear.h} "$sourceRoot/nv_block_linear.h"
    cp ${../../src/shared/gpu_output_abi.h} "$sourceRoot/gpu_output_abi.h"
    cp ${../../src/shared/nv_glass_vblank_phase.h} "$sourceRoot/nv_glass_vblank_phase.h"
    cp ${../../src/shared/intel_tiling.h} "$sourceRoot/intel-tiling.h"
    cp ${../../src/shared/brook_frame_stamps.h} "$sourceRoot/brook_frame_stamps.h"
    ${if enableVulkanCompositor then ''
      cp ${../vulkan-compositor-pkg/renderer.c} "$sourceRoot/renderer.c"
      cp ${../vulkan-compositor-pkg/renderer.h} "$sourceRoot/renderer.h"
      cp ${../vulkan-compositor-pkg/frame_cpu_clock.h} "$sourceRoot/frame_cpu_clock.h"
      cp ${../vulkan-compositor-pkg/surface.c} "$sourceRoot/surface.c"
      cp ${../vulkan-compositor-pkg/surface.h} "$sourceRoot/surface.h"
      cp ${../vulkan-compositor-pkg/scene.h} "$sourceRoot/scene.h"
      cp ${../vulkan-compositor-pkg/composite.comp} "$sourceRoot/composite.comp"
    '' else ""}
  '';

  nativeBuildInputs = [ patchelf wayland-scanner ] ++ (if enableVulkanCompositor then [ glslang python3 ] else []);
  buildInputs = [ wayland libxcb libxcb-cursor libXcursor ] ++ (if enableVulkanCompositor then [ vulkanHeaders vulkanLoader ] else []);
  nativeCheckInputs = [ xkbcomp xorgserver python3 ];
  checkInputs = [ libxkbfile libX11 ];
  doCheck = true;

  checkPhase = ''
    $CC -O2 -UNDEBUG -Wall -Wextra xwm-wire-test.c -o xwm-wire-test
    ./xwm-wire-test
    $CC -O2 -UNDEBUG -Wall -Wextra -I${libxcb.dev}/include xwm-helper-test.c \
        -L${libxcb}/lib -lxcb -lxcb-xfixes -lxcb-xtest -o xwm-helper-test
    BROOK_XWM_TRACE=1 BROOK_XWM_EXPECT_SYNTHETIC_REJECTION=1 python3 xwm-helper-check.py --xvfb ${xorgserver}/bin/Xvfb \
        --helper "$PWD/brook-xwm" --fixture "$PWD/xwm-helper-test"
    # Xvfb cannot generate Xwayland's direct serial event. The fixture-only
    # helper accepts SendEvent to exercise the remaining association lifecycle.
    $CC -O2 -UNDEBUG -Wall -Wextra -DBROOK_XWM_TEST_SYNTHETIC_SERIAL -DBROOK_XWM_TEST_CURSOR_SOURCE -I${libxcb.dev}/include \
        -I${libxcb-cursor.dev}/include xwm-helper.c \
        -L${libxcb}/lib -L${libxcb-cursor}/lib -lxcb -lxcb-composite -lxcb-cursor -lxcb-res -lxcb-xinput -lxcb-xfixes -lxcb-xtest -o xwm-helper-fixture
    BROOK_XWM_APP_ID=1 BROOK_NV_GLASS_OCCLUDED_THROTTLE=1 python3 xwm-helper-check.py --xvfb ${xorgserver}/bin/Xvfb \
        --helper "$PWD/xwm-helper-fixture" --fixture "$PWD/xwm-helper-test"
    BROOK_XWM_CURSOR_TEST=1 BROOK_XWM_PROTOCOL=2 BROOK_XWM_SCALE=2 BROOK_XWAYLAND_SCALED_APPS="other, brook-scaled-test" \
        python3 xwm-helper-check.py --xvfb ${xorgserver}/bin/Xvfb \
        --helper "$PWD/xwm-helper-fixture" --fixture "$PWD/xwm-helper-test"

    $CC -O2 -UNDEBUG -Wall -Wextra -I${libxcb.dev}/include xwm-selection-test.c -L${libxcb}/lib -lxcb -o xwm-selection-test
    python3 xwm-helper-check.py --xvfb ${xorgserver}/bin/Xvfb --helper "$PWD/brook-xwm" \
        --fixture "$PWD/xwm-selection-test" --selection
    $CC -O2 -UNDEBUG -Wall -Wextra -Werror xwayland-gpu-wait-test.c -o xwayland-gpu-wait-test
    ./xwayland-gpu-wait-test
    $CC -O2 -UNDEBUG -Wall -Wextra -Werror latency-stats-test.c -o latency-stats-test
    ./latency-stats-test
    $CC -O2 -UNDEBUG -Wall -Wextra -Werror frame-stamps-test.c -o frame-stamps-test
    ./frame-stamps-test
    $CC -O2 -UNDEBUG -Wall -Wextra -Werror xwayland-pace-test.c -o xwayland-pace-test
    ./xwayland-pace-test
    $CC -O2 -UNDEBUG -Wall -Wextra -I. surface-blit-test.c -o surface-blit-test
    ./surface-blit-test
    $CC -O2 -UNDEBUG -Wall -Wextra intel-pending-drain-test.c -o intel-pending-drain-test
    ./intel-pending-drain-test
    $CC -O2 -UNDEBUG -Wall -Wextra -I${wayland.dev}/include -I. ${cursorFlags} \
        display-scale-test.c xdg-shell-protocol.c xdg-decoration-protocol.c viewporter-protocol.c fractional-scale-protocol.c \
        linux-dmabuf-unstable-v1-protocol.c kde-server-decoration-protocol.c text-input-v3-protocol.c xwayland-shell-v1-protocol.c relative-pointer-v1-protocol.c pointer-constraints-v1-protocol.c idle-inhibit-unstable-v1-protocol.c ${extraProtocols} \
        -L${wayland}/lib -lwayland-server -lXcursor -o display-scale-test
    ./display-scale-test
    $CC -O2 -UNDEBUG -Wall -Wextra -I${wayland.dev}/include -I. ${cursorFlags} \
        pointer-constraints-test.c xdg-shell-protocol.c xdg-decoration-protocol.c viewporter-protocol.c fractional-scale-protocol.c \
        linux-dmabuf-unstable-v1-protocol.c kde-server-decoration-protocol.c text-input-v3-protocol.c xwayland-shell-v1-protocol.c relative-pointer-v1-protocol.c pointer-constraints-v1-protocol.c idle-inhibit-unstable-v1-protocol.c ${extraProtocols} \
        -L${wayland}/lib -lwayland-server -lXcursor -o pointer-constraints-test
    ./pointer-constraints-test
    $CC -O2 -UNDEBUG -Wall -Wextra -I${wayland.dev}/include -I. ${cursorFlags} \
        idle-inhibit-test.c xdg-shell-protocol.c xdg-decoration-protocol.c viewporter-protocol.c fractional-scale-protocol.c \
        linux-dmabuf-unstable-v1-protocol.c kde-server-decoration-protocol.c text-input-v3-protocol.c xwayland-shell-v1-protocol.c relative-pointer-v1-protocol.c pointer-constraints-v1-protocol.c idle-inhibit-unstable-v1-protocol.c ${extraProtocols} \
        -L${wayland}/lib -lwayland-server -lXcursor -o idle-inhibit-test
    ./idle-inhibit-test
    $CC -O2 -UNDEBUG -Wall -Wextra -I${wayland.dev}/include -I. ${cursorFlags} \
        glass-body-test.c xdg-shell-protocol.c xdg-decoration-protocol.c viewporter-protocol.c fractional-scale-protocol.c \
        linux-dmabuf-unstable-v1-protocol.c kde-server-decoration-protocol.c text-input-v3-protocol.c xwayland-shell-v1-protocol.c relative-pointer-v1-protocol.c pointer-constraints-v1-protocol.c idle-inhibit-unstable-v1-protocol.c ${extraProtocols} \
        -L${wayland}/lib -lwayland-server -lXcursor -o glass-body-test
    ./glass-body-test
    $CC -O2 -UNDEBUG -Wall -Wextra -I${libxkbfile.dev}/include -I${libX11.dev}/include \
        keyboard-keymap-test.c -L${libxkbfile}/lib -L${libX11}/lib \
        -lxkbfile -lX11 -o keyboard-keymap-test
    ./keyboard-keymap-test ${xkbcomp}/bin/xkbcomp
    $CC -O2 -UNDEBUG -Wall -Wextra -I${wayland.dev}/include -I. ${cursorFlags} \
        output-identity-test.c xdg-shell-protocol.c xdg-decoration-protocol.c viewporter-protocol.c fractional-scale-protocol.c \
        linux-dmabuf-unstable-v1-protocol.c kde-server-decoration-protocol.c text-input-v3-protocol.c xwayland-shell-v1-protocol.c relative-pointer-v1-protocol.c pointer-constraints-v1-protocol.c idle-inhibit-unstable-v1-protocol.c ${extraProtocols} \
        -L${wayland}/lib -lwayland-server -lXcursor -o output-identity-test
    ./output-identity-test
    $CC -O2 -UNDEBUG -Wall -Wextra surface-tree-test.c -o surface-tree-test
    ./surface-tree-test
    $CC -O2 -Wall -Wextra -I${wayland.dev}/include -I. ${cursorFlags} \
        text-input-test.c text-input-v3-protocol.c \
        -L${wayland}/lib -lwayland-server -o text-input-test
    ./text-input-test
    $CC -O2 -Wall -Wextra -I${wayland.dev}/include -I. ${cursorFlags} \
        surface-frame-test.c xdg-shell-protocol.c xdg-decoration-protocol.c viewporter-protocol.c fractional-scale-protocol.c \
        linux-dmabuf-unstable-v1-protocol.c kde-server-decoration-protocol.c text-input-v3-protocol.c xwayland-shell-v1-protocol.c relative-pointer-v1-protocol.c pointer-constraints-v1-protocol.c idle-inhibit-unstable-v1-protocol.c ${extraProtocols} \
        -L${wayland}/lib -lwayland-server -lXcursor -o surface-frame-test
    ./surface-frame-test
    $CC -O2 -UNDEBUG -Wall -Wextra -I${wayland.dev}/include -I. ${cursorFlags} \
        retained-surface-test.c xdg-shell-protocol.c xdg-decoration-protocol.c viewporter-protocol.c fractional-scale-protocol.c \
        linux-dmabuf-unstable-v1-protocol.c kde-server-decoration-protocol.c text-input-v3-protocol.c xwayland-shell-v1-protocol.c relative-pointer-v1-protocol.c pointer-constraints-v1-protocol.c idle-inhibit-unstable-v1-protocol.c ${extraProtocols} \
        -L${wayland}/lib -lwayland-server -lXcursor -o retained-surface-test
    ./retained-surface-test
    $CC -O2 -UNDEBUG -Wall -Wextra -I${wayland.dev}/include -I. ${cursorFlags} \
        dmabuf-import-test.c xdg-shell-protocol.c xdg-decoration-protocol.c viewporter-protocol.c fractional-scale-protocol.c \
        linux-dmabuf-unstable-v1-protocol.c kde-server-decoration-protocol.c text-input-v3-protocol.c xwayland-shell-v1-protocol.c relative-pointer-v1-protocol.c pointer-constraints-v1-protocol.c idle-inhibit-unstable-v1-protocol.c ${extraProtocols} \
        -L${wayland}/lib -lwayland-server -lXcursor -o dmabuf-import-test
    ./dmabuf-import-test
    $CC -O2 -UNDEBUG -Wall -Wextra -I${wayland.dev}/include -I. ${cursorFlags} \
        dmabuf-params-test.c xdg-shell-protocol.c xdg-decoration-protocol.c viewporter-protocol.c fractional-scale-protocol.c \
        linux-dmabuf-unstable-v1-protocol.c kde-server-decoration-protocol.c text-input-v3-protocol.c xwayland-shell-v1-protocol.c relative-pointer-v1-protocol.c pointer-constraints-v1-protocol.c idle-inhibit-unstable-v1-protocol.c ${extraProtocols} \
        -L${wayland}/lib -lwayland-server -lXcursor -o dmabuf-params-test
    ./dmabuf-params-test
    $CC -O2 -UNDEBUG -Wall -Wextra -I${wayland.dev}/include -I. ${cursorFlags} \
        dmabuf-failed-test.c xdg-shell-protocol.c xdg-decoration-protocol.c viewporter-protocol.c fractional-scale-protocol.c \
        linux-dmabuf-unstable-v1-protocol.c kde-server-decoration-protocol.c text-input-v3-protocol.c xwayland-shell-v1-protocol.c relative-pointer-v1-protocol.c pointer-constraints-v1-protocol.c idle-inhibit-unstable-v1-protocol.c ${extraProtocols} \
        -L${wayland}/lib -lwayland-server -lXcursor -o dmabuf-failed-test
    ./dmabuf-failed-test
    $CC -O2 -UNDEBUG -Wall -Wextra -I${wayland.dev}/include -I. ${cursorFlags} \
        nv-dmabuf-test.c xdg-shell-protocol.c xdg-decoration-protocol.c viewporter-protocol.c fractional-scale-protocol.c \
        linux-dmabuf-unstable-v1-protocol.c kde-server-decoration-protocol.c text-input-v3-protocol.c xwayland-shell-v1-protocol.c relative-pointer-v1-protocol.c pointer-constraints-v1-protocol.c idle-inhibit-unstable-v1-protocol.c ${extraProtocols} \
        -L${wayland}/lib -lwayland-server -lXcursor -o nv-dmabuf-test
    ./nv-dmabuf-test
    $CC -O2 -UNDEBUG -Wall -Wextra -I${wayland.dev}/include -I. ${cursorFlags} \
        protocol-versions-test.c xdg-shell-protocol.c xdg-decoration-protocol.c viewporter-protocol.c fractional-scale-protocol.c \
        linux-dmabuf-unstable-v1-protocol.c kde-server-decoration-protocol.c text-input-v3-protocol.c xwayland-shell-v1-protocol.c relative-pointer-v1-protocol.c pointer-constraints-v1-protocol.c idle-inhibit-unstable-v1-protocol.c ${extraProtocols} \
        -L${wayland}/lib -lwayland-server -lXcursor -lwayland-client -o protocol-versions-test
    ./protocol-versions-test
    $CC -O2 -UNDEBUG -Wall -Wextra -I${wayland.dev}/include -I. ${cursorFlags} \
        configure-surface-test.c xdg-shell-protocol.c xdg-decoration-protocol.c viewporter-protocol.c fractional-scale-protocol.c \
        linux-dmabuf-unstable-v1-protocol.c kde-server-decoration-protocol.c text-input-v3-protocol.c xwayland-shell-v1-protocol.c relative-pointer-v1-protocol.c pointer-constraints-v1-protocol.c idle-inhibit-unstable-v1-protocol.c ${extraProtocols} \
        -L${wayland}/lib -lwayland-server -lXcursor -lwayland-client -o configure-surface-test
    ./configure-surface-test
    $CC -O2 -UNDEBUG -Wall -Wextra -I${wayland.dev}/include -I. ${cursorFlags} \
        scene-surface-test.c xdg-shell-protocol.c xdg-decoration-protocol.c viewporter-protocol.c fractional-scale-protocol.c \
        linux-dmabuf-unstable-v1-protocol.c kde-server-decoration-protocol.c text-input-v3-protocol.c xwayland-shell-v1-protocol.c relative-pointer-v1-protocol.c pointer-constraints-v1-protocol.c idle-inhibit-unstable-v1-protocol.c ${extraProtocols} \
        -L${wayland}/lib -lwayland-server -lXcursor -o scene-surface-test
    ./scene-surface-test
    $CC -O2 -UNDEBUG -Wall -Wextra -I${wayland.dev}/include -I. ${cursorFlags} \
        viewport-test.c xdg-shell-protocol.c xdg-decoration-protocol.c viewporter-protocol.c fractional-scale-protocol.c \
        linux-dmabuf-unstable-v1-protocol.c kde-server-decoration-protocol.c text-input-v3-protocol.c xwayland-shell-v1-protocol.c relative-pointer-v1-protocol.c pointer-constraints-v1-protocol.c idle-inhibit-unstable-v1-protocol.c ${extraProtocols} \
        -L${wayland}/lib -lwayland-server -lXcursor -o viewport-test
    ./viewport-test
    $CC -O2 -UNDEBUG -Wall -Wextra -I${wayland.dev}/include -I. ${cursorFlags} \
        pointer-hit-test.c xdg-shell-protocol.c xdg-decoration-protocol.c viewporter-protocol.c fractional-scale-protocol.c \
        linux-dmabuf-unstable-v1-protocol.c kde-server-decoration-protocol.c text-input-v3-protocol.c xwayland-shell-v1-protocol.c relative-pointer-v1-protocol.c pointer-constraints-v1-protocol.c idle-inhibit-unstable-v1-protocol.c ${extraProtocols} \
        -L${wayland}/lib -lwayland-server -lXcursor -o pointer-hit-test
    ./pointer-hit-test
    $CC -O2 -UNDEBUG -Wall -Wextra -I${wayland.dev}/include -I. ${cursorFlags} \
        pointer-scroll-test.c xdg-shell-protocol.c xdg-decoration-protocol.c viewporter-protocol.c fractional-scale-protocol.c \
        linux-dmabuf-unstable-v1-protocol.c kde-server-decoration-protocol.c text-input-v3-protocol.c xwayland-shell-v1-protocol.c relative-pointer-v1-protocol.c pointer-constraints-v1-protocol.c idle-inhibit-unstable-v1-protocol.c ${extraProtocols} \
        -L${wayland}/lib -lwayland-server -lXcursor -o pointer-scroll-test
    ./pointer-scroll-test
    $CC -O2 -UNDEBUG -Wall -Wextra -I${wayland.dev}/include -I. ${cursorFlags} \
        capture-release-test.c xdg-shell-protocol.c xdg-decoration-protocol.c viewporter-protocol.c fractional-scale-protocol.c \
        linux-dmabuf-unstable-v1-protocol.c kde-server-decoration-protocol.c text-input-v3-protocol.c xwayland-shell-v1-protocol.c relative-pointer-v1-protocol.c pointer-constraints-v1-protocol.c idle-inhibit-unstable-v1-protocol.c ${extraProtocols} \
        -L${wayland}/lib -lwayland-server -lXcursor -o capture-release-test
    ./capture-release-test
    ${if enableVulkanCompositor then ''
      $CC -O2 -UNDEBUG -Wall -Wextra -DBROOK_DIRECT_TEST -I${wayland.dev}/include -I. ${cursorFlags} \
          capture-release-test.c xdg-shell-protocol.c xdg-decoration-protocol.c viewporter-protocol.c fractional-scale-protocol.c \
          linux-dmabuf-unstable-v1-protocol.c kde-server-decoration-protocol.c text-input-v3-protocol.c xwayland-shell-v1-protocol.c relative-pointer-v1-protocol.c pointer-constraints-v1-protocol.c idle-inhibit-unstable-v1-protocol.c ${extraProtocols} \
          -L${wayland}/lib -lwayland-server -lXcursor -o direct-release-test
      ./direct-release-test
    '' else ""}
    $CC -O2 -UNDEBUG -Wall -Wextra -I${wayland.dev}/include -I. ${cursorFlags} \
        xwayland-shell-test.c xdg-shell-protocol.c xdg-decoration-protocol.c viewporter-protocol.c fractional-scale-protocol.c \
        linux-dmabuf-unstable-v1-protocol.c kde-server-decoration-protocol.c text-input-v3-protocol.c xwayland-shell-v1-protocol.c relative-pointer-v1-protocol.c pointer-constraints-v1-protocol.c idle-inhibit-unstable-v1-protocol.c ${extraProtocols} \
        -L${wayland}/lib -lwayland-server -lXcursor -o xwayland-shell-test
    ./xwayland-shell-test
    $CC -O2 -UNDEBUG -Wall -Wextra -I${wayland.dev}/include -I. ${cursorFlags} \
        xwayland-bridge-test.c xdg-shell-protocol.c xdg-decoration-protocol.c viewporter-protocol.c fractional-scale-protocol.c \
        linux-dmabuf-unstable-v1-protocol.c kde-server-decoration-protocol.c text-input-v3-protocol.c xwayland-shell-v1-protocol.c relative-pointer-v1-protocol.c pointer-constraints-v1-protocol.c idle-inhibit-unstable-v1-protocol.c ${extraProtocols} \
        -L${wayland}/lib -lwayland-server -lXcursor -o xwayland-bridge-test
    ./xwayland-bridge-test
    $CC -O2 -UNDEBUG -Wall -Wextra -I${wayland.dev}/include -I. ${cursorFlags} \
        clipboard-test.c xdg-shell-protocol.c xdg-decoration-protocol.c viewporter-protocol.c fractional-scale-protocol.c \
        linux-dmabuf-unstable-v1-protocol.c kde-server-decoration-protocol.c text-input-v3-protocol.c xwayland-shell-v1-protocol.c relative-pointer-v1-protocol.c pointer-constraints-v1-protocol.c idle-inhibit-unstable-v1-protocol.c ${extraProtocols} \
        -L${wayland}/lib -lwayland-server -lwayland-client -lXcursor -o clipboard-test
    ./clipboard-test
  '';

  buildPhase = ''
    CURSOR_XML=${wayland-protocols}/share/wayland-protocols/staging/cursor-shape/cursor-shape-v1.xml
    TABLET_XML=${wayland-protocols}/share/wayland-protocols/stable/tablet/tablet-v2.xml
    wayland-scanner server-header "$CURSOR_XML" cursor-shape-v1-server-protocol.h
    wayland-scanner private-code "$CURSOR_XML" cursor-shape-v1-protocol.c
    wayland-scanner private-code "$TABLET_XML" tablet-v2-protocol.c
    wayland-scanner server-header protocols/brook-glass-material-v1.xml brook-glass-material-v1-server-protocol.h
    wayland-scanner client-header protocols/brook-glass-material-v1.xml brook-glass-material-v1-client-protocol.h
    wayland-scanner private-code protocols/brook-glass-material-v1.xml brook-glass-material-v1-protocol.c
    XDG_XML=${wayland-protocols}/share/wayland-protocols/stable/xdg-shell/xdg-shell.xml
    DECO_XML=${wayland-protocols}/share/wayland-protocols/unstable/xdg-decoration/xdg-decoration-unstable-v1.xml
    FS_XML=${wayland-protocols}/share/wayland-protocols/staging/fractional-scale/fractional-scale-v1.xml
    VP_XML=${wayland-protocols}/share/wayland-protocols/stable/viewporter/viewporter.xml
    # The stable linux-dmabuf-v1.xml carries the same zwp_* interface names as the unstable file, but
    # it is the one wayland-protocols keeps current (v6 arrives there; unstable stays at v5).
    DMABUF_XML=${wayland-protocols}/share/wayland-protocols/stable/linux-dmabuf/linux-dmabuf-v1.xml
    TEXT_XML=${wayland-protocols}/share/wayland-protocols/unstable/text-input/text-input-unstable-v3.xml
    RELATIVE_XML=${wayland-protocols}/share/wayland-protocols/unstable/relative-pointer/relative-pointer-unstable-v1.xml
    CONSTRAINTS_XML=${wayland-protocols}/share/wayland-protocols/unstable/pointer-constraints/pointer-constraints-unstable-v1.xml
    XDG_OUTPUT_XML=${wayland-protocols}/share/wayland-protocols/unstable/xdg-output/xdg-output-unstable-v1.xml
    SINGLE_PIXEL_XML=${wayland-protocols}/share/wayland-protocols/staging/single-pixel-buffer/single-pixel-buffer-v1.xml
    wayland-scanner server-header $XDG_OUTPUT_XML xdg-output-unstable-v1-server-protocol.h
    wayland-scanner private-code $XDG_OUTPUT_XML xdg-output-unstable-v1-protocol.c
    wayland-scanner server-header $SINGLE_PIXEL_XML single-pixel-buffer-v1-server-protocol.h
    # Client headers are for the host tests only (protocol-versions-test.c talks to waylandd as a client).
    wayland-scanner client-header $XDG_OUTPUT_XML xdg-output-unstable-v1-client-protocol.h
    wayland-scanner client-header $SINGLE_PIXEL_XML single-pixel-buffer-v1-client-protocol.h
    wayland-scanner private-code $SINGLE_PIXEL_XML single-pixel-buffer-v1-protocol.c
    wayland-scanner server-header $RELATIVE_XML relative-pointer-v1-server-protocol.h
    wayland-scanner private-code $RELATIVE_XML relative-pointer-v1-protocol.c
    wayland-scanner server-header $CONSTRAINTS_XML pointer-constraints-v1-server-protocol.h
    wayland-scanner private-code $CONSTRAINTS_XML pointer-constraints-v1-protocol.c
    IDLE_XML=${wayland-protocols}/share/wayland-protocols/unstable/idle-inhibit/idle-inhibit-unstable-v1.xml
    wayland-scanner server-header $IDLE_XML idle-inhibit-unstable-v1-server-protocol.h
    wayland-scanner private-code $IDLE_XML idle-inhibit-unstable-v1-protocol.c
    XWAYLAND_XML=${wayland-protocols}/share/wayland-protocols/staging/xwayland-shell/xwayland-shell-v1.xml
    wayland-scanner server-header $XWAYLAND_XML xwayland-shell-v1-server-protocol.h
    wayland-scanner private-code $XWAYLAND_XML xwayland-shell-v1-protocol.c
    wayland-scanner server-header $TEXT_XML text-input-v3-server-protocol.h
    wayland-scanner private-code $TEXT_XML text-input-v3-protocol.c
    wayland-scanner server-header  $XDG_XML  xdg-shell-server-protocol.h
    wayland-scanner private-code   $XDG_XML  xdg-shell-protocol.c
    wayland-scanner server-header  $DECO_XML xdg-decoration-server-protocol.h
    wayland-scanner private-code   $DECO_XML xdg-decoration-protocol.c
    wayland-scanner server-header  protocols/server-decoration.xml kde-server-decoration-server-protocol.h
    wayland-scanner private-code   protocols/server-decoration.xml kde-server-decoration-protocol.c
    wayland-scanner server-header  $FS_XML   fractional-scale-server-protocol.h
    wayland-scanner private-code   $FS_XML   fractional-scale-protocol.c
    wayland-scanner server-header  $VP_XML   viewporter-server-protocol.h
    wayland-scanner private-code   $VP_XML   viewporter-protocol.c
    wayland-scanner server-header  $DMABUF_XML linux-dmabuf-unstable-v1-server-protocol.h
    wayland-scanner private-code   $DMABUF_XML linux-dmabuf-unstable-v1-protocol.c
    wayland-scanner client-header  $DMABUF_XML linux-dmabuf-unstable-v1-client-protocol.h

    ${if enableVulkanCompositor then ''
      glslangValidator -V --target-env vulkan1.1 composite.comp -o composite.spv
      glslangValidator -V --target-env vulkan1.1 -DBROOK_EXTERNAL_SOURCE=1 composite.comp -o composite_external.spv
      glslangValidator -V --target-env vulkan1.1 -DBROOK_MULTI_SOURCE=1 composite.comp -o composite_multi.spv
      glslangValidator -V --target-env vulkan1.1 -DBROOK_MULTI_SOURCE=1 -DBROOK_EXTERNAL_OUTPUT=1 composite.comp -o composite_output.spv
      python3 - <<'PY'
      import struct
      from pathlib import Path
      data = Path('composite.spv').read_bytes()
      words = struct.unpack('<' + 'I' * (len(data)//4), data)
      Path('compositor_spv.h').write_text('static const uint32_t compositorCode[] = {\n' +
          ',\n'.join('0x%08xu' % word for word in words) + '\n};\n')
      data = Path('composite_external.spv').read_bytes()
      words = struct.unpack('<' + 'I' * (len(data)//4), data)
      Path('compositor_external_spv.h').write_text('static const uint32_t compositorExternalCode[] = {\n' +
          ',\n'.join('0x%08xu' % word for word in words) + '\n};\n')
      data = Path('composite_multi.spv').read_bytes()
      words = struct.unpack('<' + 'I' * (len(data)//4), data)
      Path('compositor_multi_spv.h').write_text('static const uint32_t compositorMultiCode[] = {\n' +
          ',\n'.join('0x%08xu' % word for word in words) + '\n};\n')
      data = Path('composite_output.spv').read_bytes()
      words = struct.unpack('<' + 'I' * (len(data)//4), data)
      Path('compositor_output_spv.h').write_text('static const uint32_t compositorOutputCode[] = {\n' +
          ',\n'.join('0x%08xu' % word for word in words) + '\n};\n')
      PY
    '' else ""}

    $CC -O2 -Wall -Wextra \
        ${if enableVulkanCompositor then "-DBROOK_WAYLAND_VULKAN_COMPOSITOR renderer.c surface.c -I${vulkanHeaders}/include" else ""} \
        -I${wayland.dev}/include -I. ${cursorFlags} \
        waylandd.c xdg-shell-protocol.c xdg-decoration-protocol.c viewporter-protocol.c fractional-scale-protocol.c \
        linux-dmabuf-unstable-v1-protocol.c kde-server-decoration-protocol.c text-input-v3-protocol.c xwayland-shell-v1-protocol.c relative-pointer-v1-protocol.c pointer-constraints-v1-protocol.c idle-inhibit-unstable-v1-protocol.c ${extraProtocols} \
        -L${wayland}/lib -lwayland-server -lXcursor ${if enableVulkanCompositor then "-L${vulkanLoader}/lib -lvulkan" else ""} \
        -Wl,-rpath,${wayland}/lib:${stdenv.cc.libc}/lib${if enableVulkanCompositor then ":${vulkanLoader}/lib" else ""} \
        -o waylandd
    $CC -O2 -Wall -Wextra -I${libxcb.dev}/include -I${libxcb-cursor.dev}/include xwm-helper.c \
        -L${libxcb}/lib -L${libxcb-cursor}/lib -lxcb -lxcb-composite -lxcb-cursor -lxcb-res -lxcb-xinput -lxcb-xfixes -lxcb-xtest -o brook-xwm
    $CC -O2 -Wall -Wextra brook-clip.c -o brook-clip
  '';

  installPhase = ''
    mkdir -p $out/bin
    install -m 755 waylandd $out/bin/waylandd
    install -m 755 brook-xwm $out/bin/brook-xwm
    install -m 755 brook-clip $out/bin/brook-clip
    mkdir -p $out/share/licenses/waylandd-brook
    install -m 644 protocols/LGPL-2.1-or-later.txt protocols/README.md \
        $out/share/licenses/waylandd-brook/

    mkdir -p $out/share/brook/protocols
    install -m 644 protocols/brook-glass-material-v1.xml $out/share/brook/protocols/

    # Ensure the dynamic loader is explicit (so Brook's /lib/ld-linux
    # path doesn't matter — loader comes from the Nix store closure).
    patchelf --set-interpreter "${stdenv.cc.libc}/lib/ld-linux-x86-64.so.2" \
        $out/bin/waylandd

    strip $out/bin/waylandd
  '';
}
