{ pkgs ? import ../../nix/nixpkgs.nix {} }:

let
  mesa = (pkgs.mesa.override {
    galliumDrivers = [ "llvmpipe" "virgl" ];
    vulkanDrivers = [ "nouveau" ];
  }).overrideAttrs (old: {
    patches = (old.patches or [ ]) ++ [ ./prefer-large-va.patch ./brook-memory-budget.patch ];
    # Pinned nixpkgs declares this output even with Dozen disabled.
    postInstall = old.postInstall + ''
      mkdir -p "$spirv2dxil"
    '';
  });
in
pkgs.runCommand "brook-nvk-pages-${mesa.version}" { } ''
  manifest=nouveau_icd.x86_64.json
  mkdir -p "$out/lib" "$out/share/vulkan/icd.d"
  cp "${mesa}/lib/libvulkan_nouveau.so" "$out/lib/"
  substitute "${mesa}/share/vulkan/icd.d/$manifest" "$out/share/vulkan/icd.d/$manifest" \
    --replace-fail "${mesa}/lib/libvulkan_nouveau.so" "$out/lib/libvulkan_nouveau.so"
''
