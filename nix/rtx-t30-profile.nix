# T30 RTX desktop profile: the seq25 profile with the session-PulseAudio Steam
# launcher (rtx-steam-session-audio.nix) plus the compression NVK ICD
# (rtx-nvk-compress-icd.nix).
#
# From T31 the compression ICD is opt-in only: the boot set's /etc/steam-vk-icd
# names the stock desktop NVK ICD again, because no compression mode beat stock
# in BG3 (T33, 17 Dec: stock 49.7 updates/s; every compression mode 44-48.7, and
# mode `all` corrupted colour). To opt in for one launch, set VK_DRIVER_FILES to
# share/brook/nvk-compress-icd/share/vulkan/icd.d/nouveau_icd.x86_64.json in this
# profile; brook-steam keeps a caller's VK_DRIVER_FILES.
# nix-build nix/rtx-t30-profile.nix --no-out-link
{ pkgs ? import ./nixpkgs.nix { config.allowUnfree = false; } }:
let
  audio = import ./rtx-steam-session-audio.nix { inherit pkgs; };
  icd = import ./rtx-nvk-compress-icd.nix { inherit pkgs; };
in pkgs.runCommand "brook-rtx-t30-profile" { passthru = { inherit icd; inherit (audio) launcher; }; } ''
  mkdir -p "$out"
  cp -a ${audio}/. "$out/"
  chmod u+w "$out/share/brook"
  # Keeps the opt-in ICD in the profile closure (not the Steam default).
  ln -s ${icd} "$out/share/brook/nvk-compress-icd"
  test -f "$out/share/brook/nvk-compress-icd/share/vulkan/icd.d/nouveau_icd.x86_64.json"
''
