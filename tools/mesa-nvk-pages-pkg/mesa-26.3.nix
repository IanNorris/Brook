# NVK on Mesa 26.3.2 (latest release, 9 Dec 2026) with upstream zcull (Mesa 26.1+), for the BG3 "aq" ICD:
# the same patch set as aq (prefer-large-va only) plus brook-zcull.patch. The system ICD (default.nix)
# stays on the pinned 26.0.6 for now: its x11 present, mappable-VRAM, no-bindless-cbuf, sync-ab and
# breadcrumbs patches need rebasing for 26.3 (T32 README).
# Kernel: zcull needs DRM_NOUVEAU_GET_ZCULL_INFO (T32+). Brook still reports nouveau uAPI 1.4.0, so 26.3's
# transfer queue (>=1.4.1), Turing compression (>=1.4.3) and video (>=1.4.3) stay off.
# The drirc path inside the lib points at this build's mesa; aq-style deployment rewrites it (T32 README).
{ pkgs ? import ../../nix/nixpkgs.nix {}
, compression ? false  # brook-compression-26.3.patch, opt-in as in default.nix
}:
let
  # Mesa 26.3's Wayland WSI uses linux-dmabuf v6 (set_sampling_device) from wayland-protocols 1.49.
  # Build-time XML only. Tests off (they need wayland-scanner 1.25; the pin has 1.24), and --strict
  # off for the enum headers (1.24 rejects 1.49's color-management XML against its DTD).
  waylandProtocols = pkgs.wayland-protocols.overrideAttrs (old: {
    version = "1.49";
    src = pkgs.fetchurl {
      url = "https://gitlab.freedesktop.org/wayland/wayland-protocols/-/releases/1.49/downloads/wayland-protocols-1.49.tar.xz";
      sha256 = "050b4jny5pkylx79fpcki9hzzy8f9xvf8k4brrxgyv9djis8yk7c";
    };
    doCheck = false;
    mesonFlags = [ "-Dtests=false" ];
    postPatch = (old.postPatch or "") + ''
      sed -i "/'--strict',/d" include/wayland-protocols/meson.build
    '';
  });
  mesa = (pkgs.mesa.override {
    wayland-protocols = waylandProtocols;
    galliumDrivers = [ "llvmpipe" "virgl" ];
    vulkanDrivers = [ "nouveau" ];
    # 26.3 dropped the anti-lag layer the pinned 26.0.6 expression enables.
    vulkanLayers = [ "device-select" "intel-nullhw" "overlay" "screenshot" "vram-report-limit" ];
  }).overrideAttrs (old: {
    version = "26.3.2";
    src = pkgs.fetchurl {
      url = "https://archive.mesa3d.org/mesa-26.3.2.tar.xz";
      sha256 = "0g8hkg4bwi6j32hnmr1cwd04bm5jq80dcgnbynshbrjky9fjh5x5";
    };
    # The pin's Rust crate wraps (wraps.json) already cover 26.3.2's subprojects.
    patches = (old.patches or [ ]) ++ [ ./prefer-large-va.patch ./brook-zcull.patch ]
      ++ pkgs.lib.optional compression ./brook-compression-26.3.patch;
    postInstall = old.postInstall + ''
      mkdir -p "$spirv2dxil"
    '';
  });
in
pkgs.runCommand "brook-nvk-pages-zcull${if compression then "-compress" else ""}-${mesa.version}" { } ''
  manifest=nouveau_icd.x86_64.json
  mkdir -p "$out/lib" "$out/share/vulkan/icd.d"
  cp "${mesa}/lib/libvulkan_nouveau.so" "$out/lib/"
  substitute "${mesa}/share/vulkan/icd.d/$manifest" "$out/share/vulkan/icd.d/$manifest" \
    --replace-fail "${mesa}/lib/libvulkan_nouveau.so" "$out/lib/libvulkan_nouveau.so"
''
