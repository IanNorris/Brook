{ pkgs ? import ../../nix/nixpkgs.nix {}
, largeVa ? true
# Frames larger than one X request are drawn to a pixmap and copied to the
# window in one request, so Xwayland cannot show half of one.
, atomicPresent ? true
# Enable NVK compression when the Brook kernel admits `nv-drm-compression`
# (private GETPARAM). NVK_BROOK_NO_COMPRESSION=1 turns it off per process.
, compression ? false
# Upstream NVK zcull (Mesa 26.1) backported to 26.0.6; needs the kernel's
# GET_ZCULL_INFO. NVK_BROOK_ZCULL=off|less|auto or /tmp/brook-zcull-mode selects it.
, zcull ? false
# Glass ICD (18 Dec page audit): stock 26.0.6 NVK plus prefer-large-va only, so the
# compositor gets 2 MiB / 64 KiB aligned VAs (NVK_BROOK_LARGE_VA=1, which the desktop
# supervisor sets from /etc/nv-glass-large-va) and none of the game-side patches.
, largeVaOnly ? false
}:

let
  mesaBase = (pkgs.mesa.override {
    galliumDrivers = [ "llvmpipe" "virgl" ];
    vulkanDrivers = [ "nouveau" ];
  }).overrideAttrs (old: {
    patches = (old.patches or [ ]) ++ (if largeVaOnly then [ ./prefer-large-va.patch ] else
      [ ../mesa-venus-brook-pkg/x11-software-present-wait.patch ]
      ++ pkgs.lib.optional atomicPresent ../mesa-venus-brook-pkg/x11-software-present-atomic.patch
      ++ pkgs.lib.optional largeVa ./prefer-large-va.patch ++ [
        ./brook-memory-budget.patch
        ./brook-mappable-vram.patch
        ./no-bindless-cbuf.patch
        # NVK_BROOK_SYNC_STAMPS, _META_COPY, _EVENT_NOSWITCH,
        # _NO_BARRIER_WFI, _ATT_NOWFI (all default off).
        ./nvk-sync-ab.patch
        ./nvk-breadcrumbs.patch
      ] ++ pkgs.lib.optionals zcull [ ./zcull-backport.patch ./brook-zcull.patch ]);
    # Pinned nixpkgs declares this output even with Dozen disabled.
    postInstall = old.postInstall + ''
      mkdir -p "$spirv2dxil"
    '';
  });
  # A separate override keeps this patch independent of the main patch list.
  mesa = if compression then mesaBase.overrideAttrs (old: {
    patches = old.patches ++ [ ./brook-compression.patch ];
  }) else mesaBase;
in
assert largeVaOnly -> (largeVa && !compression && !zcull);
pkgs.runCommand "brook-nvk-${if largeVaOnly then "glass" else if largeVa then "pages" else "present"}${if compression then "-compress" else ""}-${mesa.version}" { } ''
  manifest=nouveau_icd.x86_64.json
  mkdir -p "$out/lib" "$out/share/vulkan/icd.d"
  cp "${mesa}/lib/libvulkan_nouveau.so" "$out/lib/"
  substitute "${mesa}/share/vulkan/icd.d/$manifest" "$out/share/vulkan/icd.d/$manifest" \
    --replace-fail "${mesa}/lib/libvulkan_nouveau.so" "$out/lib/libvulkan_nouveau.so"
''
