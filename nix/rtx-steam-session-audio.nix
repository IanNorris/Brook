# Reuse the installed seq25 Steam seed, provider, reaper and GPU wrappers.
# nix-build nix/rtx-steam-session-audio.nix --no-out-link
{ pkgs ? import ./nixpkgs.nix { config.allowUnfree = false; }
, base ? "/nix/store/gl7dbfymk7ih222dlzvnk58s051yb3a9-brook-rtx-files13dec-profile" }:
let
  profile = builtins.storePath base;
  previous = builtins.storePath "/nix/store/sb0zh4yd9g78yrvkc6y0fgspjhk91dss-brook-steam-launcher-int30a";
  launcher = pkgs.runCommand "brook-steam-launcher-session-pulse" {} ''
    mkdir -p "$out/bin" "$out/libexec"
    cp -a ${previous}/libexec/. "$out/libexec/"
    chmod u+w "$out/libexec"
    install -m644 ${../scripts/workloads/brook_steam_launcher.py} "$out/libexec/brook-steam.py"
    install -m644 ${../scripts/workloads/steam_client_check.py} "$out/libexec/steam-client-check.py"
    sed "s|${previous}|$out|g" ${previous}/bin/brook-steam > "$out/bin/brook-steam"
    chmod 755 "$out/bin/brook-steam"
    grep -Fq "$out/libexec/brook-steam.py" "$out/bin/brook-steam"
    grep -Fq "PROTON_USE_WOW64='1'" "$out/libexec/brook-steam.py"
  '';
in pkgs.runCommand "brook-rtx-steam-session-pulse-profile" { passthru = { inherit launcher; }; } ''
  mkdir -p "$out"
  cp -a ${profile}/. "$out/"
  chmod u+w "$out/bin"
  # The desktop entry's software wrapper already calls /nix/profile/bin/brook-steam.
  # That target is itself a script with the old launcher embedded in its text.
  grep -Fq '/nix/profile/bin/brook-steam ' "$out/bin/brook-steam-soft.brook-base"
  grep -Fq '${previous}/bin/brook-steam' "$out/bin/brook-steam"
  sed 's|${previous}/bin/brook-steam|${launcher}/bin/brook-steam|g' \
      ${profile}/bin/brook-steam > "$out/bin/brook-steam.new"
  chmod 755 "$out/bin/brook-steam.new"
  mv -f "$out/bin/brook-steam.new" "$out/bin/brook-steam"
  grep -Fq '${launcher}/bin/brook-steam' "$out/bin/brook-steam"
  ! grep -Fq '${previous}' "$out/bin/brook-steam"
''
