# T30 RTX desktop profile: the seq25 profile with the session-PulseAudio Steam
# launcher (rtx-steam-session-audio.nix) plus the compression NVK ICD that the
# boot set's /etc/steam-vk-icd names (rtx-nvk-compress-icd.nix). Steam exports
# that ICD as VK_DRIVER_FILES for the client and its game containers.
# nix-build nix/rtx-t30-profile.nix --no-out-link
{ pkgs ? import ./nixpkgs.nix { config.allowUnfree = false; } }:
let
  audio = import ./rtx-steam-session-audio.nix { inherit pkgs; };
  icd = import ./rtx-nvk-compress-icd.nix { inherit pkgs; };
in pkgs.runCommand "brook-rtx-t30-profile" { passthru = { inherit icd; inherit (audio) launcher; }; } ''
  mkdir -p "$out"
  cp -a ${audio}/. "$out/"
  chmod u+w "$out/share/brook"
  # Keeps the ICD in the profile closure; the boot set names its JSON directly.
  ln -s ${icd} "$out/share/brook/nvk-compress-icd"
  test -f "$out/share/brook/nvk-compress-icd/share/vulkan/icd.d/nouveau_icd.x86_64.json"
''
