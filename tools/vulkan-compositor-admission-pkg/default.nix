# The immutable network compatibility profile still uses the original compositor.
# Build the NVIDIA body-admission trial separately with the same dependencies.
{ pkgs ? import ../../nix/nixpkgs.nix {} }:
let base = import ../vulkan-compositor-pkg/default.nix { inherit pkgs; };
in base.overrideAttrs (old: {
  patches = (old.patches or []) ++ [ ./desktop-renderer-admission.patch ./desktop-renderer-upload.patch ./desktop-renderer-regional.patch ./desktop-renderer-sibling.patch ./desktop-renderer-body-match.patch ./desktop-renderer-head-glass.patch ];
  postPatch = (old.postPatch or "") + ''
    cp ${./desktop_nv_body_test.c} desktop_nv_body_test.c
  '';
  buildPhase = old.buildPhase + ''
    $CC -std=c11 -O2 -Wall -Wextra -Werror desktop_nv_body_test.c renderer.o graphics_image.o graphics_pass.o quad_pass.o -lvulkan -lm -o brook-desktop-nv-body-test
    ./brook-desktop-nv-body-test
    ./brook-desktop-nv-body-test --coarse-qa
    ./brook-desktop-nv-body-test --light-sibling-qa
    for path in copied direct; do
      for place in beside spanning; do
        ./brook-desktop-nv-body-test --head-glass-qa $path $place
      done
    done
  '';
  installPhase = old.installPhase + ''
    cp brook-desktop-nv-body-test $out/bin/
  '';
})
